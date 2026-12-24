// SPDX-License-Identifier: BSD-2-Clause-Patent
// Members of a second NativeLegacyDisplay. It shares the audited family
// bindings, never the primary's mapping, presenter, layers or PM callbacks.
// See UniXNU-sheng 7ef6081, ShengExternalDisplay.cpp (IOAV, hot plug).
bool tbExternal = false, tbExtConnected = false;
uint32_t tbExtWidth = 0, tbExtHeight = 0, tbExtHz = 60;
BaldurDpTiming tbExtModes[baldurVideo::DesktopCount] = {};
unsigned tbExtCount = 0, tbExtSelected = 0, tbExtCm = 0;
IOService *tbExtChild = nullptr;
bool tbExtBaselineReady = false, tbExtChildStarted = false;
IOPMPowerState tbExtPower[2] = {};
unsigned tbExtOpens = 0, tbExtOpenType = 0, tbExtOpenStatus = 0, tbExtLogged = 0;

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
        if (!tbExtDiscover()) return;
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
    tbExtDrain();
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
    words[0] = (1ULL << 32) / (tbExtHz ? tbExtHz : 60U);
    nanoseconds_to_absolutetime((words[0] * 1000000000ULL) >> 32, &words[1]);
    if (fixed) { words[2] = words[0]; words[3] = words[1]; }
    return true;
}
