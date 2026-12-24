/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Pure-Kernel Virtual UVC 1.1 Bulk-IN Camera Host Controller for macOS 27.3 (26C5035r).
 *
 * Uses Runtime Live-Vtable Adoption of Apple's stock `AppleUSBHostController` (385 slots)
 * and `AppleUSBHostPort` (343 slots) + live-slid helper pointers resolved from
 * `usb-uvc-26C5035r.json` (ZERO fixed-VA .S bindings, ZERO chained-fixup imports).
 * Presents Rear S5KJNS & Front GC08A8 as native USB 2.0 High-Speed UVC 1.1 cameras
 * matched automatically by Apple's built-in `UVCAssistant.systemextension`.
 */
#include <stdint.h>
#include <string.h>

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <ptrauth.h>

#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"
#include "BaldurCamera.h"
#include "BaldurUvcProto.h"
#include "BaldurUvcSlots.h"

namespace {

using baldur_uvc::kCamCount;
using baldur_uvc::kCamFront;
using baldur_uvc::kCamRear;
using baldur_uvc::kFrameBytes;
using baldur_uvc::kFrameHeight;
using baldur_uvc::kFrameWidth;
using baldur_uvc::kHeaderBytes;
using baldur_uvc::UsbSetupPacket;
using baldur_uvc::UvcProbeCommit;

constexpr uint32_t kUsbSpeedHigh = 2U;
constexpr size_t   kMaxQueue     = 64U;

struct CreatePipeArgs {
	const void *endpointDescriptor;
	const void *configurationDescriptor;
	IOService  *device;
	IOService  *interface;
};

struct QueuedReq {
	void    *req    = nullptr;
	void    *pipe   = nullptr;
	uint32_t camIdx = 0U;
	bool     isBulk = false;
};

struct PortExt {
	uint32_t   camIdx     = 0U;
	bool       powered    = true;
	IOService *createdDev = nullptr;
};

struct HcExt {
	IOLock        *qLock             = nullptr;
	QueuedReq      queue[kMaxQueue]  = {};
	size_t         qCount            = 0U;
	void          *ctrlDoneQ[kMaxQueue] = {};
	size_t         ctrlDoneCnt       = 0U;
	bool           ctrlRunning       = false;
	bool           ctrlStop          = false;
	UvcProbeCommit probeState[kCamCount]  = {};
	UvcProbeCommit commitState[kCamCount] = {};
	uint8_t        cfgVal[kCamCount]      = {};
	IOService     *devByCam[kCamCount]    = {};
	IOService     *ports[kCamCount]       = {};
	uint32_t       portCamMap[kCamCount + 1U] = {};
	uint32_t       numPorts          = 0U;
	uint16_t       nextUsbAddr       = 0U;
	bool           portsCreated      = false;
	bool           streamerRunning   = false;
	bool           streamerStop      = false;
	uint8_t       *yuy2Buf           = nullptr;
};

/* Runtime-adopted class metadata & live slid helper pointers */
const OSMetaClass *gHcMeta = nullptr, *gPortMeta = nullptr;
uintptr_t gHcOrigVt = 0, gHcSlide = 0, gPortOrigVt = 0, gPortSlide = 0;
uint64_t *gHcCustomVt = nullptr, *gPortCustomVt = nullptr;
volatile uint32_t gUvcStarted = 0U;

/* Helper function pointer types resolved dynamically via gHcSlide */
typedef void *(*ReqGetPipeFn)(const void *);
typedef IOService *(*ReqGetDevFn)(const void *);
typedef void (*ReqCompleteFn)(void *);
typedef IOMemoryDescriptor *(*ReqGetBufFn)(const void *);
typedef uint32_t (*ReqGetLenFn)(const void *);
typedef const void *(*ReqGetSetupFn)(const void *);
typedef void (*ReqSetStatusFn)(void *, IOReturn);
typedef void (*ReqSetXferFn)(void *, uint32_t);
typedef void (*ReqSetTsFn)(void *, uint64_t);
typedef uint16_t (*DevGetAddrFn)(const IOService *);
typedef void *(*PipeCreateFn)(const void *, const void *, IOService *, IOService *, IOService *, uint8_t, uint16_t);
typedef const void *(*PipeGetEpDescFn)(void *, uint32_t);
typedef IOReturn (*PortResetFn)(IOService *, uint32_t, uint32_t);

template <typename Fn>
Fn slidHelper(uint64_t fixVa)
{
	uintptr_t addr = (uintptr_t)fixVa + gHcSlide;
	return reinterpret_cast<Fn>(ptrauth_sign_unauthenticated(
	    (void *)addr, ptrauth_key_function_pointer, 0));
}

template <typename Fn>
Fn origVSlot(uintptr_t vt, const uint16_t *divs, unsigned slot)
{
	const volatile uint64_t *e = reinterpret_cast<const volatile uint64_t *>(vt);
	uintptr_t mod = ptrauth_blend_discriminator((void *)&e[slot], divs[slot]);
	void *fn = ptrauth_auth_and_resign((void *)(uintptr_t)e[slot],
	                                   ptrauth_key_function_pointer, mod,
	                                   ptrauth_key_function_pointer, 0);
	return reinterpret_cast<Fn>(fn);
}

void setVSlot(uint64_t *tbl, const uint16_t *divs, unsigned slot, void *fn)
{
	void *stripped = ptrauth_strip(fn, ptrauth_key_function_pointer);
	uint64_t disc = ptrauth_blend_discriminator(&tbl[slot], divs[slot]);
	tbl[slot] = (uint64_t)(uintptr_t)ptrauth_sign_unauthenticated(
	    stripped, ptrauth_key_function_pointer, disc);
}

inline HcExt *hcExt(void *self)
{
	return reinterpret_cast<HcExt *>(static_cast<uint8_t *>(self) + BALDUR_UVC_HC_INSTANCE_SIZE);
}
inline PortExt *portExt(void *self)
{
	return reinterpret_cast<PortExt *>(static_cast<uint8_t *>(self) + BALDUR_UVC_PORT_INSTANCE_SIZE);
}

uint64_t nowNs()
{
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}
uint64_t nowUframes() { return nowNs() / 125000ULL; }

void fillBlackYuy2(uint8_t *dst, size_t bytes)
{
	for (size_t i = 0; i + 3U < bytes; i += 4U) {
		dst[i + 0] = 0x10U; dst[i + 1] = 0x80U;
		dst[i + 2] = 0x10U; dst[i + 3] = 0x80U;
	}
}

/* ---- AppleUSBHostPort Virtual Overrides ---- */
IOReturn portPowerOff(void *self) { portExt(self)->powered = false; return kIOReturnSuccess; }
IOReturn portPowerOn(void *self)  { portExt(self)->powered = true;  return kIOReturnSuccess; }
IOReturn portSuspend(void *)      { return kIOReturnSuccess; }
IOReturn portResume(void *)       { return kIOReturnSuccess; }

IOService *portResetAndCreate(void *self, uint32_t options)
{
	typedef IOService *(*CreateDevFn)(void *, uint32_t);
	IOService *dev = origVSlot<CreateDevFn>(gPortOrigVt, baldur_uvc_port_slot_diversity, 315U)(self, options);
	if (dev) portExt(self)->createdDev = dev;
	return dev;
}

IOReturn portGetStatusGated(void *self, uint32_t &status)
{
	typedef uint32_t (*GetTypeFn)(void *);
	status |= origVSlot<GetTypeFn>(gPortOrigVt, baldur_uvc_port_slot_diversity, 279U)(self);
	if (portExt(self)->powered) status |= 0x0300U | 0x1000U;
	return kIOReturnSuccess;
}

uint32_t portGetSpeed(void *self) { return portExt(self)->powered ? kUsbSpeedHigh : 8U; }

IOService *allocVirtualPort(uint32_t camIdx, OSDictionary *props)
{
	const size_t total = BALDUR_UVC_PORT_INSTANCE_SIZE + sizeof(PortExt);
	void *mem = IOMallocZeroData(total);
	if (!mem) return nullptr;
	typedef void (*C2Fn)(void *, const OSMetaClass *);
	C2Fn c2 = reinterpret_cast<C2Fn>(ptrauth_sign_unauthenticated(
	    (void *)((uintptr_t)BALDUR_UVC_PORT_C2_VA + gPortSlide),
	    ptrauth_key_function_pointer, 0));
	c2(mem, gPortMeta);
	uint64_t vdisc = ptrauth_blend_discriminator(mem, 0xCDA1U);
	*reinterpret_cast<uintptr_t *>(mem) = (uintptr_t)ptrauth_sign_unauthenticated(
	    gPortCustomVt, ptrauth_key_cxx_vtable_pointer, vdisc);
	PortExt *pe = portExt(mem);
	pe->camIdx = camIdx;
	pe->powered = true;
	IOService *port = reinterpret_cast<IOService *>(mem);
	if (!port->init(props)) {
		IOFreeData(mem, total);
		return nullptr;
	}
	return port;
}

/* ---- AppleUSBHostController Virtual Overrides ---- */
IOReturn completeReqAction(OSObject *, void *arg0, void *, void *, void *)
{
	if (arg0) slidHelper<ReqCompleteFn>(BALDUR_UVC_HELP_REQ_COMPLETE)(arg0);
	return kIOReturnSuccess;
}

void completeReqOnWL(IOService *hc, void *req)
{
	if (!req) return;
	IOService *dev = slidHelper<ReqGetDevFn>(BALDUR_UVC_HELP_REQ_GET_DEV)(req);
	IOWorkLoop *wl = dev ? dev->getWorkLoop() : hc->getWorkLoop();
	if (wl) (void)wl->runAction(completeReqAction, hc, req);
	else    slidHelper<ReqCompleteFn>(BALDUR_UVC_HELP_REQ_COMPLETE)(req);
}

void ctrlCompleterLoop(void *arg, wait_result_t)
{
	IOService *hc = static_cast<IOService *>(arg);
	HcExt *e = hcExt(hc);
	for (;;) {
		IOLockLock(e->qLock);
		while (e->ctrlDoneCnt == 0U && !e->ctrlStop) {
			AbsoluteTime dl{};
			clock_interval_to_deadline(500U, kMillisecondScale, &dl);
			(void)IOLockSleepDeadline(e->qLock, &e->ctrlDoneCnt, dl, THREAD_UNINT);
		}
		if (e->ctrlStop && e->ctrlDoneCnt == 0U) {
			e->ctrlRunning = false;
			IOLockUnlock(e->qLock);
			break;
		}
		void *req = e->ctrlDoneQ[0];
		for (size_t i = 1; i < e->ctrlDoneCnt; ++i) e->ctrlDoneQ[i - 1] = e->ctrlDoneQ[i];
		--e->ctrlDoneCnt;
		IOLockUnlock(e->qLock);
		completeReqOnWL(hc, req);
	}
	thread_terminate(current_thread());
}

void bulkStreamerLoop(void *arg, wait_result_t)
{
	IOService *hc = static_cast<IOService *>(arg);
	HcExt *e = hcExt(hc);
	if (!e->yuy2Buf) e->yuy2Buf = static_cast<uint8_t *>(IOMallocData(kFrameBytes));
	if (!e->yuy2Buf) {
		IOLockLock(e->qLock); e->streamerRunning = false; IOLockUnlock(e->qLock);
		thread_terminate(current_thread());
	}

	uint32_t openCam = UINT32_MAX, frameOff = kFrameBytes, lastSeq = 0U, framePts = 0U;
	uint8_t fid = 0U;

	while (!e->streamerStop) {
		QueuedReq qr{};
		bool found = false;
		IOLockLock(e->qLock);
		for (;;) {
			for (size_t i = 0; i < e->qCount; ++i) {
				if (e->queue[i].isBulk) {
					qr = e->queue[i];
					for (size_t j = i + 1; j < e->qCount; ++j) e->queue[j - 1] = e->queue[j];
					--e->qCount;
					found = true;
					break;
				}
			}
			if (found || e->streamerStop) break;
			AbsoluteTime dl{};
			clock_interval_to_deadline(500U, kMillisecondScale, &dl);
			if (IOLockSleepDeadline(e->qLock, &e->qCount, dl, THREAD_UNINT) == THREAD_TIMED_OUT) break;
		}
		IOLockUnlock(e->qLock);
		if (!found) break;

		if (openCam != qr.camIdx) {
			if (openCam < kCamCount) baldur_cam_stop_stream(openCam);
			openCam = (baldur_cam_start_stream(qr.camIdx) == 0) ? qr.camIdx : UINT32_MAX;
			frameOff = kFrameBytes;
			lastSeq = 0U;
		}
		if (frameOff >= kFrameBytes) {
			bool got = (openCam < kCamCount) &&
			           (baldur_cam_grab_yuy2(openCam, e->yuy2Buf, kFrameWidth, kFrameHeight, &lastSeq, 33U) == 0);
			if (!got) { fillBlackYuy2(e->yuy2Buf, kFrameBytes); IOSleep(33); }
			frameOff = 0U;
			fid ^= 1U;
			framePts = static_cast<uint32_t>((nowNs() / 1000ULL) * 48ULL);
		}
		IOMemoryDescriptor *buf = slidHelper<ReqGetBufFn>(BALDUR_UVC_HELP_REQ_GET_BUF)(qr.req);
		uint32_t reqLen = slidHelper<ReqGetLenFn>(BALDUR_UVC_HELP_REQ_GET_LEN)(qr.req);
		bool isEof = false;
		uint32_t payload = baldur_uvc::computeChunkSize(frameOff, reqLen, &isEof);
		uint8_t hdr[12] = {};
		baldur_uvc::buildPayloadHeader(hdr, fid, isEof, framePts, (uint16_t)((nowUframes() >> 3) & 0x7FFU));
		uint32_t xfer = 0U;
		if (buf && reqLen >= kHeaderBytes) {
			buf->writeBytes(0, hdr, kHeaderBytes);
			if (payload > 0U) buf->writeBytes(kHeaderBytes, e->yuy2Buf + frameOff, payload);
			xfer = kHeaderBytes + payload;
		}
		frameOff += payload;
		slidHelper<ReqSetStatusFn>(BALDUR_UVC_HELP_REQ_SET_STAT)(qr.req, kIOReturnSuccess);
		slidHelper<ReqSetXferFn>(BALDUR_UVC_HELP_REQ_SET_XFER)(qr.req, xfer);
		slidHelper<ReqSetTsFn>(BALDUR_UVC_HELP_REQ_SET_TS)(qr.req, mach_absolute_time());
		completeReqOnWL(hc, qr.req);
	}
	if (openCam < kCamCount) baldur_cam_stop_stream(openCam);
	IOLockLock(e->qLock); e->streamerRunning = false; IOLockUnlock(e->qLock);
	thread_terminate(current_thread());
}

uint32_t camForDevice(HcExt *e, IOService *dev)
{
	if (dev) {
		for (uint32_t i = 0; i < kCamCount; ++i) {
			if (e->ports[i] && (portExt(e->ports[i])->createdDev == dev || dev->getProvider() == e->ports[i])) {
				return portExt(e->ports[i])->camIdx;
			}
		}
		for (uint32_t i = 0; i < kCamCount; ++i) {
			if (e->devByCam[i] == dev) return i;
		}
		uint16_t addr = slidHelper<DevGetAddrFn>(BALDUR_UVC_HELP_DEV_GET_ADDR)(dev);
		if (addr >= 1U && addr <= kCamCount) return e->portCamMap[addr];
	}
	return e->portCamMap[1];
}

IOReturn hcCreatePorts(IOService *self)
{
	HcExt *e = hcExt(self);
	if (e->portsCreated) return kIOReturnSuccess;
	e->portsCreated = true;
	typedef IOReturn (*Fn)(IOService *);
	IOReturn rc = origVSlot<Fn>(gHcOrigVt, baldur_uvc_hc_slot_diversity, 360U)(self);
	if (rc != kIOReturnSuccess) return rc;

	struct BaldurCameraInfo info{};
	baldur_cam_get_info(&info);
	uint32_t cams[kCamCount] = {};
	uint32_t n = 0U;
	if (info.rear_probed)  cams[n++] = kCamRear;
	if (info.front_probed) cams[n++] = kCamFront;
	if (n > e->numPorts) n = e->numPorts;

	for (uint32_t i = 0; i < n; ++i) {
		uint32_t pnum = i + 1U;
		e->portCamMap[pnum] = cams[i];
		OSDictionary *pd = OSDictionary::withCapacity(6);
		if (!pd) continue;
		if (OSData *d = OSData::withBytes(&pnum, sizeof(pnum))) { pd->setObject("usb-port-number", d); pd->setObject("port", d); d->release(); }
		if (OSNumber *c = OSNumber::withNumber(255ULL, 32)) { pd->setObject("UsbConnector", c); c->release(); }
		if (OSNumber *l = OSNumber::withNumber(0x05100000ULL + (pnum << 16), 32)) { pd->setObject("locationID", l); l->release(); }
		IOService *port = allocVirtualPort(cams[i], pd);
		pd->release();
		if (port && port->attach(self) && port->start(self)) {
			e->ports[i] = port;
			port->registerService();
		}
	}
	return kIOReturnSuccess;
}

bool hcStart(IOService *self, IOService *provider)
{
	typedef bool (*StartFn)(IOService *, IOService *);
	if (!origVSlot<StartFn>(gHcOrigVt, baldur_uvc_hc_slot_diversity, 190U)(self, provider)) return false;
	HcExt *e = hcExt(self);
	if (!e->ctrlRunning) {
		e->ctrlRunning = true;
		e->ctrlStop = false;
		thread_t th = nullptr;
		if (kernel_thread_start(ctrlCompleterLoop, self, &th) == KERN_SUCCESS) thread_deallocate(th);
		else e->ctrlRunning = false;
	}
	return hcCreatePorts(self) == kIOReturnSuccess;
}

IOService *hcCreateDevice(IOService *self, uint32_t speed, uint32_t routeOrPort, uint32_t opts)
{
	HcExt *e = hcExt(self);
	uint16_t addr = ++e->nextUsbAddr;
	if (addr == 0U || addr > 127U) addr = e->nextUsbAddr = 1U;
	typedef IOService *(*CreateIousbFn)(IOService *, uint32_t, uint16_t, uint32_t);
	IOService *dev = origVSlot<CreateIousbFn>(gHcOrigVt, baldur_uvc_hc_slot_diversity, 299U)(
	    self, speed ? speed : kUsbSpeedHigh, addr, opts);
	if (dev) {
		uint32_t pnum = (routeOrPort <= kCamCount) ? routeOrPort : ((routeOrPort >> 20) & 0xFU);
		uint32_t camIdx = (pnum >= 1U && pnum <= kCamCount) ? e->portCamMap[pnum] : e->portCamMap[1];
		if (camIdx < kCamCount) e->devByCam[camIdx] = dev;
	}
	return dev;
}

IOReturn hcDestroyDevice(IOService *self, IOService *dev)
{
	HcExt *e = hcExt(self);
	for (uint32_t i = 0; i < kCamCount; ++i) {
		if (e->devByCam[i] == dev) { e->devByCam[i] = nullptr; baldur_cam_stop_stream(i); }
	}
	return kIOReturnSuccess;
}

IOReturn hcCreatePipeGated(IOService *self, void *argsRaw, void **outPipe)
{
	if (!argsRaw || !outPipe) return kIOReturnBadArgument;
	const CreatePipeArgs *a = static_cast<const CreatePipeArgs *>(argsRaw);
	uint16_t addr = a->device ? slidHelper<DevGetAddrFn>(BALDUR_UVC_HELP_DEV_GET_ADDR)(a->device) : 0U;
	void *pipe = slidHelper<PipeCreateFn>(BALDUR_UVC_HELP_PIPE_CREATE)(
	    a->endpointDescriptor, a->configurationDescriptor, self, a->device, a->interface, (uint8_t)kUsbSpeedHigh, addr);
	*outPipe = pipe;
	return pipe ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn hcIoGated(IOService *self, void *req)
{
	if (!req) return kIOReturnBadArgument;
	HcExt *e = hcExt(self);
	IOService *dev = slidHelper<ReqGetDevFn>(BALDUR_UVC_HELP_REQ_GET_DEV)(req);
	uint32_t camIdx = camForDevice(e, dev);
	void *pipe = slidHelper<ReqGetPipeFn>(BALDUR_UVC_HELP_REQ_GET_PIPE)(req);
	const uint8_t *ep = pipe ? static_cast<const uint8_t *>(slidHelper<PipeGetEpDescFn>(BALDUR_UVC_HELP_PIPE_GET_EP)(pipe, 0)) : nullptr;
	uint8_t epAddr = ep ? ep[2] : 0U;
	uint8_t epAttr = ep ? (ep[3] & 3U) : 0U;

	if (!ep || (epAddr & 0x0FU) == 0U || epAttr == 0U) {
		const UsbSetupPacket *s = static_cast<const UsbSetupPacket *>(slidHelper<ReqGetSetupFn>(BALDUR_UVC_HELP_REQ_GET_SETUP)(req));
		if (s) {
			IOMemoryDescriptor *buf = slidHelper<ReqGetBufFn>(BALDUR_UVC_HELP_REQ_GET_BUF)(req);
			uint32_t ioLen = slidHelper<ReqGetLenFn>(BALDUR_UVC_HELP_REQ_GET_LEN)(req);
			bool isIn = (s->bmRequestType & 0x80U) != 0U;
			uint8_t rType = (s->bmRequestType >> 5) & 3U;
			uint8_t resp[256] = {};
			uint32_t rLen = 0U;
			IOReturn st = kIOReturnSuccess;
			if (rType == 0U) {
				if (s->bRequest == 0x06U) {
					uint8_t dt = (uint8_t)(s->wValue >> 8), di = (uint8_t)(s->wValue & 0xFFU);
					if (dt == 1U)      rLen = baldur_uvc::buildDeviceDesc(camIdx, resp);
					else if (dt == 2U) { memcpy(resp, baldur_uvc::kConfigDesc, sizeof(baldur_uvc::kConfigDesc)); rLen = sizeof(baldur_uvc::kConfigDesc); }
					else if (dt == 6U) { memcpy(resp, baldur_uvc::kDeviceQualDesc, sizeof(baldur_uvc::kDeviceQualDesc)); rLen = sizeof(baldur_uvc::kDeviceQualDesc); }
					else if (dt == 3U) { rLen = baldur_uvc::buildStringDesc(di, camIdx, resp, sizeof(resp)); if (!rLen) st = kIOReturnNotResponding; }
					else st = kIOReturnUnsupported;
				} else if (s->bRequest == 0x09U) { e->cfgVal[camIdx] = (uint8_t)(s->wValue & 0xFFU); }
				else if (s->bRequest == 0x08U) { resp[0] = e->cfgVal[camIdx]; rLen = 1U; }
				else if (s->bRequest == 0x0AU) { resp[0] = 0U; rLen = 1U; }
				else if (s->bRequest == 0x00U) { rLen = 2U; }
			} else if (rType == 1U) {
				uint8_t iface = (uint8_t)(s->wIndex & 0xFFU), cs = (uint8_t)(s->wValue >> 8), br = s->bRequest;
				if (iface == 1U && (cs == 1U || cs == 2U)) {
					UvcProbeCommit &pc = (cs == 1U) ? e->probeState[camIdx] : e->commitState[camIdx];
					if (br == 0x01U && !isIn) {
						UvcProbeCommit inc = baldur_uvc::defaultProbeCommit();
						if (buf && ioLen >= 26U) buf->readBytes(0, &inc, ioLen < 34U ? ioLen : 34U);
						pc = baldur_uvc::defaultProbeCommit();
						pc.bmHint = inc.bmHint;
						if (cs == 2U) e->probeState[camIdx] = pc;
						rLen = ioLen;
					} else if (isIn && (br == 0x81U || br == 0x82U || br == 0x83U || br == 0x87U)) {
						UvcProbeCommit out = (br == 0x81U) ? pc : baldur_uvc::defaultProbeCommit();
						uint32_t n = (ioLen >= 34U) ? 34U : ((ioLen >= 26U) ? 26U : ioLen);
						memcpy(resp, &out, n); rLen = n;
					} else if (isIn && br == 0x85U) { resp[0] = 34U; rLen = 2U; }
					else if (isIn && br == 0x86U) { resp[0] = 0x03U; rLen = 1U; }
					else st = kIOReturnUnsupported;
				} else if (iface == 0U) {
					if (isIn && br == 0x81U) rLen = (ioLen > 0U && ioLen <= 4U) ? ioLen : 1U;
					else if (isIn && br == 0x86U) { resp[0] = 1U; rLen = 1U; }
					else if (!isIn && br == 0x01U) rLen = ioLen;
					else st = kIOReturnUnsupported;
				} else st = kIOReturnUnsupported;
			} else st = kIOReturnUnsupported;

			uint32_t xfer = 0U;
			if (st == kIOReturnSuccess) {
				if (isIn) { xfer = rLen < ioLen ? rLen : ioLen; if (buf && xfer) buf->writeBytes(0, resp, xfer); }
				else xfer = ioLen;
			}
			slidHelper<ReqSetStatusFn>(BALDUR_UVC_HELP_REQ_SET_STAT)(req, st);
			slidHelper<ReqSetXferFn>(BALDUR_UVC_HELP_REQ_SET_XFER)(req, xfer);
			slidHelper<ReqSetTsFn>(BALDUR_UVC_HELP_REQ_SET_TS)(req, mach_absolute_time());
			IOLockLock(e->qLock);
			if (e->ctrlDoneCnt < kMaxQueue) {
				e->ctrlDoneQ[e->ctrlDoneCnt++] = req;
				IOLockWakeup(e->qLock, &e->ctrlDoneCnt, true);
				IOLockUnlock(e->qLock);
			} else {
				IOLockUnlock(e->qLock);
				slidHelper<ReqCompleteFn>(BALDUR_UVC_HELP_REQ_COMPLETE)(req);
			}
			return kIOReturnSuccess;
		}
	}

	bool isBulk = (epAddr == 0x81U);
	IOLockLock(e->qLock);
	if (e->qCount >= kMaxQueue) {
		IOLockUnlock(e->qLock);
		slidHelper<ReqSetStatusFn>(BALDUR_UVC_HELP_REQ_SET_STAT)(req, kIOReturnNoResources);
		slidHelper<ReqSetXferFn>(BALDUR_UVC_HELP_REQ_SET_XFER)(req, 0U);
		slidHelper<ReqCompleteFn>(BALDUR_UVC_HELP_REQ_COMPLETE)(req);
		return kIOReturnSuccess;
	}
	e->queue[e->qCount++] = { req, pipe, camIdx, isBulk };
	if (isBulk) IOLockWakeup(e->qLock, &e->qCount, true);
	bool needStart = isBulk && !e->streamerRunning;
	if (needStart) { e->streamerRunning = true; e->streamerStop = false; }
	IOLockUnlock(e->qLock);

	if (needStart) {
		thread_t th = nullptr;
		if (kernel_thread_start(bulkStreamerLoop, self, &th) == KERN_SUCCESS) thread_deallocate(th);
		else { IOLockLock(e->qLock); e->streamerRunning = false; IOLockUnlock(e->qLock); }
	}
	return kIOReturnSuccess;
}

IOReturn hcAbortPipeGated(IOService *self, void *pipe, IOReturn status, IOService *)
{
	HcExt *e = hcExt(self);
	void *ab[kMaxQueue];
	size_t n = 0U, dst = 0U;
	IOLockLock(e->qLock);
	for (size_t i = 0; i < e->qCount; ++i) {
		if (!pipe || e->queue[i].pipe == pipe) ab[n++] = e->queue[i].req;
		else e->queue[dst++] = e->queue[i];
	}
	e->qCount = dst;
	IOLockUnlock(e->qLock);
	for (size_t i = 0; i < n; ++i) {
		slidHelper<ReqSetStatusFn>(BALDUR_UVC_HELP_REQ_SET_STAT)(ab[i], status ? status : kIOReturnAborted);
		slidHelper<ReqSetXferFn>(BALDUR_UVC_HELP_REQ_SET_XFER)(ab[i], 0U);
		completeReqOnWL(self, ab[i]);
	}
	return kIOReturnSuccess;
}

IOReturn hcClosePipeGated(IOService *self, void *pipe) { return hcAbortPipeGated(self, pipe, kIOReturnAborted, nullptr); }
IOReturn hcRetOk(void *) { return kIOReturnSuccess; }
IOReturn hcRetUnsup(void *) { return kIOReturnUnsupported; }
void    *hcRetNull(void *) { return nullptr; }
bool     hcRetFalse(void *) { return false; }
void     hcNoop(void *) {}
uint64_t hcGetRawUframe(void *) { return nowUframes(); }
uint64_t hcMakeUframe(void *, uint64_t f, uint64_t) { return f; }
IOReturn hcGenRefUframe(void *, uint64_t &out) { out = nowUframes(); return kIOReturnSuccess; }

bool initAdoptedClasses()
{
	(void)OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBCommon");
	(void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOUSBHostFamily");

	const OSSymbol *hcSym = OSSymbol::withCString("AppleUSBHostController");
	const OSSymbol *ptSym = OSSymbol::withCString("AppleUSBHostPort");
	gHcMeta   = hcSym ? OSMetaClass::getMetaClassWithName(hcSym) : nullptr;
	gPortMeta = ptSym ? OSMetaClass::getMetaClassWithName(ptSym) : nullptr;
	if (hcSym) hcSym->release();
	if (ptSym) ptSym->release();
	if (!gHcMeta || !gPortMeta ||
	    gHcMeta->getClassSize() != BALDUR_UVC_HC_INSTANCE_SIZE ||
	    gPortMeta->getClassSize() != BALDUR_UVC_PORT_INSTANCE_SIZE) {
		return false;
	}

	gHcSlide   = reinterpret_cast<uintptr_t>(gHcMeta) - (uintptr_t)BALDUR_UVC_HC_METACLASS_VA;
	gPortSlide = reinterpret_cast<uintptr_t>(gPortMeta) - (uintptr_t)BALDUR_UVC_PORT_METACLASS_VA;
	gHcOrigVt   = (uintptr_t)BALDUR_UVC_HC_VTABLE_VA + gHcSlide;
	gPortOrigVt = (uintptr_t)BALDUR_UVC_PORT_VTABLE_VA + gPortSlide;

	gHcCustomVt   = static_cast<uint64_t *>(IOMallocZeroData(sizeof(uint64_t) * BALDUR_UVC_HC_SLOT_COUNT));
	gPortCustomVt = static_cast<uint64_t *>(IOMallocZeroData(sizeof(uint64_t) * BALDUR_UVC_PORT_SLOT_COUNT));
	if (!gHcCustomVt || !gPortCustomVt) return false;

	const uint64_t *hcSrc = reinterpret_cast<const uint64_t *>(gHcOrigVt);
	for (uint32_t i = 0; i < BALDUR_UVC_HC_SLOT_COUNT; ++i) {
		setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, i, (void *)(uintptr_t)hcSrc[i]);
	}
	const uint64_t *ptSrc = reinterpret_cast<const uint64_t *>(gPortOrigVt);
	for (uint32_t i = 0; i < BALDUR_UVC_PORT_SLOT_COUNT; ++i) {
		setVSlot(gPortCustomVt, baldur_uvc_port_slot_diversity, i, (void *)(uintptr_t)ptSrc[i]);
	}

	/* Install AppleUSBHostPort overrides */
	setVSlot(gPortCustomVt, baldur_uvc_port_slot_diversity, 305U, (void *)&portPowerOff);
	setVSlot(gPortCustomVt, baldur_uvc_port_slot_diversity, 306U, (void *)&portPowerOn);
	setVSlot(gPortCustomVt, baldur_uvc_port_slot_diversity, 307U, (void *)&portSuspend);
	setVSlot(gPortCustomVt, baldur_uvc_port_slot_diversity, 308U, (void *)&portResume);
	setVSlot(gPortCustomVt, baldur_uvc_port_slot_diversity, 309U, (void *)&portResetAndCreate);
	setVSlot(gPortCustomVt, baldur_uvc_port_slot_diversity, 337U, (void *)&portGetStatusGated);
	setVSlot(gPortCustomVt, baldur_uvc_port_slot_diversity, 338U, (void *)&portGetSpeed);

	/* Install AppleUSBHostController overrides */
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 190U, (void *)&hcStart);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 297U, (void *)&hcCreateDevice);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 298U, (void *)&hcDestroyDevice);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 322U, (void *)&hcCreatePipeGated);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 323U, (void *)&hcIoGated);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 324U, (void *)&hcAbortPipeGated);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 325U, (void *)&hcRetOk);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 326U, (void *)&hcRetOk);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 327U, (void *)&hcRetOk);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 328U, (void *)&hcRetOk);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 329U, (void *)&hcClosePipeGated);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 330U, (void *)&hcRetUnsup);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 331U, (void *)&hcRetUnsup);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 332U, (void *)&hcRetUnsup);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 333U, (void *)&hcRetUnsup);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 334U, (void *)&hcRetUnsup);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 336U, (void *)&hcRetNull);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 360U, (void *)&hcCreatePorts);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 361U, (void *)&hcRetFalse);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 362U, (void *)&hcNoop);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 381U, (void *)&hcGetRawUframe);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 382U, (void *)&hcMakeUframe);
	setVSlot(gHcCustomVt, baldur_uvc_hc_slot_diversity, 383U, (void *)&hcGenRefUframe);
	return true;
}

} /* namespace */

extern "C" void
baldur_virtual_uvc_start(void)
{
	if (__atomic_exchange_n(&gUvcStarted, 1U, __ATOMIC_ACQ_REL)) return;

	struct BaldurCameraInfo info{};
	baldur_cam_get_info(&info);
	uint32_t portCount = (info.rear_probed ? 1U : 0U) + (info.front_probed ? 1U : 0U);
	if (portCount == 0U) {
		baldur_boot_log("BALDUR-UVC: no physical sensors answered probe; skipping virtual UVC\n");
		return;
	}
	if (!initAdoptedClasses()) {
		baldur_boot_log("BALDUR-UVC: failed to adopt IOUSBHostFamily classes\n");
		return;
	}

	IOService *platform = IOService::getPlatform();
	IOService *nub = new IOService;
	if (!platform || !nub || !nub->init()) { OSSafeReleaseNULL(nub); return; }
	nub->setName("baldur-virtual-uvc");
	if (!nub->attach(platform) || !nub->start(platform)) { nub->release(); return; }

	static IOPMPowerState kStates[2] = {
		{ 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
		{ 1, kIOPMDeviceUsable, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	};
	nub->PMinit();
	platform->joinPMtree(nub);
	if (nub->registerPowerDriver(nub, kStates, 2) == kIOReturnSuccess) {
		nub->makeUsable();
		nub->changePowerStateTo(1);
		nub->changePowerStateToPriv(1);
	}

	const size_t total = BALDUR_UVC_HC_INSTANCE_SIZE + sizeof(HcExt);
	void *mem = IOMallocZeroData(total);
	if (!mem) return;
	typedef void (*C2Fn)(void *, const OSMetaClass *);
	C2Fn c2 = reinterpret_cast<C2Fn>(ptrauth_sign_unauthenticated(
	    (void *)((uintptr_t)BALDUR_UVC_HC_C2_VA + gHcSlide),
	    ptrauth_key_function_pointer, 0));
	c2(mem, gHcMeta);
	uint64_t vdisc = ptrauth_blend_discriminator(mem, 0xCDA1U);
	*reinterpret_cast<uintptr_t *>(mem) = (uintptr_t)ptrauth_sign_unauthenticated(
	    gHcCustomVt, ptrauth_key_cxx_vtable_pointer, vdisc);

	HcExt *e = hcExt(mem);
	e->qLock = IOLockAlloc();
	e->numPorts = portCount;
	for (uint32_t i = 0; i < kCamCount; ++i) {
		e->probeState[i] = baldur_uvc::defaultProbeCommit();
		e->commitState[i] = baldur_uvc::defaultProbeCommit();
	}

	OSDictionary *props = OSDictionary::withCapacity(4);
	if (props) {
		if (OSData *pc = OSData::withBytes(&portCount, sizeof(portCount))) { props->setObject("port-count", pc); pc->release(); }
		if (OSNumber *loc = OSNumber::withNumber(0x05000000ULL, 32)) { props->setObject("locationID", loc); loc->release(); }
	}
	IOService *hc = reinterpret_cast<IOService *>(mem);
	if (!hc->init(props) || !hc->attach(nub) || !hc->start(nub)) {
		OSSafeReleaseNULL(props);
		baldur_boot_log("BALDUR-UVC: virtual host controller start failed\n");
		return;
	}
	OSSafeReleaseNULL(props);
	hc->setName("BaldurVirtualUvcController");
	hc->registerService();

	/* Bring controller & virtual ports to power state 3 and reset ports to trigger UVCAssistant */
	if (hc->getPowerState() < 3) {
		(void)hc->powerStateWillChangeTo(kIOPMPowerOn, 3, hc);
		(void)hc->setPowerState(3, hc);
		(void)hc->powerStateDidChangeTo(kIOPMPowerOn, 3, hc);
	}
	IOSleep(40);
	for (uint32_t i = 0; i < kCamCount; ++i) {
		IOService *p = e->ports[i];
		if (!p) continue;
		if (p->getPowerState() < 3) {
			(void)p->powerStateWillChangeTo(kIOPMPowerOn, 3, p);
			(void)p->setPowerState(3, p);
			(void)p->powerStateDidChangeTo(kIOPMPowerOn, 3, p);
		}
		(void)slidHelper<PortResetFn>(BALDUR_UVC_HELP_PORT_RESET)(p, 0, 0);
		IOSleep(80);
	}
	baldur_boot_log("BALDUR-UVC: published %u native UVC 1.1 camera(s) for macOS UVCAssistant\n", portCount);
}
