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

#include <IOKit/IOBufferMemoryDescriptor.h>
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
#include "GeniSpi.h"
int  baldur_addon_fw_get_cached(const char *name, const uint8_t **out_data, uint32_t *out_size) __attribute__((weak_import));
void baldur_backlight_power(bool on) __attribute__((weak_import));
void baldur_cpufreq_kick_touch(void) __attribute__((weak_import));
extern volatile uint32_t baldur_screen_state;

volatile uint32_t native_keyboard_lid_closed = 0;
}

namespace {

/* GCC QUP4 SE0 / SPI19 offsets & Apps-SMMU QUP4 SID 0x0523 (kaanapali.dtsi) */
constexpr uint32_t kGccGpll0Vote       = 0x52020u;
constexpr uint32_t kGccQup4VoteMask    = 0x07C00000u; /* bits 22..26 */
constexpr uint32_t kGccQup4CbcrMAhb    = 0x23548u;
constexpr uint32_t kGccQup4CbcrSAhb    = 0x2354Cu;
constexpr uint32_t kGccQup4CbcrCore    = 0x23550u;
constexpr uint32_t kGccQup4CbcrC2x     = 0x23564u;
constexpr uint32_t kGccQup4S0Cbcr      = 0xA9004u;
constexpr uint32_t kGccQup4S0CmdRcgr   = 0xA9014u;
constexpr uint32_t kGccQup4S0CfgRcgr   = 0xA9018u;
constexpr uint32_t kGccQup4S0CmdDfsr   = 0xA9028u;
constexpr uint32_t kGccQup4S0PerfCfg   = 0xA9030u;
constexpr uint32_t kGccQup4S0PerfM     = 0xA9070u;
constexpr uint32_t kGccQup4S0PerfN     = 0xA90B0u;

constexpr uint64_t kQup4WrapPa         = 0x01AC0000ULL;
constexpr uint64_t kQup4WrapSize       = 0x00004000ULL;
constexpr uint32_t kQup4SmmuSid        = 0x00000523u;
constexpr size_t   kGeniDmaBufSize     = 16384u; /* > BALDUR_NVT_XFER_CHUNK + 16 */

struct RegWin {
    IOMemoryMap *map;
    volatile uint8_t *va;
};

struct BaldurTouchState {
    RegWin gcc;
    RegWin tlmm;
    RegWin qup4;
    RegWin se19;
    struct geni_spi spi;
    uint32_t txFifoDepth;
    IOBufferMemoryDescriptor *dmaTxDesc;
    IOBufferMemoryDescriptor *dmaRxDesc;
    uint8_t *dmaTxVirt;
    uint8_t *dmaRxVirt;
    uint64_t dmaTxPhys;
    uint64_t dmaRxPhys;
    int16_t smmuSlot;
    int16_t smmuBank;
    bool useGpioSpi;
    bool panelEnabled;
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

uint32_t spiSeRd(void *ctx, uint32_t reg)
{
    BaldurTouchState *st = static_cast<BaldurTouchState *>(ctx);
    return rd32(st->se19.va, reg);
}

void spiSeWr(void *ctx, uint32_t reg, uint32_t val)
{
    BaldurTouchState *st = static_cast<BaldurTouchState *>(ctx);
    wr32(st->se19.va, reg, val);
}

uint32_t spiWrapRd(void *ctx, uint32_t reg)
{
    BaldurTouchState *st = static_cast<BaldurTouchState *>(ctx);
    return rd32(st->qup4.va, reg);
}

void spiWrapWr(void *ctx, uint32_t reg, uint32_t val)
{
    BaldurTouchState *st = static_cast<BaldurTouchState *>(ctx);
    wr32(st->qup4.va, reg, val);
}

void spiDelayUs(void *, unsigned us)
{
    if (us > 0u) IODelay(us);
}

void geniDmaClean(void *, void *virt, size_t len)
{
    uintptr_t a = reinterpret_cast<uintptr_t>(virt) & ~63ULL;
    uintptr_t end = reinterpret_cast<uintptr_t>(virt) + len;
    for (; a < end; a += 64u) {
        __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void geniDmaCleanInval(void *, void *virt, size_t len)
{
    uintptr_t a = reinterpret_cast<uintptr_t>(virt) & ~63ULL;
    uintptr_t end = reinterpret_cast<uintptr_t>(virt) + len;
    for (; a < end; a += 64u) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

/* SM8850 qsmmu-v500 (apps-smmu@15000000) Stage-1 M=0 translate bypass for QUP4 SID 0x0523.
 * Note: On SM8850 qsmmu-v500, S2CR TYPE=BYPASS (1<<16) reads back as FAULT; routing S2CR
 * TYPE=TRANSLATE to an M=0 context bank (CBA2R=1, CBAR=0x10000) is required in hardware. */
bool smmuBypassQup4Sid(uint32_t sid, int16_t *slotOut, int16_t *bankOut)
{
    if (slotOut) *slotOut = -1;
    if (bankOut) *bankOut = -1;
    RegWin smmu = {};
    if (!mapWin(smmu, BALDUR_APPS_SMMU_PA, 0x100000ULL)) return false;
    if (baldur_apps_smmu_lock() != 0) {
        smmu.map->release();
        return false;
    }

    uint32_t idr0 = rd32(smmu.va, 0x20u);
    uint32_t idr1 = rd32(smmu.va, 0x24u);
    uint32_t idr2 = rd32(smmu.va, 0x28u);
    uint32_t count = idr0 & 0xFFu;
    uint32_t banks = idr1 & 0xFFu;
    uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    bool ok = false;

    if ((idr0 & (1u << 30)) && (idr2 & (1u << 12)) && !(idr1 >> 31) &&
        count > 0u && pages <= 128u && banks >= 2u && banks <= 128u &&
        (uint64_t)(pages + banks) * 4096ULL <= 0x100000ULL) {
        if (count > 128u) count = 128u;
        for (uint32_t attempt = 0u; attempt < 16u && attempt < banks - 1u; attempt++) {
            uint32_t bank = banks - 1u - attempt;
            uint32_t slot = 0xFFFFFFFFu;
            bool reuse = false, bad = false;
            uint32_t matches = 0u;
            for (uint32_t i = 0u; i < count; i++) {
                uint32_t smr = rd32(smmu.va, 0x800u + 4u * i);
                if (!(smr & 0x80000000u)) {
                    if (slot == 0xFFFFFFFFu) slot = i;
                    continue;
                }
                uint32_t s2cr = rd32(smmu.va, 0xC00u + 4u * i);
                uint32_t mask = (smr >> 16) & 0x7FFFu;
                bool match = (((smr ^ sid) & 0xFFFFu & ~mask) == 0u);
                bool ourBank = (((s2cr >> 16) & 3u) == 0u && (s2cr & 0xFFu) == bank);
                if (match) {
                    matches++;
                    if (matches > 1u || mask != 0u || !ourBank) { bad = true; break; }
                    reuse = true;
                    slot = i;
                } else if (ourBank) {
                    bad = true; break;
                }
            }
            if (bad || slot == 0xFFFFFFFFu) continue;

            uint32_t cb = (pages + bank) * 4096u;
            uint32_t sctlr = rd32(smmu.va, cb);
            if ((sctlr & 1u) != 0u) continue;
            if (reuse && (sctlr != 0u || rd32(smmu.va, 0x1000u + 4u * bank) != 0x10000u ||
                          (rd32(smmu.va, 0x1800u + 4u * bank) & ~1u) != 0u)) {
                continue;
            }
            if (!reuse) wr32(smmu.va, cb, 0u);
            if (rd32(smmu.va, cb) != 0u) continue;
            if (rd32(smmu.va, 0x1800u + 4u * bank) != 1u) wr32(smmu.va, 0x1800u + 4u * bank, 1u);
            if (!reuse) wr32(smmu.va, 0x1000u + 4u * bank, 0x10000u);
            if (rd32(smmu.va, 0x1800u + 4u * bank) != 1u ||
                rd32(smmu.va, 0x1000u + 4u * bank) != 0x10000u ||
                rd32(smmu.va, cb) != 0u) {
                continue;
            }
            if (!reuse) {
                wr32(smmu.va, 0xC00u + 4u * slot, bank);
                if (rd32(smmu.va, 0xC00u + 4u * slot) != bank) continue;
                wr32(smmu.va, 0x800u + 4u * slot, 0x80000000u | (sid & 0xFFFFu));
                if (rd32(smmu.va, 0x800u + 4u * slot) != (0x80000000u | (sid & 0xFFFFu))) continue;
            }
            if (slotOut) *slotOut = (int16_t)slot;
            if (bankOut) *bankOut = (int16_t)bank;
            ok = true;
            break;
        }
    }
    baldur_apps_smmu_unlock();
    smmu.map->release();
    return ok;
}

bool allocSpi19DmaBuffers(BaldurTouchState *st)
{
    if (st->dmaTxVirt && st->dmaRxVirt) return true;
    const IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
                              static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
    const uint64_t dmaMask = ~static_cast<uint64_t>(PAGE_MASK);
    st->dmaTxDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, opts, kGeniDmaBufSize, dmaMask);
    st->dmaRxDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, opts, kGeniDmaBufSize, dmaMask);
    if (!st->dmaTxDesc || !st->dmaRxDesc) return false;
    if (st->dmaTxDesc->prepare(kIODirectionInOut) != kIOReturnSuccess ||
        st->dmaRxDesc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        return false;
    }
    IOByteCount txSeg = 0, rxSeg = 0;
    uint64_t txPa = st->dmaTxDesc->getPhysicalSegment(0, &txSeg);
    uint64_t rxPa = st->dmaRxDesc->getPhysicalSegment(0, &rxSeg);
    if (!txPa || !rxPa || txSeg < kGeniDmaBufSize || rxSeg < kGeniDmaBufSize) {
        return false;
    }
    st->dmaTxVirt = reinterpret_cast<uint8_t *>(st->dmaTxDesc->getBytesNoCopy());
    st->dmaRxVirt = reinterpret_cast<uint8_t *>(st->dmaRxDesc->getBytesNoCopy());
    st->dmaTxPhys = txPa;
    st->dmaRxPhys = rxPa;
    return (st->dmaTxVirt != nullptr && st->dmaRxVirt != nullptr);
}

void initGpioSpiPins()
{
    (void)baldur_tlmm_config_gpio(BALDUR_SPI19_GPIO_MISO, false, false, 0u, 5u);
    (void)baldur_tlmm_config_gpio(BALDUR_SPI19_GPIO_MOSI, true,  false, 0u, 5u);
    (void)baldur_tlmm_config_gpio(BALDUR_SPI19_GPIO_CLK,  true,  false, 0u, 5u);
    (void)baldur_tlmm_config_gpio(BALDUR_SPI19_GPIO_CS,   true,  true,  3u, 5u);
    IODelay(10);
}

int gpioSpiTransfer(BaldurTouchState *st, const uint8_t *tx, uint8_t *rx, size_t len)
{
    if (!st || !st->tlmm.va || len == 0) return -22;
    constexpr uint32_t s = (uint32_t)BALDUR_TLMM_PIN_STRIDE;
    volatile uint32_t *mosiReg = reinterpret_cast<volatile uint32_t *>(st->tlmm.va + BALDUR_SPI19_GPIO_MOSI * s + 4u);
    volatile uint32_t *clkReg  = reinterpret_cast<volatile uint32_t *>(st->tlmm.va + BALDUR_SPI19_GPIO_CLK  * s + 4u);
    volatile uint32_t *misoReg = reinterpret_cast<volatile uint32_t *>(st->tlmm.va + BALDUR_SPI19_GPIO_MISO * s + 4u);
    volatile uint32_t *csReg   = reinterpret_cast<volatile uint32_t *>(st->tlmm.va + BALDUR_SPI19_GPIO_CS   * s + 4u);

    *clkReg = 0u;
    *csReg  = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    IODelay(1);

    uint32_t prevMosi = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        uint8_t outb = tx ? tx[i] : 0u;
        uint8_t inb = 0u;
        for (int b = 7; b >= 0; b--) {
            uint32_t mbit = ((outb >> b) & 1u) ? 2u : 0u;
            if (mbit != prevMosi) {
                *mosiReg = mbit;
                prevMosi = mbit;
            }
            __asm__ volatile("nop; nop" ::: "memory");
            *clkReg = 2u;
            __asm__ volatile("nop; nop" ::: "memory");
            if ((*misoReg & 1u) != 0u) {
                inb |= (uint8_t)(1u << b);
            }
            *clkReg = 0u;
            __asm__ volatile("nop; nop" ::: "memory");
        }
        if (rx) rx[i] = inb;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    IODelay(1);
    *csReg = 2u;
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}

/* GENI SPI19 SE-DMA / FIFO transfer with glitch-free software CS (GPIO 51) framing. */
int geniSpiTransfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len)
{
    BaldurTouchState *st = static_cast<BaldurTouchState *>(ctx);
    if (!st || len == 0 || len > 0xFFFFu) {
        return -22;
    }
    if (st->useGpioSpi) {
        return gpioSpiTransfer(st, tx, rx, len);
    }
    if (!st->se19.va || !st->tlmm.va) {
        return -22;
    }
    volatile uint32_t *csReg = reinterpret_cast<volatile uint32_t *>(
        st->tlmm.va + BALDUR_SPI19_GPIO_CS * (uint32_t)BALDUR_TLMM_PIN_STRIDE + 4u);
    *csReg = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    IODelay(1);
    int rc = geni_spi_transfer(&st->spi, tx, rx, len, 0);
    IODelay(1);
    *csReg = 2u;
    __asm__ volatile("dsb sy" ::: "memory");
    return rc;
}

void nvtDelayMs(void *, uint32_t ms)
{
    if (ms > 0) IOSleep(ms);
}

uint32_t calcDfsSlotHz(volatile uint8_t *gcc, uint32_t idx)
{
    uint32_t pcfg = rd32(gcc, kGccQup4S0PerfCfg + 4u * idx);
    uint32_t src  = (pcfg >> 8) & 7u;
    uint32_t hdiv = (pcfg & 0x1Fu) + 1u;
    uint64_t pHz  = (src == 0u) ? 19200000ULL : (src == 6u) ? 300000000ULL : (src == 1u) ? 600000000ULL : 0ULL;
    if (!pHz || !hdiv) return 0u;
    if (((pcfg >> 12) & 3u) != 0u) {
        uint32_t m = rd32(gcc, kGccQup4S0PerfM + 4u * idx) & 0xFFFFu;
        uint32_t notNM = rd32(gcc, kGccQup4S0PerfN + 4u * idx) & 0xFFFFu;
        uint32_t n = (~notNM + m) & 0xFFFFu;
        if (m && n) return (uint32_t)((2ULL * pHz * m) / ((uint64_t)hdiv * n));
    }
    return (uint32_t)((2ULL * pHz) / hdiv);
}

bool initSpi19Hardware(BaldurTouchState *st)
{
    /* 1. Vote TVDD (L4B_E0 1.8V) via RPMh (matches baldur-touch.dtsi). */
    (void)baldur_rpmh_vote_vrm("L4B_E0", "ldob4", 1800u, 7u, true);

    /* 2. Enable GPLL0 + all 5 QUP4 SE0 clocks atomically via BaldurGccArbiter. */
    uint32_t gpll = rd32(st->gcc.va, kGccGpll0Vote);
    if (!(gpll & 1u)) {
        wr32(st->gcc.va, kGccGpll0Vote, gpll | 1u);
    }
    (void)baldur_gcc_52018_mmio_rmw(
        reinterpret_cast<volatile uint32_t *>(st->gcc.va + BALDUR_GCC_VOTE_REG_52018),
        BALDUR_GCC_OWNER_TOUCH, BALDUR_GCC_52018_QUP4_TOUCH_ALL, 0u, nullptr, nullptr);

    static const uint32_t kCbcrs[5] = {
        kGccQup4CbcrMAhb, kGccQup4CbcrSAhb, kGccQup4CbcrCore, kGccQup4CbcrC2x, kGccQup4S0Cbcr
    };
    uint32_t dfsr = rd32(st->gcc.va, kGccQup4S0CmdDfsr);
    if ((dfsr & 1u) == 0u) {
        wr32(st->gcc.va, kGccQup4S0CfgRcgr, 0u); /* bi_tcxo 19.2 MHz, div=1 */
        wr32(st->gcc.va, kGccQup4S0CmdRcgr, rd32(st->gcc.va, kGccQup4S0CmdRcgr) | 1u);
        IODelay(20);
    }
    uint32_t cbcrMask = 0x1Fu;
    for (unsigned t = 0; t < 2000u; t++) {
        cbcrMask = 0u;
        for (unsigned k = 0; k < 5u; k++) {
            if (rd32(st->gcc.va, kCbcrs[k]) & (1u << 31)) cbcrMask |= (1u << k);
        }
        if (cbcrMask == 0u) break;
        IODelay(2);
    }
    if (cbcrMask != 0u) {
        printf("BALDUR Touch: clocks not ready cbcr=%x, skipping SPI19\n", cbcrMask);
        return false;
    }

    /* 3. Configure GPIO 158 INT (input, active-high) & GPIO 66 RST (pull-up, 16mA). */
    (void)baldur_tlmm_config_gpio(BALDUR_TOUCH_GPIO_INT, false, false, 0u, 0u);
    (void)baldur_tlmm_config_gpio(BALDUR_TOUCH_GPIO_RST, false, true, 3u, 7u);

    /* Mux GPIO 48..50 (MISO/MOSI/CLK) to func 1 (qup4_se0); keep GPIO 51 (CS) as manual GPIO HIGH! */
    (void)baldur_tlmm_config_func(BALDUR_SPI19_GPIO_MISO, 1u, 0u, 3u);
    (void)baldur_tlmm_config_func(BALDUR_SPI19_GPIO_MOSI, 1u, 0u, 3u);
    (void)baldur_tlmm_config_func(BALDUR_SPI19_GPIO_CLK,  1u, 0u, 3u);
    (void)baldur_tlmm_config_gpio(BALDUR_SPI19_GPIO_CS,   true, true, 3u, 5u);
    IODelay(20);

    /* 4. Check QUP4 SE0 protocol & FIFO_IF_DISABLE; set up SM8850 Apps-SMMU bypass + SE-DMA! */
    st->smmuSlot = -1;
    st->smmuBank = -1;
    uint32_t seRev = rd32(st->se19.va, GENI_FW_REVISION_RO);
    uint32_t ifDis = rd32(st->se19.va, GENI_IF_DISABLE_RO);
    uint32_t dmaEn = rd32(st->se19.va, SE_GENI_DMA_MODE_EN);
    bool wantDma = ((ifDis & GENI_FIFO_IF_DISABLE) != 0u) || (dmaEn != 0u);
    bool dmaReady = false;
    if (wantDma) {
        if (smmuBypassQup4Sid(kQup4SmmuSid, &st->smmuSlot, &st->smmuBank) &&
            allocSpi19DmaBuffers(st)) {
            dmaReady = true;
        }
    }

    if (wantDma && !dmaReady) {
        printf("BALDUR Touch: QUP4 SE-DMA unavailable (smmu=%d/%d); using TLMM GPIO-SPI\n",
               (int)st->smmuSlot, (int)st->smmuBank);
        initGpioSpiPins();
        st->useGpioSpi = true;
        return true;
    }

    memset(&st->spi, 0, sizeof(st->spi));
    st->spi.se.ctx              = st;
    st->spi.se.rd               = spiSeRd;
    st->spi.se.wr               = spiSeWr;
    st->spi.se.delay_us         = nullptr; /* Wire-speed spin poll */
    st->spi.wrapper.ctx         = st;
    st->spi.wrapper.rd          = spiWrapRd;
    st->spi.wrapper.wr          = spiWrapWr;
    st->spi.wrapper.delay_us    = spiDelayUs;
    st->spi.allow_fifo_disabled = 1;
    st->spi.poll_only           = 2; /* Keep SE_IRQ_EN latched internally while GIC IRQ 888 stays masked */
    st->spi.poll_limit          = 2000000u;
    if (dmaReady) {
        st->spi.use_dma         = 1;
        st->spi.dma.tx_virt     = st->dmaTxVirt;
        st->spi.dma.rx_virt     = st->dmaRxVirt;
        st->spi.dma.tx_phys     = st->dmaTxPhys;
        st->spi.dma.rx_phys     = st->dmaRxPhys;
        st->spi.dma.size        = kGeniDmaBufSize;
        st->spi.dma.clean       = geniDmaClean;
        st->spi.dma.clean_inval = geniDmaCleanInval;
        st->spi.dma.inval       = geniDmaCleanInval;
    }

    int irc = geni_spi_init(&st->spi);
    st->txFifoDepth = st->spi.info.tx_fifo_depth ? st->spi.info.tx_fifo_depth : 16u;
    uint32_t selIdx = 0u, seHz = 19200000u, reqHz = 9600000u;
    if (irc == 0) {
        (void)geni_spi_setup(&st->spi, 0u, 0u);
        wr32(st->se19.va, 0x278u /* SE_SPI_PRE_POST_CMD_DLY */, 0u);
        if (dfsr & 1u) {
            /* Pick clean DFS slot <= 100 MHz and divide to <= 19.2 MHz (NT36536 max 19.2 MHz). */
            for (uint32_t i = 0u; i < 8u; i++) {
                uint32_t hz = calcDfsSlotHz(st->gcc.va, i);
                if (hz >= 9600000u && hz <= 100000000u) {
                    selIdx = i;
                    seHz = hz;
                    uint32_t div = (hz + 16000000u - 1u) / 16000000u;
                    if (div < 1u) div = 1u;
                    reqHz = hz / div;
                    if (hz == 19200000u) { reqHz = 19200000u; break; }
                }
            }
        }
        (void)geni_spi_set_clock(&st->spi, reqHz, seHz, selIdx);
        st->useGpioSpi = false;
    } else {
        initGpioSpiPins();
        st->useGpioSpi = true;
    }

    printf("BALDUR Touch: SPI19 init=%d mode=%s fw=%08x if_dis=%x smmu=%d/%d cbcr=%x dfs=%x(%u->%uHz)\n",
           irc, st->useGpioSpi ? "gpio" : (dmaReady ? "dma" : "fifo"),
           seRev, ifDis, (int)st->smmuSlot, (int)st->smmuBank, cbcrMask, dfsr, seHz, reqHz);
    return true;
}

void touchWorker(void *, wait_result_t)
{
    BaldurTouchState *st = gTs;
    thread_set_thread_name(current_thread(), "baldur-touch");

    /* Wait briefly for IOHIDFamily and PlatformIpc. */
    IOSleep(2500);
    (void)baldur_hid_init(st->panelEnabled);

    if (!initSpi19Hardware(st)) {
        printf("BALDUR Touch: SPI19 unavailable; touch loop inactive\n");
        thread_terminate(current_thread());
        return;
    }

    st->nvt.ops.ctx      = st;
    st->nvt.ops.xfer     = geniSpiTransfer;
    st->nvt.ops.delay_ms = nvtDelayMs;
    st->nvt.tx_buf       = st->txScratch;
    st->nvt.rx_buf       = st->rxScratch;

    int rc = baldur_nvt_probe_chip(&st->nvt);
    if (rc != 0) {
        /* Pulse TP_RST (GPIO 66 active-low) once if chip was left asleep across warm reset. */
        (void)baldur_tlmm_config_gpio(BALDUR_TOUCH_GPIO_RST, true, false, 3u, 7u);
        IOSleep(12);
        (void)baldur_tlmm_config_gpio(BALDUR_TOUCH_GPIO_RST, true, true, 3u, 7u);
        IOSleep(35);
        (void)baldur_tlmm_config_gpio(BALDUR_TOUCH_GPIO_RST, false, true, 3u, 7u);
        rc = baldur_nvt_probe_chip(&st->nvt);
    }
    if (rc != 0 && !st->useGpioSpi) {
        /* Fallback to pure 4-wire TLMM GPIO-SPI if QUP4 SE-DMA failed link probe. */
        printf("BALDUR Touch: GENI probe rc=%d (snap irq=%x dmtx=%x dmrx=%x); retrying via GPIO-SPI\n",
               rc, st->spi.snap_irq, st->spi.snap_dma_tx, st->spi.snap_dma_rx);
        initGpioSpiPins();
        st->useGpioSpi = true;
        rc = baldur_nvt_probe_chip(&st->nvt);
    }
    printf("BALDUR Touch: NT36536 probe rc=%d id=%02x%02x%02x%02x%02x%02x casc=%d\n",
           rc, st->nvt.trim_id[0], st->nvt.trim_id[1], st->nvt.trim_id[2],
           st->nvt.trim_id[3], st->nvt.trim_id[4], st->nvt.trim_id[5],
           st->nvt.is_cascade ? 1 : 0);
    if (rc != 0) {
        printf("BALDUR Touch: probe failed, skipping firmware download\n");
        thread_terminate(current_thread());
        return;
    }

    const uint8_t *fwData = nullptr;
    uint32_t fwSize = 0;
    if (baldur_addon_fw_get_cached &&
        baldur_addon_fw_get_cached("novatek_ts_fw.bin", &fwData, &fwSize) == 0 &&
        fwData && fwSize >= 4096u) {
        printf("BALDUR Touch: loading NT36536 firmware (%u B)\n", fwSize);
        int dl = baldur_nvt_host_download(&st->nvt, fwData, (size_t)fwSize);
        st->fwLoaded = (dl == 0);
        printf("BALDUR Touch: host-download (%u B) rc=%d fw_ver=0x%02x max=%ux%u pid=0x%04x\n",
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
    bool loggedContact = false;
    uint16_t scanTime = 0;

    unsigned rawPollArg = 0u;
    (void)PE_parse_boot_argn("touch-raw-poll", &rawPollArg, sizeof(rawPollArg));
    const bool rawPoll = (rawPollArg != 0u);

    unsigned badFrames = 0;
    uint32_t idlePolls = 0;
    uint32_t liftConfirm = 0;
    for (;;) {
        if (__atomic_load_n(&native_keyboard_lid_closed, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&st->panelAwake, __ATOMIC_ACQUIRE) == 0u ||
            (__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1u) != 0u) {
            if (prevHadTouch) baldur_hid_cancel_touch();
            if (prevHadPen) baldur_hid_cancel_pen();
            prevHadTouch = false;
            prevHadPen = false;
            idlePolls = 0u;
            liftConfirm = 0u;
            IOSleep(25);
            continue;
        }
        baldur_hid_poll_display_pairing();

        /* GPIO 158 INT is active-high per baldur-touch.dtsi; do not hammer NT36536 SRAM at
         * 500 Hz while INT == 0 during drags (24 ms = 12 x 2 ms active fallback, 32 ms idle). */
        uint32_t intLvl = rd32(st->tlmm.va, BALDUR_TOUCH_GPIO_INT * (uint32_t)BALDUR_TLMM_PIN_STRIDE + 4u) & 1u;
        if (!rawPoll && intLvl == 0u) {
            if (prevHadTouch || prevHadPen) {
                if (++idlePolls < 12u) {
                    IOSleep(2);
                    continue;
                }
            } else if (++idlePolls < 8u) {
                IOSleep(4);
                continue;
            }
        }
        idlePolls = 0u;

        int frc = baldur_nvt_read_frame(&st->nvt, &frame);
        if (frc == 1) {
            if (prevHadTouch) baldur_hid_cancel_touch();
            if (prevHadPen) baldur_hid_cancel_pen();
            prevHadTouch = false;
            prevHadPen = false;
            liftConfirm = 0u;
            /* WDT recovery requested by NT36536. */
            if (fwData && fwSize >= 4096u) {
                baldur_nvt_sw_reset_idle(&st->nvt);
                (void)baldur_nvt_host_download(&st->nvt, fwData, (size_t)fwSize);
            }
            IOSleep(10);
            continue;
        }
        if (frc != 0) {
            if ((prevHadTouch || prevHadPen) && ++badFrames >= 25) {
                if (prevHadTouch) baldur_hid_cancel_touch();
                if (prevHadPen) baldur_hid_cancel_pen();
                prevHadTouch = false;
                prevHadPen = false;
                liftConfirm = 0u;
            }
            IOSleep(4);
            continue;
        }

        badFrames = 0;
        uint64_t nowAbs = mach_absolute_time();
        scanTime = (uint16_t)(scanTime + 40u);

        if (frame.count > 0u) {
            liftConfirm = 0u;
        }
        const bool deferLift = (!rawPoll && prevHadTouch && frame.count == 0u && ++liftConfirm < 2u);
        if (deferLift) {
            idlePolls = 11u; /* Re-read in 2 ms to confirm genuine lift vs torn SRAM frame */
        } else if (frame.count > 0u || prevHadTouch) {
            liftConfirm = 0u;
            if (frame.count > 0u && baldur_cpufreq_kick_touch) {
                baldur_cpufreq_kick_touch();
            }
            int hidRc = baldur_hid_publish_touch(&frame, scanTime, nowAbs);
            if (!loggedContact && frame.count > 0u) {
                printf("BALDUR Touch: first contact count=%u HID rc=%d\n", (unsigned)frame.count, hidRc);
                loggedContact = true;
            }
            if (hidRc == 0) {
                __atomic_fetch_add(&st->touchFrames, 1u, __ATOMIC_RELAXED);
            }
            prevHadTouch = (frame.count > 0u);
        }

        if (frame.pen_valid && (frame.pen.present || prevHadPen)) {
            if (frame.pen.present && baldur_cpufreq_kick_touch) {
                baldur_cpufreq_kick_touch();
            }
            if (baldur_hid_publish_pen(&frame.pen, nowAbs) == 0) {
                __atomic_fetch_add(&st->penFrames, 1u, __ATOMIC_RELAXED);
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
    (void)baldur_hid_init(st->panelEnabled);

    /* Keep Hall sensor VDDIO rail (L1B_E0 1.8V) powered (patch 0246). */
    (void)baldur_rpmh_vote_vrm("L1B_E0", "ldob1", 1800u, 7u, true);

    /* Configure Vol+ (TLMM GPIO 101, input, pull-up) and Hall Lid (GPIO 65, input, no pull). */
    (void)baldur_tlmm_config_gpio(BALDUR_VOL_UP_GPIO, false, false, 3u, 0u);
    (void)baldur_tlmm_config_gpio(BALDUR_LID_HALL_GPIO, false, false, 0u, 0u);

    uint32_t lastMask = 0;
    uint64_t powerHoldUntil = 0;
    uint64_t powerHoldDelta = 0;
    nanoseconds_to_absolutetime(420ULL * NSEC_PER_MSEC, &powerHoldDelta);
    bool prevPhysPower = false;
    bool suppressPowerUntilRelease = false;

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

        /* When the panel is asleep (baldur_screen_state != 0), consume the power tap as a pure
         * wake event via IOPMrootDomain::requestUserActive without forwarding a 420ms HID Power
         * hold (which would immediately trigger SACLockScreenImmediate and re-sleep 10s later). */
        const bool physPower = (mask & BALDUR_BTN_POWER) != 0u;
        if (physPower && !prevPhysPower &&
            __atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) != 0u) {
            suppressPowerUntilRelease = true;
            baldur_touch_set_panel_awake(true);
            baldur_hid_tickle_user_activity("baldur power wake");
            if (baldur_backlight_power) {
                baldur_backlight_power(true);
            }
        }
        prevPhysPower = physPower;
        if (suppressPowerUntilRelease) {
            if (physPower) {
                mask &= ~BALDUR_BTN_POWER;
                powerHoldUntil = 0ULL;
            } else {
                suppressPowerUntilRelease = false;
            }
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
                baldur_touch_set_panel_awake(!lidClosed);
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
        gTs->panelAwake = 1u;
    }
    if (__atomic_exchange_n(&gTs->started, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    if (!mapWin(gTs->tlmm, BALDUR_TLMM_PA, BALDUR_TLMM_SIZE)) {
        printf("BALDUR Touch: TLMM map failed\n");
        return;
    }

    /* Keep power, volume and lid handling independent of the touch controller. */
    unsigned panel = 1u;
    (void)PE_parse_boot_argn("touch-panel", &panel, sizeof(panel));
    if (panel && mapWin(gTs->gcc, BALDUR_GCC_PA, 0xB0000ULL) &&
        mapWin(gTs->qup4, kQup4WrapPa, kQup4WrapSize) &&
        mapWin(gTs->se19, BALDUR_SPI19_PA, BALDUR_SPI19_SIZE)) {
        gTs->txScratch = static_cast<uint8_t *>(IOMallocZeroData(BALDUR_NVT_XFER_CHUNK + 16u));
        gTs->rxScratch = static_cast<uint8_t *>(IOMallocZeroData(BALDUR_NVT_XFER_CHUNK + 16u));
        gTs->panelEnabled = gTs->txScratch && gTs->rxScratch;
        thread_t t1 = nullptr;
        if (gTs->panelEnabled && kernel_thread_start(touchWorker, nullptr, &t1) == KERN_SUCCESS) {
            thread_deallocate(t1);
        } else {
            gTs->panelEnabled = false;
        }
    }
    if (!gTs->panelEnabled) {
        printf("BALDUR Touch: buttons only (touch-panel=%u)\n", panel);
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
