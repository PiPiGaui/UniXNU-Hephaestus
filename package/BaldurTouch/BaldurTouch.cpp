// SPDX-License-Identifier: BSD-2-Clause-Patent
// Baldur (TB323FU / SM8850P) Touch, Stylus, Physical Buttons, and Magnetic Folio Lid Driver.
//
// Hardware (verified against tb323fu-linux baldur-touch.dtsi, baldur-keys.dtsi,
// kaanapali.dtsi, and gcc-kaanapali.c):
//   - Touch/Pen IC: Novatek NT36536 TDDI on QUP4 SE0 / SPI19 (0x01A80000), 19.2 MHz
//     * QUP4 Wrapper: 0x01AC0000, GCC+0x52018 bits 22..26 (m_ahb,s_ahb,core,core2x,s0)
//     * TLMM GPIOs: 48=MISO, 49=MOSI, 50=CLK, 51=CS (func 1), INT=GPIO 158 (active-high),
//       RST=GPIO 66 (pull-up, 16mA), TVDD=L4B_E0 1.8V
//     * Firmware: novatek_ts_fw.bin from BaldurAddonFw (local NGPUADD2 injection)
//   - Physical Buttons:
//     * Power & Volume Down: PMK8850 PON (SPMI v8 SID 0, PID 0x13, RT_STS 0x10 bit7=PWR, bit6=RESIN)
//     * Volume Up: TLMM GPIO 101 (active-low, pull-up)
//     * macOS 420ms minimum power-press hold for loginwindow sleep/wake
//   - Magnetic Folio Cover Hall Switch (ROHM BU52053NVX):
//     * TLMM GPIO 65 (active-low, externally pulled up on PMH0101 LDO1 / L1B_E0 1.8V)
//     * 50ms debounce, updates native_keyboard_lid_closed, controls backlight & clamshell state

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "../BaldurHardware.h"
#include "../BaldurPlatformIpc/BaldurGccArbiter.h"
#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"
#include "BaldurNt36536.h"
#include "BaldurTouch.h"

extern "C" {
int  baldur_addon_fw_get_cached(const char *name, const uint8_t **out_data, size_t *out_size) __attribute__((weak_import));
void baldur_backlight_power(bool on) __attribute__((weak_import));
void baldur_cpufreq_kick_touch(void) __attribute__((weak_import));

volatile uint32_t native_keyboard_lid_closed = 0;
}

namespace {

/* GENI SPI register offsets (Qualcomm QUPv3 SE GENI) */
constexpr uint32_t kGeniFwRevision     = 0x0068u;
constexpr uint32_t kGeniClkSel         = 0x007Cu;
constexpr uint32_t kGeniSerMClkCfg     = 0x0048u;
constexpr uint32_t kGeniSerSClkCfg     = 0x004Cu;
constexpr uint32_t kGeniStatus         = 0x0040u;
constexpr uint32_t kGeniIos            = 0x0908u;
constexpr uint32_t kSeSpiCpha          = 0x0224u;
constexpr uint32_t kSeSpiLoopback      = 0x022Cu;
constexpr uint32_t kSeSpiCpol          = 0x0230u;
constexpr uint32_t kSeSpiDemuxSel      = 0x0250u;
constexpr uint32_t kSeSpiDemuxOutputInv = 0x0254u;
constexpr uint32_t kSeSpiTransCfg      = 0x025Cu;
constexpr uint32_t kSeSpiWordLen       = 0x0268u;
constexpr uint32_t kSeSpiTxTransLen    = 0x026Cu;
constexpr uint32_t kSeSpiRxTransLen    = 0x0270u;
constexpr uint32_t kSeSpiPrePostCmdDly = 0x0274u;
constexpr uint32_t kSeSpiDelayCounters = 0x0278u;
constexpr uint32_t kSeGeniTxPackingCfg0 = 0x0260u;
constexpr uint32_t kSeGeniTxPackingCfg1 = 0x0264u;
constexpr uint32_t kSeGeniRxPackingCfg0 = 0x0284u;
constexpr uint32_t kSeGeniRxPackingCfg1 = 0x0288u;
constexpr uint32_t kSeGeniMCmd0        = 0x0600u;
constexpr uint32_t kSeGeniMCmdCtrl     = 0x0604u;
constexpr uint32_t kSeGeniMIrqStatus   = 0x0610u;
constexpr uint32_t kSeGeniMIrqEn       = 0x0614u;
constexpr uint32_t kSeGeniMIrqClear    = 0x0618u;
constexpr uint32_t kSeGeniTxFifo       = 0x0700u;
constexpr uint32_t kSeGeniRxFifo       = 0x0780u;
constexpr uint32_t kSeGeniTxFifoStat   = 0x0800u;
constexpr uint32_t kSeGeniRxFifoStat   = 0x0804u;
constexpr uint32_t kSeGeniTxWatermark  = 0x080Cu;
constexpr uint32_t kSeDmaModeEn        = 0x0258u;
constexpr uint32_t kSeHwParam0         = 0x0E24u;

constexpr uint32_t kSpiCmdTxOnly       = 1u << 27;
constexpr uint32_t kSpiCmdRxOnly       = 2u << 27;
constexpr uint32_t kSpiCmdTxRx         = 3u << 27;
constexpr uint32_t kSpiParamFragment   = 1u << 0;
constexpr uint32_t kMIrqCmdDone        = 1u << 0;
constexpr uint32_t kMIrqCmdCancel      = 1u << 11;
constexpr uint32_t kMIrqCmdAbort       = 1u << 12;

/* GCC QUP4 SE0 / SPI19 offsets */
constexpr uint32_t kGccGpll0Vote       = 0x52020u;
constexpr uint32_t kGccQup4VoteMask    = 0x07C00000u; /* bits 22..26 */
constexpr uint32_t kGccQup4S0Cbcr      = 0xA9004u;
constexpr uint32_t kGccQup4S0CmdRcgr   = 0xA9014u;
constexpr uint32_t kGccQup4S0CfgRcgr   = 0xA9018u;
constexpr uint32_t kGccQup4S0CmdDfsr   = 0xA9028u;
constexpr uint32_t kGccQup4S0PerfCfg   = 0xA9030u;

struct RegWin {
    IOMemoryMap *map;
    volatile uint8_t *va;
};

struct BaldurTouchState {
    RegWin gcc;
    RegWin tlmm;
    RegWin se19;
    uint32_t txFifoDepth;
    struct baldur_nvt_dev nvt;
    uint8_t *txScratch;
    uint8_t *rxScratch;
    volatile uint32_t started;
    volatile uint32_t panelAwake;
    volatile uint32_t touchFrames;
    volatile uint32_t penFrames;
    volatile uint32_t btnEvents;
    bool fwLoaded;
};

static BaldurTouchState *gTs = nullptr;

inline uint32_t rd32(volatile uint8_t *b, uint32_t off)
{
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(b + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

inline void wr32(volatile uint8_t *b, uint32_t off, uint32_t val)
{
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(b + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

bool mapWin(RegWin &w, uint64_t phys, uint64_t size)
{
    if (w.va) return true;
    IODeviceMemory *m = IODeviceMemory::withRange(phys, size);
    if (!m) return false;
    w.map = m->map(kIOMapAnywhere | kIOMapInhibitCache);
    m->release();
    if (!w.map) return false;
    w.va = reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress());
    return w.va != nullptr;
}

/* Polled GENI SPI FIFO transfer (supports arbitrary length up to 4 KiB chunks cleanly,
 * avoiding any SMMU translation/cache hazard during host-download). */
int geniSpiTransfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len)
{
    BaldurTouchState *st = static_cast<BaldurTouchState *>(ctx);
    if (!st || !st->se19.va || len == 0 || len > 0xFFFFu) {
        return -22;
    }
    volatile uint8_t *se = st->se19.va;

    /* Ensure idle before starting. */
    for (unsigned i = 0; i < 2000; i++) {
        if ((rd32(se, kGeniStatus) & 0x0001u) == 0u) break;
        IODelay(1);
    }

    wr32(se, kSeGeniMIrqClear, 0xFFFFFFFFu);
    wr32(se, kSeDmaModeEn, 0u); /* Pure FIFO mode */

    /* 1-byte per vector packing (4 bytes per 32-bit FIFO word, little-endian). */
    wr32(se, kSeGeniTxPackingCfg0, 0x000FE100u);
    wr32(se, kSeGeniTxPackingCfg1, 0x000FE100u);
    wr32(se, kSeGeniRxPackingCfg0, 0x000FE100u);
    wr32(se, kSeGeniRxPackingCfg1, 0x000FE100u);
    wr32(se, kSeSpiWordLen, 8u - 4u); /* 8-bit words (reg = bits - 4) */

    uint32_t opcode = 0;
    if (tx && rx) {
        wr32(se, kSeSpiTxTransLen, (uint32_t)len);
        wr32(se, kSeSpiRxTransLen, (uint32_t)len);
        opcode = kSpiCmdTxRx;
    } else if (tx) {
        wr32(se, kSeSpiTxTransLen, (uint32_t)len);
        opcode = kSpiCmdTxOnly;
    } else {
        wr32(se, kSeSpiRxTransLen, (uint32_t)len);
        opcode = kSpiCmdRxOnly;
    }

    wr32(se, kSeGeniMCmd0, opcode);

    size_t txOff = 0;
    size_t rxOff = 0;
    uint32_t depth = st->txFifoDepth ? st->txFifoDepth : 16u;
    uint32_t timeoutUs = (uint32_t)(len * 10u + 50000u);
    uint32_t waitedUs = 0;

    while (waitedUs < timeoutUs) {
        /* Pump TX FIFO */
        if (tx && txOff < len) {
            uint32_t used = rd32(se, kSeGeniTxFifoStat) & 0x0FFFFFFFu;
            while (txOff < len && used < depth) {
                uint32_t w = 0;
                for (unsigned b = 0; b < 4u && txOff < len; b++, txOff++) {
                    w |= ((uint32_t)tx[txOff]) << (b * 8u);
                }
                wr32(se, kSeGeniTxFifo, w);
                used++;
            }
        }

        /* Drain RX FIFO */
        if (rx && rxOff < len) {
            uint32_t avail = rd32(se, kSeGeniRxFifoStat) & 0x0FFFFFFFu;
            while (rxOff < len && avail > 0u) {
                uint32_t w = rd32(se, kSeGeniRxFifo);
                for (unsigned b = 0; b < 4u && rxOff < len; b++, rxOff++) {
                    rx[rxOff] = (uint8_t)((w >> (b * 8u)) & 0xFFu);
                }
                avail--;
            }
        }

        uint32_t irq = rd32(se, kSeGeniMIrqStatus);
        if (irq & kMIrqCmdDone) {
            /* Drain any trailing RX bytes after CMD_DONE. */
            if (rx && rxOff < len) {
                uint32_t avail = rd32(se, kSeGeniRxFifoStat) & 0x0FFFFFFFu;
                while (rxOff < len && avail > 0u) {
                    uint32_t w = rd32(se, kSeGeniRxFifo);
                    for (unsigned b = 0; b < 4u && rxOff < len; b++, rxOff++) {
                        rx[rxOff] = (uint8_t)((w >> (b * 8u)) & 0xFFu);
                    }
                    avail--;
                }
            }
            wr32(se, kSeGeniMIrqClear, irq);
            return ((tx && txOff < len) || (rx && rxOff < len)) ? -5 : 0;
        }
        IODelay(2);
        waitedUs += 2;
    }

    /* Timeout: cancel & abort cleanly so the SE never wedges. */
    wr32(se, kSeGeniMCmdCtrl, 1u << 1);
    IODelay(100);
    if (rd32(se, kGeniStatus) & 1u) {
        wr32(se, kSeGeniMCmdCtrl, 1u << 2);
        IODelay(100);
    }
    wr32(se, kSeGeniMIrqClear, 0xFFFFFFFFu);
    return -110;
}

void nvtDelayMs(void *, uint32_t ms)
{
    if (ms > 0) IOSleep(ms);
}

bool initSpi19Hardware(BaldurTouchState *st)
{
    /* 1. Vote TVDD (L4B_E0 1.8V) via RPMh (matches baldur-touch.dtsi). */
    (void)baldur_rpmh_vote_vrm("L4B_E0", "ldob4", 1800u, 7u, true);

    /* 2. Enable GPLL0 + QUP4 SE0 clocks atomically via BaldurGccArbiter. */
    uint32_t gpll = rd32(st->gcc.va, kGccGpll0Vote);
    if (!(gpll & 1u)) {
        wr32(st->gcc.va, kGccGpll0Vote, gpll | 1u);
    }
    (void)baldur_gcc_52018_mmio_rmw(
        reinterpret_cast<volatile uint32_t *>(st->gcc.va + BALDUR_GCC_VOTE_REG_52018),
        BALDUR_GCC_OWNER_TOUCH, BALDUR_GCC_52018_QUP4_TOUCH_ALL, 0u, nullptr, nullptr);
    for (unsigned i = 0; i < 2000; i++) {
        if ((rd32(st->gcc.va, kGccQup4S0Cbcr) & (1u << 31)) == 0u) break;
        IODelay(2);
    }

    /* 3. Configure TLMM SPI19 pins (GPIOs 48..51 func 1), INT (158 input), RST (66 pull-up). */
    for (uint32_t pin = BALDUR_SPI19_GPIO_MISO; pin <= BALDUR_SPI19_GPIO_CS; pin++) {
        uint32_t pull = (pin == BALDUR_SPI19_GPIO_CS) ? 3u : 0u; /* CS pull-up */
        (void)baldur_tlmm_config_func(pin, 1u, pull, 3u /* 8mA */);
    }
    /* GPIO 158 INT: input, no pull (active-high per baldur-touch.dtsi). */
    (void)baldur_tlmm_config_gpio(BALDUR_TOUCH_GPIO_INT, false, false, 0u, 0u);
    /* GPIO 66 RST: pull-up, 16mA (drive-strength 7), leave high (do NOT assert reset). */
    (void)baldur_tlmm_config_gpio(BALDUR_TOUCH_GPIO_RST, false, true, 3u, 7u);

    /* 4. Check GENI protocol == SPI (1) and configure SPI Mode 0 @ <= 19.2 MHz. */
    uint32_t fwRev = rd32(st->se19.va, kGeniFwRevision);
    uint32_t proto = (fwRev >> 28) & 0xFu;
    uint32_t hw0 = rd32(st->se19.va, kSeHwParam0);
    st->txFifoDepth = (hw0 >> 16) & 0x3Fu;
    if (st->txFifoDepth == 0u) st->txFifoDepth = 16u;

    /* Select DFS slot 0 (typically 19.2 MHz XO) or configure direct XO 19.2 MHz, divider=2 -> 9.6 MHz safe. */
    uint32_t dfsr = rd32(st->gcc.va, kGccQup4S0CmdDfsr);
    if (dfsr & 1u) {
        wr32(st->se19.va, kGeniClkSel, 0u);
    } else {
        /* Direct RCG2: source 0 (bi_tcxo 19.2 MHz), div = 1. */
        wr32(st->gcc.va, kGccQup4S0CfgRcgr, 0u);
        wr32(st->gcc.va, kGccQup4S0CmdRcgr, 1u);
        IODelay(10);
    }
    /* SER_M_CLK_CFG: bit0=enable, bits[15:4]=div (div=2 -> 9.6 MHz rock-solid for NT36536). */
    wr32(st->se19.va, kGeniSerMClkCfg, (2u << 4) | 1u);
    wr32(st->se19.va, kSeSpiCpha, 0u);
    wr32(st->se19.va, kSeSpiCpol, 0u);
    wr32(st->se19.va, kSeSpiLoopback, 0u);
    wr32(st->se19.va, kSeSpiDemuxSel, 0u);
    wr32(st->se19.va, kSeSpiDemuxOutputInv, 0u);
    wr32(st->se19.va, kSeSpiTransCfg, 0u);
    wr32(st->se19.va, kSeSpiPrePostCmdDly, 0u);
    wr32(st->se19.va, kSeSpiDelayCounters, 0u);
    wr32(st->se19.va, kSeGeniMIrqEn, 0u); /* Polled */

    printf("BALDUR Touch: QUP4 SE0/SPI19 fw=%08x proto=%u fifo=%u dfsr=%x\n",
           fwRev, proto, st->txFifoDepth, dfsr);
    return (proto == 1u);
}

void touchWorker(void *, wait_result_t)
{
    BaldurTouchState *st = gTs;
    thread_set_thread_name(current_thread(), "baldur-touch");

    /* Wait briefly for IOHIDFamily and PlatformIpc. */
    IOSleep(2500);
    (void)baldur_hid_init();

    if (!initSpi19Hardware(st)) {
        printf("BALDUR Touch: SPI19 proto check failed; touch loop inactive\n");
        thread_terminate(current_thread());
        return;
    }

    st->nvt.ops.ctx      = st;
    st->nvt.ops.xfer     = geniSpiTransfer;
    st->nvt.ops.delay_ms = nvtDelayMs;
    st->nvt.tx_buf       = st->txScratch;
    st->nvt.rx_buf       = st->rxScratch;

    int rc = baldur_nvt_probe_chip(&st->nvt);
    printf("BALDUR Touch: NT36536 probe rc=%d id=%02x%02x%02x%02x%02x%02x casc=%d\n",
           rc, st->nvt.trim_id[0], st->nvt.trim_id[1], st->nvt.trim_id[2],
           st->nvt.trim_id[3], st->nvt.trim_id[4], st->nvt.trim_id[5],
           st->nvt.is_cascade ? 1 : 0);

    const uint8_t *fwData = nullptr;
    size_t fwSize = 0;
    if (baldur_addon_fw_get_cached &&
        baldur_addon_fw_get_cached("novatek_ts_fw.bin", &fwData, &fwSize) == 0 &&
        fwData && fwSize >= 4096u) {
        int dl = baldur_nvt_host_download(&st->nvt, fwData, fwSize);
        st->fwLoaded = (dl == 0);
        printf("BALDUR Touch: host-download (%zu B) rc=%d fw_ver=0x%02x max=%ux%u pid=0x%04x\n",
               fwSize, dl, st->nvt.fw_ver, st->nvt.abs_x_max, st->nvt.abs_y_max, st->nvt.pid);
    } else {
        printf("BALDUR Touch: novatek_ts_fw.bin not staged in NGPUADD2; probing live FW info\n");
        if (baldur_nvt_get_fw_info(&st->nvt) == 0) {
            st->fwLoaded = true;
            printf("BALDUR Touch: live FW ver=0x%02x max=%ux%u\n",
                   st->nvt.fw_ver, st->nvt.abs_x_max, st->nvt.abs_y_max);
        }
    }

    if (!st->fwLoaded) {
        thread_terminate(current_thread());
        return;
    }

    struct baldur_touch_frame frame;
    bool prevHadTouch = false;
    bool prevHadPen = false;
    uint16_t scanTime = 0;

    for (;;) {
        if (__atomic_load_n(&native_keyboard_lid_closed, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&st->panelAwake, __ATOMIC_ACQUIRE) == 0u) {
            IOSleep(25);
            continue;
        }

        /* GPIO 158 INT is active-high per baldur-touch.dtsi; poll every 4ms when idle,
         * 2ms when active (250-500 Hz responsiveness matching 165 Hz display!). */
        uint32_t intLvl = rd32(st->tlmm.va, BALDUR_TOUCH_GPIO_INT * (uint32_t)BALDUR_TLMM_PIN_STRIDE + 4u) & 1u;
        if (intLvl == 0u && !prevHadTouch && !prevHadPen) {
            IOSleep(4);
            continue;
        }

        int frc = baldur_nvt_read_frame(&st->nvt, &frame);
        if (frc == 1) {
            /* WDT recovery requested by NT36536. */
            if (fwData && fwSize >= 4096u) {
                baldur_nvt_sw_reset_idle(&st->nvt);
                (void)baldur_nvt_host_download(&st->nvt, fwData, fwSize);
            }
            IOSleep(10);
            continue;
        }
        if (frc != 0) {
            IOSleep(4);
            continue;
        }

        uint64_t nowAbs = mach_absolute_time();
        scanTime = (uint16_t)(scanTime + 40u);

        if (frame.count > 0u || prevHadTouch) {
            if (baldur_hid_publish_touch(&frame, scanTime, nowAbs) == 0) {
                __atomic_fetch_add(&st->touchFrames, 1u, __ATOMIC_RELAXED);
            }
            if (frame.count > 0u && baldur_cpufreq_kick_touch) {
                baldur_cpufreq_kick_touch();
            }
            prevHadTouch = (frame.count > 0u);
        }

        if (frame.pen_valid && (frame.pen.present || prevHadPen)) {
            if (baldur_hid_publish_pen(&frame.pen, nowAbs) == 0) {
                __atomic_fetch_add(&st->penFrames, 1u, __ATOMIC_RELAXED);
            }
            if (frame.pen.present && baldur_cpufreq_kick_touch) {
                baldur_cpufreq_kick_touch();
            }
            prevHadPen = (frame.pen.present != 0u);
        }

        IOSleep((prevHadTouch || prevHadPen) ? 2u : 4u);
    }
}

void buttonsAndLidWorker(void *, wait_result_t)
{
    BaldurTouchState *st = gTs;
    thread_set_thread_name(current_thread(), "baldur-btns-lid");

    IOSleep(2800);
    (void)baldur_hid_init();

    /* Keep Hall sensor VDDIO rail (L1B_E0 1.8V) powered (patch 0246). */
    (void)baldur_rpmh_vote_vrm("L1B_E0", "ldob1", 1800u, 7u, true);

    /* Configure Vol+ (TLMM GPIO 101, input, pull-up) and Hall Lid (GPIO 65, input, no pull). */
    (void)baldur_tlmm_config_gpio(BALDUR_VOL_UP_GPIO, false, false, 3u, 0u);
    (void)baldur_tlmm_config_gpio(BALDUR_LID_HALL_GPIO, false, false, 0u, 0u);

    uint32_t lastMask = 0;
    uint64_t powerHoldUntil = 0;
    uint64_t powerHoldDelta = 0;
    nanoseconds_to_absolutetime(420ULL * NSEC_PER_MSEC, &powerHoldDelta);

    bool lidClosed = false;
    uint32_t lidDebounceCnt = 0;

    printf("BALDUR Buttons/Lid: monitoring PMK8850 PON + GPIO101(Vol+) + GPIO65(Hall Lid)\n");

    for (;;) {
        uint32_t mask = 0;

        /* PMK8850 PON RT_STS (SID 0, PID 0x13, reg 0x10): bit7=Power, bit6=Resin(Vol-). */
        uint8_t ponSts = 0;
        if (baldur_spmi_read8(0u, BALDUR_SPMI_PON_PPID, 0x10u, &ponSts) == 0) {
            if (ponSts & 0x80u) mask |= BALDUR_BTN_POWER;
            if (ponSts & 0x40u) mask |= BALDUR_BTN_VOL_DOWN;
        }

        /* TLMM GPIO 101 Vol+ (active-low). */
        if ((rd32(st->tlmm.va, BALDUR_VOL_UP_GPIO * (uint32_t)BALDUR_TLMM_PIN_STRIDE + 4u) & 1u) == 0u) {
            mask |= BALDUR_BTN_VOL_UP;
        }

        /* macOS loginwindow requires >= 350ms power press; hold brief taps to 420ms. */
        uint64_t nowAbs = mach_absolute_time();
        if ((mask & BALDUR_BTN_POWER) && !(lastMask & BALDUR_BTN_POWER)) {
            powerHoldUntil = nowAbs + powerHoldDelta;
        } else if (!(mask & BALDUR_BTN_POWER) && (lastMask & BALDUR_BTN_POWER) &&
                   powerHoldUntil != 0ULL && nowAbs < powerHoldUntil) {
            mask |= BALDUR_BTN_POWER;
        } else if (!(mask & BALDUR_BTN_POWER) || nowAbs >= powerHoldUntil) {
            if (!(mask & BALDUR_BTN_POWER)) powerHoldUntil = 0ULL;
        }

        if (mask != lastMask) {
            lastMask = mask;
            if (baldur_hid_publish_buttons(mask) == 0) {
                __atomic_fetch_add(&st->btnEvents, 1u, __ATOMIC_RELAXED);
            }
        }

        /* TLMM GPIO 65 Hall Lid Switch (active-low, 50ms debounce = 3 consecutive 20ms polls). */
        bool rawClosed = ((rd32(st->tlmm.va, BALDUR_LID_HALL_GPIO * (uint32_t)BALDUR_TLMM_PIN_STRIDE + 4u) & 1u) == 0u);
        if (rawClosed != lidClosed) {
            if (++lidDebounceCnt >= 3u) {
                lidClosed = rawClosed;
                lidDebounceCnt = 0u;
                __atomic_store_n(&native_keyboard_lid_closed, lidClosed ? 1u : 0u, __ATOMIC_RELEASE);
                printf("BALDUR Lid: magnetic folio %s\n", lidClosed ? "CLOSED" : "OPENED");
                baldur_hid_notify_lid(lidClosed);
                if (baldur_backlight_power) {
                    baldur_backlight_power(!lidClosed);
                }
            }
        } else {
            lidDebounceCnt = 0u;
        }

        IOSleep(20);
    }
}

} /* namespace */

extern "C" {

void baldur_touch_start(void)
{
    unsigned touchArg = 1u;
    if (PE_parse_boot_argn("touch", &touchArg, sizeof(touchArg)) && touchArg == 0u) {
        return;
    }
    if (!gTs) {
        gTs = static_cast<BaldurTouchState *>(IOMallocZeroData(sizeof(BaldurTouchState)));
        if (!gTs) return;
        gTs->txScratch = static_cast<uint8_t *>(IOMallocZeroData(BALDUR_NVT_XFER_CHUNK + 16u));
        gTs->rxScratch = static_cast<uint8_t *>(IOMallocZeroData(BALDUR_NVT_XFER_CHUNK + 16u));
        if (!gTs->txScratch || !gTs->rxScratch) return;
        gTs->panelAwake = 1u;
    }
    if (__atomic_exchange_n(&gTs->started, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    if (!mapWin(gTs->gcc, BALDUR_GCC_PA, 0xB0000ULL) ||
        !mapWin(gTs->tlmm, BALDUR_TLMM_PA, BALDUR_TLMM_SIZE) ||
        !mapWin(gTs->se19, BALDUR_SPI19_PA, BALDUR_SPI19_SIZE)) {
        printf("BALDUR Touch: MMIO map failed\n");
        return;
    }

    thread_t t1 = nullptr;
    if (kernel_thread_start(touchWorker, nullptr, &t1) == KERN_SUCCESS) {
        thread_deallocate(t1);
    }
    thread_t t2 = nullptr;
    if (kernel_thread_start(buttonsAndLidWorker, nullptr, &t2) == KERN_SUCCESS) {
        thread_deallocate(t2);
    }
}

void baldur_touch_set_panel_awake(bool awake)
{
    if (gTs) {
        __atomic_store_n(&gTs->panelAwake, awake ? 1u : 0u, __ATOMIC_RELEASE);
    }
}

void baldur_touch_get_stats(uint32_t *touch_frames, uint32_t *pen_frames,
                            uint32_t *btn_events, uint32_t *lid_closed)
{
    if (touch_frames) *touch_frames = gTs ? __atomic_load_n(&gTs->touchFrames, __ATOMIC_RELAXED) : 0u;
    if (pen_frames)   *pen_frames   = gTs ? __atomic_load_n(&gTs->penFrames, __ATOMIC_RELAXED) : 0u;
    if (btn_events)   *btn_events   = gTs ? __atomic_load_n(&gTs->btnEvents, __ATOMIC_RELAXED) : 0u;
    if (lid_closed)   *lid_closed   = __atomic_load_n(&native_keyboard_lid_closed, __ATOMIC_ACQUIRE);
}

} /* extern "C" */
