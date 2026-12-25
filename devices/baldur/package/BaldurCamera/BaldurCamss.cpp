/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * CAMSS + CCI0/CCI2 + CSIPHY2/3 + CSID_LITE0/1 + VFE_LITE0/1 Hardware Driver:
 *   - Rear:  Samsung S5KJNS (0x38EE, CCI0 M0 @ 0x56, CSIPHY3, GRBG RAW10,
 *            GT9764 VCM @ 0x0C, PMH0110_I gpio11 RST, PMK8850 gpio1 19.2 MHz MCLK)
 *   - Front: GalaxyCore GC08A8 (0x08A8, CCI2 M1 @ 0x31, CSIPHY2, RGGB RAW10,
 *            PMH0110_I gpio12 RST, PMK8850 gpio8 19.2 MHz MCLK)
 */
#include <stdint.h>
#include <string.h>

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>

#include "../BaldurHardware.h"
#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"
#include "BaldurCamera.h"
#include "BaldurCamSensorTables.h"
#include "QcomCamCci.h"
#include "QcomCamIsp.h"

namespace {

/* SPMI v8 PPIDs verified from baldur-camera.dtsi + BaldurHardware.h:
 *   - PMK8850 (SID 0) GPIO peripheral base is 0xB8 (gpio3 sleep clk = 0x0BA).
 *   - PMH0110_I (SID 8) GPIO peripheral base is 0x88. */
constexpr uint32_t kPmkGpio1Ppid   = 0x0B8U; /* Rear MCLK (PMK8850@0 gpio1, func2) */
constexpr uint32_t kPmkGpio8Ppid   = 0x0BFU; /* Front MCLK (PMK8850@0 gpio8, func2) */
constexpr uint32_t kPmhIGpio11Ppid = 0x892U; /* Rear RST (PMH0110_I@8 gpio11, active-low) */
constexpr uint32_t kPmhIGpio12Ppid = 0x893U; /* Front RST (PMH0110_I@8 gpio12, active-low) */

/* Sensor native RAW10 capture geometry (tb323fu-linux patch 0045) */
constexpr uint32_t kRearRawW  = 4080U;
constexpr uint32_t kRearRawH  = 3072U;
constexpr uint32_t kFrontRawW = 3264U;
constexpr uint32_t kFrontRawH = 2448U;

enum RegionId : uint32_t {
	kRegCci0 = 0U,
	kRegCci2 = 1U,
	kRegCsiphy2 = 2U,
	kRegCsiphy3 = 3U,
	kRegCsid0 = 4U,
	kRegCsid1 = 5U,
	kRegVfe0 = 6U,
	kRegVfe1 = 7U,
	kRegCamCc = 8U,
	kRegTop = 9U,
	kRegCount = 10U,
};

struct MmioWin {
	IOMemoryMap      *map = nullptr;
	volatile uint8_t *va  = nullptr;
};

struct CamState {
	IOLock  *lock = nullptr;
	MmioWin  wins[kRegCount];
	QcomCamOps ops = {};
	bool     mapped = false;
	bool     probed[BALDUR_CAM_COUNT] = {};
	uint16_t chipId[BALDUR_CAM_COUNT] = {};
	bool     streaming[BALDUR_CAM_COUNT] = {};
	uint32_t frames[BALDUR_CAM_COUNT] = {};
	bool     vcmOk = false;

	IOBufferMemoryDescriptor *rawBuf[BALDUR_CAM_COUNT] = {};
	uint64_t rawPa[BALDUR_CAM_COUNT] = {};
	uint8_t *rawVa[BALDUR_CAM_COUNT] = {};
	uint32_t rawStride[BALDUR_CAM_COUNT] = {};
};

CamState *volatile gCam = nullptr;
volatile uint32_t gCamStarted = 0U;

uint32_t camRd32(void *ctx, uint32_t regId, uint32_t off)
{
	CamState *st = static_cast<CamState *>(ctx);
	if (!st || regId >= kRegCount || !st->wins[regId].va) return 0U;
	uint32_t v = *reinterpret_cast<volatile const uint32_t *>(st->wins[regId].va + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

void camWr32(void *ctx, uint32_t regId, uint32_t off, uint32_t val)
{
	CamState *st = static_cast<CamState *>(ctx);
	if (!st || regId >= kRegCount || !st->wins[regId].va) return;
	*reinterpret_cast<volatile uint32_t *>(st->wins[regId].va + off) = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

void camUdelay(void *, uint32_t us)
{
	if (us >= 2000U) IOSleep(us / 1000U);
	else if (us > 0U) IODelay(us);
}

bool mapWin(MmioWin &w, uint64_t pa, uint64_t sz)
{
	if (w.va) return true;
	IODeviceMemory *m = IODeviceMemory::withRange(pa, sz);
	w.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
	if (m) m->release();
	w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
	return w.va != nullptr;
}

bool mapAll(CamState *st)
{
	if (st->mapped) return true;
	bool ok =
	    mapWin(st->wins[kRegCci0],    BALDUR_CAMSS_CCI0_PA,       0x4000ULL) &&
	    mapWin(st->wins[kRegCci2],    BALDUR_CAMSS_CCI2_PA,       0x4000ULL) &&
	    mapWin(st->wins[kRegCsiphy2], BALDUR_CAMSS_CSIPHY2_PA,    0x2000ULL) &&
	    mapWin(st->wins[kRegCsiphy3], BALDUR_CAMSS_CSIPHY3_PA,    0x2000ULL) &&
	    mapWin(st->wins[kRegCsid0],   BALDUR_CAMSS_CSID_LITE0_PA, 0x4000ULL) &&
	    mapWin(st->wins[kRegCsid1],   BALDUR_CAMSS_CSID_LITE1_PA, 0x4000ULL) &&
	    mapWin(st->wins[kRegVfe0],    BALDUR_CAMSS_VFE_LITE0_PA,  0x4000ULL) &&
	    mapWin(st->wins[kRegVfe1],    BALDUR_CAMSS_VFE_LITE1_PA,  0x4000ULL) &&
	    mapWin(st->wins[kRegCamCc],   BALDUR_CAMCC_PA,            BALDUR_CAMCC_SIZE) &&
	    mapWin(st->wins[kRegTop],     BALDUR_CAMSS_TOP_PA,        0x4000ULL);
	if (ok) {
		st->ops = { st, camRd32, camWr32, camUdelay };
		st->mapped = true;
	}
	return ok;
}

void powerSensor(bool rear, bool on)
{
	/* Enable/disable sensor rails (includes divclk1/C5A_E0) + PMK8850 MCLK + PMH0110_I RST. */
	(void)baldur_rpmh_vote_camera_rails(rear, on);
	if (on) {
		(void)baldur_spmi_set_gpio(0U, rear ? kPmkGpio1Ppid : kPmkGpio8Ppid, 0U, 2U, true);
		(void)baldur_spmi_set_gpio(0U, rear ? kPmhIGpio11Ppid : kPmhIGpio12Ppid, 0U, 0x00U, false);
		IOSleep(2);
		(void)baldur_spmi_set_gpio(0U, rear ? kPmhIGpio11Ppid : kPmhIGpio12Ppid, 0U, 0x80U, false);
		IOSleep(5);
	} else {
		(void)baldur_spmi_set_gpio(0U, rear ? kPmhIGpio11Ppid : kPmhIGpio12Ppid, 0U, 0x00U, false);
		(void)baldur_spmi_set_gpio(0U, rear ? kPmkGpio1Ppid : kPmkGpio8Ppid, 0U, 0x00U, false);
	}
}

bool camCciClocksAllowed(void)
{
	uint32_t unsafeCci = 0U;
	(void)PE_parse_boot_argn("cam-unsafe-cci", &unsafeCci, sizeof(unsafeCci));
	return unsafeCci != 0U;
}

bool probeSensor(CamState *st, uint32_t camIdx)
{
	const bool rear = (camIdx == BALDUR_CAM_REAR);
	if (!camCciClocksAllowed()) {
		baldur_boot_log("BALDUR-CAM: %s probe skipped (CAMCC TITAN_TOP/CCI clock driver not active; set cam-unsafe-cci=1 for lab override)\n",
		                rear ? "rear(S5KJNS)" : "front(GC08A8)");
		return false;
	}
	const uint32_t regId  = rear ? kRegCci0 : kRegCci2;
	const uint32_t master = rear ? BALDUR_CAM_REAR_CCI_MASTER : BALDUR_CAM_FRONT_CCI_MASTER;
	const uint8_t  addr7  = rear ? BALDUR_CAM_REAR_I2C_ADDR : BALDUR_CAM_FRONT_I2C_ADDR;
	const uint16_t idReg  = rear ? BALDUR_CAM_REAR_CHIP_ID_REG : BALDUR_CAM_FRONT_CHIP_ID_REG;
	const uint16_t wantId = rear ? BALDUR_CAM_REAR_CHIP_ID : BALDUR_CAM_FRONT_CHIP_ID;

	powerSensor(rear, true);
	if (!qcom_cam_cci_reset_init(&st->ops, regId, 0, QCOM_CAM_CCI_FAST)) {
		powerSensor(rear, false);
		return false;
	}
	uint8_t rx[2] = { 0, 0 };
	uint32_t rc = qcom_cam_cci_read_reg(&st->ops, regId, master, addr7, idReg, 2U, rx, 2U);
	uint16_t got = (uint16_t)(((uint16_t)rx[0] << 8) | rx[1]);
	st->chipId[camIdx] = got;

	if (rc == 0U && got == wantId) {
		st->probed[camIdx] = true;
		if (rear) {
			/* Probe Giantec GT9764 VCM (@0x0C, DW9719 reg 0x00 ID == 0xF1) */
			uint8_t vcmId = 0U;
			if (qcom_cam_cci_read_reg(&st->ops, kRegCci0, 0U, BALDUR_CAM_REAR_VCM_ADDR,
			                          0x00U, 1U, &vcmId, 1U) == 0U) {
				st->vcmOk = true;
			}
		}
	}
	powerSensor(rear, false);
	baldur_boot_log("BALDUR-CAM: %s probe rc=0x%x id=0x%04x (want 0x%04x) ok=%d vcm=%d\n",
	                rear ? "rear(S5KJNS)" : "front(GC08A8)", rc, got, wantId,
	                st->probed[camIdx] ? 1 : 0, rear ? (st->vcmOk ? 1 : 0) : 0);
	return st->probed[camIdx];
}

void writeSensorTable(CamState *st, uint32_t regId, uint32_t master, uint8_t addr7,
                      const struct BaldurCamReg *tbl, size_t n)
{
	for (size_t i = 0; i < n; ++i) {
		(void)qcom_cam_cci_write_reg(&st->ops, regId, master, addr7,
		                             tbl[i].reg, tbl[i].val, tbl[i].width);
	}
}

void camProbeThread(void *arg, wait_result_t)
{
	CamState *st = static_cast<CamState *>(arg);
	IOSleep(3500);
	IOLockLock(st->lock);
	if (mapAll(st)) {
		(void)probeSensor(st, BALDUR_CAM_REAR);
		(void)probeSensor(st, BALDUR_CAM_FRONT);
	}
	IOLockUnlock(st->lock);

	/* Launch macOS 27.3 pure-kernel Virtual UVC 1.1 controller */
	baldur_virtual_uvc_start();
	thread_terminate(current_thread());
}

static char gCamPhase0Report[512] = "";

void camPhase0CensusThread(void *, wait_result_t)
{
	IOSleep(2000);
	char buf[512] = {};
	(void)baldur_cam_run_phase0_census(buf, sizeof(buf));
	thread_terminate(current_thread());
}

} /* namespace */

extern "C" size_t
baldur_cam_run_phase0_census(char *dst, size_t cap)
{
	/* Strictly zero-write census: SPMI Observer read + cmd-db read only.
	 * Never touches CAMCC, CCI, VRM writes, SPMI writes, or Virtual UVC. */
	static const struct { const char *tag; uint32_t ppid; } kPins[4] = {
		{ "pmk1",  kPmkGpio1Ppid },
		{ "pmk8",  kPmkGpio8Ppid },
		{ "pmh11", kPmhIGpio11Ppid },
		{ "pmh12", kPmhIGpio12Ppid },
	};
	char out[512];
	int pos = snprintf(out, sizeof(out), "phase0=ro");
	for (unsigned i = 0U; i < 4U && pos > 0 && (size_t)pos < sizeof(out); ++i) {
		uint32_t apid = 0U, owner = 0xFFU;
		uint8_t type = 0U, sub = 0U;
		int rc = baldur_spmi_probe_channel(0U, kPins[i].ppid, &apid, &owner, &type, &sub);
		pos += snprintf(out + pos, sizeof(out) - (size_t)pos,
		                " %s(0x%03x)=%d:a%u/e%u/t%02x.%02x",
		                kPins[i].tag, kPins[i].ppid, rc, apid, owner, type, sub);
	}
	static const struct { const char *n; const char *a; } kDb[] = {
		{ "L10B_E0", "ldob10" }, { "L18B_E0", "ldob18" }, { "L16B_E0", "ldob16" },
		{ "L11B_E0", "ldob11" }, { "L7B_E0",  "ldob7"  }, { "L6B_E0",  "ldob6"  },
		{ "C5A_E0",  "divclk1" }, { "mmcx.lvl", nullptr }, { "mxc.lvl", nullptr },
	};
	for (unsigned i = 0U; i < sizeof(kDb) / sizeof(kDb[0]) && pos > 0 && (size_t)pos < sizeof(out); ++i) {
		const uint32_t addr = baldur_cmddb_lookup(kDb[i].n, kDb[i].a);
		pos += snprintf(out + pos, sizeof(out) - (size_t)pos, " %s=%x", kDb[i].n, addr);
	}
	if (pos < 0) pos = 0;
	if ((size_t)pos >= sizeof(out)) pos = (int)sizeof(out) - 1;
	out[pos] = '\0';

	const bool first = (gCamPhase0Report[0] == '\0');
	strlcpy(gCamPhase0Report, out, sizeof(gCamPhase0Report));
	if (first) {
		baldur_boot_log("BALDUR-CAM: %s\n", gCamPhase0Report);
		if (IOService *res = IOService::getResourceService()) {
			res->setProperty("BaldurCamPhase0", gCamPhase0Report);
		}
	}
	if (dst && cap > 0U) {
		return strlcpy(dst, gCamPhase0Report, cap);
	}
	return (size_t)pos;
}

extern "C" void
baldur_cam_get_info(struct BaldurCameraInfo *out)
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	CamState *st = __atomic_load_n(&gCam, __ATOMIC_ACQUIRE);
	if (!st) return;
	out->rear_probed   = st->probed[BALDUR_CAM_REAR] ? 1U : 0U;
	out->front_probed  = st->probed[BALDUR_CAM_FRONT] ? 1U : 0U;
	out->rear_chip_id  = st->chipId[BALDUR_CAM_REAR];
	out->front_chip_id = st->chipId[BALDUR_CAM_FRONT];
	out->rear_frames   = st->frames[BALDUR_CAM_REAR];
	out->front_frames  = st->frames[BALDUR_CAM_FRONT];
	out->vcm_ok        = st->vcmOk ? 1U : 0U;
}

extern "C" int
baldur_cam_start_stream(uint32_t camIdx)
{
	CamState *st = __atomic_load_n(&gCam, __ATOMIC_ACQUIRE);
	if (!st || camIdx >= BALDUR_CAM_COUNT || !st->probed[camIdx] || !camCciClocksAllowed()) return -ENODEV;
	IOLockLock(st->lock);
	if (st->streaming[camIdx]) { IOLockUnlock(st->lock); return 0; }

	const bool rear = (camIdx == BALDUR_CAM_REAR);
	const uint32_t rawW = rear ? kRearRawW : kFrontRawW;
	const uint32_t rawH = rear ? kRearRawH : kFrontRawH;
	const uint32_t stride = ((rawW * 10U / 8U) + 15U) & ~15U;
	const size_t bytes = (size_t)stride * (size_t)rawH;

	if (!st->rawBuf[camIdx]) {
		st->rawBuf[camIdx] = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
		    kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes, 0xFFFFFFFFULL);
		if (!st->rawBuf[camIdx]) { IOLockUnlock(st->lock); return -ENOMEM; }
		st->rawVa[camIdx] = static_cast<uint8_t *>(st->rawBuf[camIdx]->getBytesNoCopy());
		st->rawPa[camIdx] = st->rawBuf[camIdx]->getPhysicalSegment(0, nullptr);
		st->rawStride[camIdx] = stride;
		memset(st->rawVa[camIdx], 0, bytes);
	}

	powerSensor(rear, true);
	const uint32_t regId  = rear ? kRegCci0 : kRegCci2;
	const uint32_t master = rear ? BALDUR_CAM_REAR_CCI_MASTER : BALDUR_CAM_FRONT_CCI_MASTER;
	const uint8_t  addr7  = rear ? BALDUR_CAM_REAR_I2C_ADDR : BALDUR_CAM_FRONT_I2C_ADDR;
	(void)qcom_cam_cci_reset_init(&st->ops, regId, 0, QCOM_CAM_CCI_FAST);

	if (rear) {
		writeSensorTable(st, regId, master, addr7, kBaldurS5kjnsInit,
		                 sizeof(kBaldurS5kjnsInit) / sizeof(kBaldurS5kjnsInit[0]));
		/* Center GT9764 VCM lens (mid-range 512/1023) with patch 0252 settle pause */
		if (st->vcmOk) {
			(void)qcom_cam_cci_write_reg8(&st->ops, kRegCci0, 0U, BALDUR_CAM_REAR_VCM_ADDR, 0x02U, 0x02U, 1U);
			IOSleep(1);
			(void)qcom_cam_cci_write_reg8(&st->ops, kRegCci0, 0U, BALDUR_CAM_REAR_VCM_ADDR, 0x03U, 0x0200U, 2U);
		}
		/* Start S5KJNS streaming (0x0100 = 0x0100) */
		(void)qcom_cam_cci_write_reg(&st->ops, regId, master, addr7, 0x0100U, 0x0100U, 2U);
	} else {
		writeSensorTable(st, regId, master, addr7, kBaldurGc08a8Init,
		                 sizeof(kBaldurGc08a8Init) / sizeof(kBaldurGc08a8Init[0]));
		/* Start GC08A8 streaming (0x0100 = 0x01) */
		(void)qcom_cam_cci_write_reg(&st->ops, regId, master, addr7, 0x0100U, 0x01U, 1U);
	}

	/* Program VFE_LITE RDI0 write-master physical target address */
	const uint32_t vfeReg = rear ? kRegVfe0 : kRegVfe1;
	camWr32(st, vfeReg, 0x0428U, static_cast<uint32_t>(st->rawPa[camIdx]));
	camWr32(st, vfeReg, 0x042CU, stride);

	st->streaming[camIdx] = true;
	IOLockUnlock(st->lock);
	baldur_boot_log("BALDUR-CAM: stream START cam=%u (%ux%u stride=%u)\n",
	                camIdx, rawW, rawH, stride);
	return 0;
}

extern "C" void
baldur_cam_stop_stream(uint32_t camIdx)
{
	CamState *st = __atomic_load_n(&gCam, __ATOMIC_ACQUIRE);
	if (!st || camIdx >= BALDUR_CAM_COUNT) return;
	IOLockLock(st->lock);
	if (st->streaming[camIdx]) {
		const bool rear = (camIdx == BALDUR_CAM_REAR);
		const uint32_t regId  = rear ? kRegCci0 : kRegCci2;
		const uint32_t master = rear ? BALDUR_CAM_REAR_CCI_MASTER : BALDUR_CAM_FRONT_CCI_MASTER;
		const uint8_t  addr7  = rear ? BALDUR_CAM_REAR_I2C_ADDR : BALDUR_CAM_FRONT_I2C_ADDR;
		(void)qcom_cam_cci_write_reg(&st->ops, regId, master, addr7, 0x0100U, 0U, rear ? 2U : 1U);
		powerSensor(rear, false);
		st->streaming[camIdx] = false;
	}
	IOLockUnlock(st->lock);
}

extern "C" int
baldur_cam_grab_yuy2(uint32_t camIdx, uint8_t *dst_yuy2,
                     uint32_t dst_w, uint32_t dst_h,
                     uint32_t *seq_io, uint32_t wait_ms)
{
	CamState *st = __atomic_load_n(&gCam, __ATOMIC_ACQUIRE);
	if (!st || camIdx >= BALDUR_CAM_COUNT || !dst_yuy2 || !st->streaming[camIdx] || !st->rawVa[camIdx]) {
		return -ENODEV;
	}
	const bool rear = (camIdx == BALDUR_CAM_REAR);
	const uint32_t rawW = rear ? kRearRawW : kFrontRawW;
	const uint32_t rawH = rear ? kRearRawH : kFrontRawH;
	/* Patch 0063: S5KJNS colour filter order is GRBG; GC08A8 is RGGB */
	const QcomCamBayerFmt fmt = rear ? QCOM_CAM_BAYER_GRBG : QCOM_CAM_BAYER_RGGB;

	if (wait_ms > 0U && wait_ms <= 33U) IOSleep(wait_ms);
	else IOSleep(33U);

	int rc = qcom_cam_debayer_raw10_to_yuy2(
	    st->rawVa[camIdx], rawW, rawH, st->rawStride[camIdx], fmt,
	    dst_yuy2, dst_w, dst_h);
	if (rc == 0) {
		uint32_t s = __atomic_add_fetch(&st->frames[camIdx], 1U, __ATOMIC_RELAXED);
		if (seq_io) *seq_io = s;
	}
	return rc;
}

extern "C" void
baldur_camera_start(void)
{
	if (__atomic_exchange_n(&gCamStarted, 1U, __ATOMIC_ACQ_REL)) return;
	uint32_t probeArg = 0U;
	if (PE_parse_boot_argn("cam-probe", &probeArg, sizeof(probeArg)) && probeArg == 1U) {
		thread_t pth = nullptr;
		if (kernel_thread_start(camPhase0CensusThread, nullptr, &pth) == KERN_SUCCESS) {
			thread_deallocate(pth);
		}
		return;
	}
	uint32_t camArg = 0U;
	if (!PE_parse_boot_argn("cam", &camArg, sizeof(camArg)) || camArg == 0U) return;

	CamState *st = static_cast<CamState *>(IOMallocZeroData(sizeof(CamState)));
	if (!st) return;
	st->lock = IOLockAlloc();
	__atomic_store_n(&gCam, st, __ATOMIC_RELEASE);

	thread_t th = nullptr;
	if (kernel_thread_start(camProbeThread, st, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}
