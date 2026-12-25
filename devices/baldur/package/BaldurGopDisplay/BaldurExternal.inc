// SPDX-License-Identifier: BSD-2-Clause-Patent
// Members of a second NativeLegacyDisplay. It shares the audited family
// bindings, never the primary's mapping, presenter, layers or PM callbacks.
// See UniXNU-sheng 7ef6081, ShengExternalDisplay.cpp (IOAV, hot plug).
bool tbExternal = false, tbExtConnected = false, tbExtAsleep = false;
uint32_t tbExtWidth = 0, tbExtHeight = 0, tbExtHz = 60;
BaldurDpTiming tbExtModes[baldurVideo::DesktopCount] = {};
unsigned tbExtCount = 0, tbExtSelected = 0, tbExtCm = 0;
IOService *tbExtChild = nullptr;
bool tbExtBaselineReady = false, tbExtChildStarted = false;
IOPMPowerState tbExtPower[2] = {};
unsigned tbExtOpens = 0, tbExtOpenType = 0, tbExtOpenStatus = 0, tbExtLogged = 0;

// Reduced-blanking timings can differ slightly from the rounded EDID Hz.
// Use the same period for the family's advertised cadence and the timer.
uint64_t tbExtPeriodNs() const
{
    if (tbExtSelected < tbExtCount && tbExtCount <= baldurVideo::DesktopCount) {
        const auto &m = tbExtModes[tbExtSelected];
        const uint64_t ht = m.width + m.h_front_porch + m.h_sync_width + m.h_back_porch;
        const uint64_t vt = m.height + m.v_front_porch + m.v_sync_width + m.v_back_porch;
        if (m.pclk_khz && ht && vt) return (ht * vt * 1000000ULL + m.pclk_khz / 2U) / m.pclk_khz;
    }
    return 1000000000ULL / (tbExtHz ? tbExtHz : 60U);
}

#include "BaldurExtModes.inc"
#include "BaldurExtSwap.inc"

void tbExtDimensions(unsigned selected)
{
    tbExtSelected = selected;
    const auto &m = tbExtModes[selected];
    tbExtWidth = m.width;
    tbExtHeight = m.height;
    tbExtHz = m.refresh_hz;
    installBootDimensions(tbExtWidth, tbExtHeight);
    setProperty("DisplayWidth", tbExtWidth, 32);
    setProperty("DisplayHeight", tbExtHeight, 32);
    setProperty("DPTimingModeId", 2000U + selected, 32);
}

bool tbExtDiscover()
{
    uint8_t edid[512];
    unsigned bytes = 0, selected = baldurVideo::DesktopCount;
    if (!baldur_dp_desktop_snapshot) return false;
    tbExtCount = baldur_dp_desktop_snapshot(tbExtModes, &selected, edid, &bytes);
    if (!tbExtCount || !tbExtPublish(tbExtModes, tbExtCount, selected, edid, bytes)) return false;
    tbExtCm = edid[21];
    tbExtDimensions(selected);
    if (auto *child = __atomic_load_n(&tbExtChild, __ATOMIC_ACQUIRE)) {
        child->setProperty("IODisplayEDID", edid, bytes);
        child->setProperty("DisplayVendorID", (uint32_t(edid[8]) << 8) | edid[9], 32);
        child->setProperty("DisplayProductID", edid[10] | (uint32_t(edid[11]) << 8), 32);
    }
    primary = false;
    return true;
}

void tbExtAnnounce(bool on)
{
    const uint32_t v = on ? 1U : 0U;
    OriginalLegacyStateRequest state = {0, v, 0, v, 1, {}};
    native_legacy_parent_apply_state_request(this, &state, false);
}

void tbExtSetPower(bool on)
{
    if (IOWorkLoop *wl = getWorkLoop()) {
        wl->runAction([](OSObject *o, void *arg, void *, void *, void *) -> IOReturn {
            auto *d = static_cast<NativeLegacyDisplay *>(o);
            const bool awake = arg != nullptr;
            if (d->tbExtAsleep == !awake) return kIOReturnSuccess;
            d->tbExtAsleep = !awake;
            if (!awake) {
                d->tbExtNext = 0;
            } else if (d->tbExtTimer) {
                d->tbExtTimer->wakeAtTime(mach_absolute_time());
            }
            return kIOReturnSuccess;
        }, this, on ? reinterpret_cast<void *>(1) : nullptr);
    } else {
        tbExtAsleep = !on;
        if (!on) tbExtNext = 0;
    }
}

bool tbExtStart(IOService *provider)
{
    if (!baldur_dp_is_ready || !baldur_dp_set_mode || !baldur_dp_external_present ||
        !native_legacy_parent_start(this, provider)) return false;
    if (!tbExtBaseline() || !tbExtStartTimer()) {
        native_legacy_parent_stop(this, provider);
        return false;
    }
    tbExtAnnounce(true);
    tbExtPower[0].version = tbExtPower[1].version = 1;
    tbExtPower[1].capabilityFlags = kIOPMDeviceUsable;
    PMinit();
    logicalPM = initialized;
    if (logicalPM) {
        provider->joinPMtree(this);
        if (registerPowerDriver(this, tbExtPower, 2) == kIOReturnSuccess)
            changePowerStateToPriv(1);
    }
    IOLog("BALDUR-EXTDISP: offline ready pm=%u\n", unsigned(logicalPM));
    return true;
}

IOReturn tbExtClient(task_t task, void *security, UInt32 type, IOUserClient **client)
{
    const IOReturn result = native_legacy_parent_new_user_client(this, task, security, type, client);
    __atomic_store_n(&tbExtOpenType, type, __ATOMIC_RELAXED);
    __atomic_store_n(&tbExtOpenStatus, unsigned(result), __ATOMIC_RELAXED);
    __atomic_add_fetch(&tbExtOpens, 1U, __ATOMIC_RELEASE);
    return result;
}

void tbExtHotplug()
{
    const unsigned clients = __atomic_load_n(&tbExtOpens, __ATOMIC_ACQUIRE);
    if (clients != tbExtLogged) {
        tbExtLogged = clients;
        IOLog("BALDUR-EXTDISP: opens=%u lastType=%u status=%x online=%u\n", clients,
              __atomic_load_n(&tbExtOpenType, __ATOMIC_RELAXED),
              __atomic_load_n(&tbExtOpenStatus, __ATOMIC_RELAXED), unsigned(tbExtConnected));
    }
    const bool up = baldur_dp_is_ready();
    if (up == tbExtConnected) return;
    if (up) {
        if (tbExtDraining || tbExtDrainPending || !tbExtDiscover()) return;
        tbExtConnected = true;
        tbExtAnnounce(true);
        if (!tbExtChildStarted) {
            retain();
            thread_t thread = nullptr;
            if (kernel_thread_start(attachDisplayObject, this, &thread) == KERN_SUCCESS) {
                tbExtChildStarted = true;
                thread_deallocate(thread);
            } else release();
        }
        native_legacy_set_refresh_properties(this);
    } else {
        tbExtConnected = false;
        tbExtDrain();
        tbExtAnnounce(false);
    }
    baldur_gop_external_notify(this, up ? 1U : 0U);
    IOLog("BALDUR-EXTDISP: hotplug=%u timings=%u\n", unsigned(up), tbExtCount);
}

IOReturn tbExtSelect(uint32_t colorID, uint32_t timingID)
{
    const unsigned idx = timingID - 2000U;
    if (colorID != 200U || idx >= tbExtCount) return kIOReturnBadArgument;
    if (!tbExtConnected) return kIOReturnOffline;
    if (idx == tbExtSelected) return kIOReturnSuccess;
    if (tbExtDraining) return kIOReturnBusy;
    tbExtDrain();
    if (tbExtDrainPending) return kIOReturnBusy;
    if (!tbExtConnected) return kIOReturnOffline;
    if (!baldur_dp_set_mode(&tbExtModes[idx], false)) return kIOReturnNotReady;
    tbExtDimensions(idx);
    tbExtAnnounce(true);
    native_legacy_set_refresh_properties(this);
    IOLog("BALDUR-EXTDISP: mode %ux%u@%u tid=%u\n", tbExtWidth, tbExtHeight, tbExtHz, timingID);
    return kIOReturnSuccess;
}

bool tbExtRefresh(uint64_t *words, bool fixed)
{
    if (!words || !native_legacy_parent_refresh_attributes(this, words, fixed)) return false;
    const uint64_t ns = tbExtPeriodNs();
    words[0] = (ns << 32) / 1000000000ULL;
    nanoseconds_to_absolutetime(ns, &words[1]);
    if (fixed) { words[2] = words[0]; words[3] = words[1]; }
    return true;
}
