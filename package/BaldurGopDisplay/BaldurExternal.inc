// SPDX-License-Identifier: BSD-2-Clause-Patent
// Members of a second NativeLegacyDisplay. It shares the audited family
// bindings, never the primary's mapping, presenter, layers or PM callbacks.
// See UniXNU-sheng 7ef6081, ShengExternalDisplay.cpp (IOAV, hot plug).
bool tbExternal = false, tbExtConnected = false;
uint32_t tbExtWidth = 0, tbExtHeight = 0, tbExtHz = 60;
BaldurDpTiming tbExtModes[3] = {};
unsigned tbExtCount = 0, tbExtSelected = 0, tbExtCm = 0;
IOService *tbExtChild = nullptr;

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
    unsigned bytes = 0, selected = 3;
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

bool tbExtStart(IOService *provider)
{
    if (!baldur_dp_is_ready || !baldur_dp_set_mode || !baldur_dp_external_present ||
        !native_legacy_parent_start(this, provider)) return false;
    if ((!tbExtCount && !tbExtDiscover()) || !tbExtStartTimer()) {
        native_legacy_parent_stop(this, provider);
        return false;
    }
    tbExtConnected = true;
    announcePoweredByFirmware();
    native_legacy_set_refresh_properties(this);
    native_legacy_hotplug_notify(this, 1);
    retain();
    thread_t thread = nullptr;
    if (kernel_thread_start(attachDisplayObject, this, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else release();
    IOLog("BALDUR-EXTDISP: ready %ux%u@%u timings=%u\n", tbExtWidth, tbExtHeight, tbExtHz, tbExtCount);
    return true;
}

void tbExtHotplug()
{
    const bool up = baldur_dp_is_ready();
    if (up == tbExtConnected) return;
    if (up) {
        if (!tbExtDiscover()) return;
        tbExtConnected = true;
        announcePoweredByFirmware();
        native_legacy_set_refresh_properties(this);
    } else {
        tbExtConnected = false;
        tbExtDrain();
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
