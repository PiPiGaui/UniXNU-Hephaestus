// SPDX-License-Identifier: BSD-2-Clause-Patent
// NativeLegacyDisplay built-in panel discrete refresh-rate modes (R165).
// Included inside NativeLegacyDisplay alongside BaldurOverlay.inc and BaldurExternal.inc.
// Completely isolated from external DisplayPort (Color ID 100 / Timing IDs 1000..1004
// vs external Color ID 200 / Timing IDs 2000+).
uint32_t tbPanelActive = BALDUR_PANEL_ID_120HZ;
uint32_t tbPanelPreferred = BALDUR_PANEL_ID_120HZ;
uint32_t tbPanelModeMask = (1U << 2); /* 120 Hz safe fallback until calibrated */
uint32_t tbPanelGeneration = 0U;
bool tbPanelCensusDone = false;
bool tbPanelModesReady = false;
bool tbPanelSwitching = false;

static NativeLegacyDisplay *tbPrimaryPanelSlot(NativeLegacyDisplay *setVal = nullptr, bool doSet = false)
{
    static NativeLegacyDisplay *gPrimaryPanel = nullptr;
    if (doSet) {
        __atomic_store_n(&gPrimaryPanel, setVal, __ATOMIC_RELEASE);
    }
    return __atomic_load_n(&gPrimaryPanel, __ATOMIC_ACQUIRE);
}

uint32_t tbPanelActiveHz() const
{
    const uint32_t hz = baldur_panel_mode_hz(tbPanelActive);
    if (hz >= 30U && hz <= 240U) {
        return hz;
    }
    const uint32_t live = baldur_dpu_live_hz();
    if (live >= 30U && live <= 240U) {
        return live;
    }
    unsigned bootHz = 120U;
    PE_parse_boot_argn("vsync", &bootHz, sizeof(bootHz));
    return (bootHz >= 30U && bootHz <= 240U) ? bootHz : 120U;
}

uint32_t tbPanelPreferredHz() const
{
    const uint32_t hz = baldur_panel_mode_hz(tbPanelPreferred);
    return (hz >= 30U && hz <= 240U) ? hz : tbPanelActiveHz();
}

void tbPanelEnsureCensus()
{
    if (tbExternal || !primary || tbPanelCensusDone) {
        return;
    }
    tbPanelCensusDone = true;
    unsigned mode = 0U;
    PE_parse_boot_argn("dpu-scanout", &mode, sizeof(mode));
    if (mode < 1U) {
        return;
    }
    PE_Video dv = {};
    uint32_t dw = 0U, dh = 0U;
    getDisplayDimensions(&dw, &dh);
    if (tbLandscape) {
        mode = 1U;
        dw = BALDUR_GOP_PANEL_WIDTH;
        dh = BALDUR_GOP_PANEL_HEIGHT;
    }
    if (!PE_current_console(&dv)) {
        /* Mode 1 is census-only and normally returns false; DFPS readiness and
         * boot-time 165 Hz bring-up are queried directly via baldur_dpu_dfps_*(). */
        (void)baldur_dpu_direct_start(dv.v_baseAddr, dw, dh, uint32_t(dv.v_rowBytes), mode);
    }
}

void tbPanelInitModes()
{
    if (tbExternal || !primary) {
        return;
    }
    tbPanelEnsureCensus();
    tbPrimaryPanelSlot(this, true);

    const bool dfpsOk = baldur_dpu_dfps_ready();
    uint32_t liveHz = baldur_dpu_live_hz();
    if (liveHz < 30U || liveHz > 240U) {
        liveHz = 120U;
    }
    const uint32_t liveId = baldur_panel_mode_id(liveHz);
    const uint32_t rollbacks = baldur_dpu_dfps_rollbacks();
    tbPanelGeneration = baldur_dpu_dfps_gen();

    if (dfpsOk) {
        uint32_t mask = BALDUR_PANEL_MODE_ALL_MASK;
        /* If boot-time 165 Hz attempt already rolled back to 120 Hz, hide 165 Hz
         * from System Settings so CoreDisplay never selects a known-failing mode. */
        if (rollbacks > 0U && liveHz != 165U) {
            mask &= ~(1U << 0);
        }
        tbPanelModeMask = mask;
        tbPanelPreferred = (liveId && baldur_panel_mode_enabled(mask, liveId)) ? liveId : BALDUR_PANEL_ID_120HZ;
        tbPanelActive = tbPanelPreferred;
    } else {
        const uint32_t onlyId = liveId ? liveId : BALDUR_PANEL_ID_120HZ;
        const int onlyIdx = baldur_panel_mode_index_by_id(onlyId);
        tbPanelModeMask = (onlyIdx >= 0) ? (1U << (unsigned)onlyIdx) : (1U << 2);
        tbPanelPreferred = onlyId;
        tbPanelActive = onlyId;
    }
    tbPanelModesReady = true;
    IOLog("BALDUR GopDisplay: panel modes ready dfps=%u mask=0x%x active=%u(%uHz) pref=%u(%uHz) gen=%u rb=%u\n",
          unsigned(dfpsOk), tbPanelModeMask, tbPanelActive, tbPanelActiveHz(),
          tbPanelPreferred, tbPanelPreferredHz(), tbPanelGeneration, rollbacks);
}

bool tbPanelPublishModes(uint32_t width, uint32_t height)
{
    if (!tbPanelModesReady) {
        tbPanelInitModes();
    }
    unsigned count = 0U;
    for (unsigned i = 0U; i < BALDUR_PANEL_MODE_COUNT; ++i) {
        if (tbPanelModeMask & (1U << i)) {
            ++count;
        }
    }
    if (count == 0U) {
        tbPanelModeMask = (1U << 2);
        tbPanelPreferred = BALDUR_PANEL_ID_120HZ;
        tbPanelActive = BALDUR_PANEL_ID_120HZ;
        count = 1U;
    }

    OSObject *color = native_legacy_ioav_color(2, 8, 0, 0, 0, 16, false, nullptr, nullptr, nullptr, nullptr);
    OSDictionary *attributes = OSDictionary::withCapacity(16);
    OSDictionary *product = OSDictionary::withCapacity(8);
    OSDictionary *chromaticity = OSDictionary::withCapacity(3);
    OSDictionary *white = point(20493, 21561);
    OSDictionary *transport = OSDictionary::withCapacity(2);
    OSDictionary *source = OSDictionary::withCapacity(7);
    OSDictionary *scaling = OSDictionary::withCapacity(2);
    OSArray *colors = OSArray::withCapacity(1);
    OSArray *timings = OSArray::withCapacity(count);
    OSArray *preferred = OSArray::withCapacity(1);
    OSArray *timingColors = OSArray::withCapacity(1);

    auto ident = [](OSObject *element, uint64_t id, uint32_t score) {
        auto base = reinterpret_cast<uint8_t *>(element);
        memcpy(base + kIOAVElementID, &id, 8);
        memcpy(base + kIOAVElementScore, &score, 4);
    };

    bool done = false;
    do {
        if (!color || !attributes || !product || !chromaticity || !white || !transport ||
            !source || !scaling || !colors || !timings || !preferred || !timingColors) {
            break;
        }
        ident(color, BALDUR_PANEL_COLOR_ID, BALDUR_PANEL_COLOR_ID);
        if (!colors->setObject(color) || !timingColors->setObject(color)) {
            break;
        }
        for (unsigned i = 0U; i < BALDUR_PANEL_MODE_COUNT; ++i) {
            if (!(tbPanelModeMask & (1U << i))) {
                continue;
            }
            const auto &m = kBaldurPanelModes[i];
            uint32_t td[20] = {};
            if (!baldur_panel_fill_ioav_timing(width, height, m.hz, td)) {
                break;
            }
            OSObject *te = native_legacy_ioav_timing(td, 2, 4);
            if (!te) {
                break;
            }
            ident(te, m.id, baldur_panel_mode_score(m.id, tbPanelPreferred, m.hz));
            native_legacy_ioav_timing_colors(te, timingColors);
            const bool added = timings->setObject(te) &&
                               (m.id != tbPanelPreferred || preferred->setObject(te));
            te->release();
            if (!added) {
                break;
            }
        }
        if (timings->getCount() != count || preferred->getCount() != 1U) {
            break;
        }
        if (!putString(product, "ManufacturerID", "UNX") || !putNumber(product, "ProductID", 0) ||
            !putNumber(product, "SerialNumber", 0) || !putString(product, "ProductName", "UniXNU Display")) {
            break;
        }
        if (!putPoint(chromaticity, "Red", 41943, 21627) || !putPoint(chromaticity, "Green", 19661, 39322) ||
            !putPoint(chromaticity, "Blue", 9830, 3932) || !putNumber(white, "Gamma", 144179)) {
            break;
        }
        if (!attributes->setObject("SupportsPQEOTF", kOSBooleanFalse) ||
            !attributes->setObject("ProductAttributes", product) ||
            !attributes->setObject("Chromaticity", chromaticity) ||
            !attributes->setObject("DefaultColorSpaceIsSRGB", native_legacy_gamma_mode() >= 2 ? kOSBooleanTrue : kOSBooleanFalse) ||
            !attributes->setObject("DefaultWhitePoint", white) ||
            !attributes->setObject("SupportsStandby", kOSBooleanTrue) ||
            !putNumber(attributes, "ContinuousFrequencySupport", 3) ||
            !putNumber(attributes, "NativeFormatHorizontalPixels", width) ||
            !putNumber(attributes, "NativeFormatVerticalPixels", height) ||
            !putNumber(attributes, "PreciseAspectRatio", ((uint64_t)width << 16) / height)) {
            break;
        }
        uint32_t pitch = 0U;
        if (getDotPitch(&pitch) == kIOReturnSuccess && pitch) {
            if (!putNumber(attributes, "MaxHorizontalImageSize", (width * 254ULL / pitch + 50ULL) / 100ULL) ||
                !putNumber(attributes, "MaxVerticalImageSize", (height * 254ULL / pitch + 50ULL) / 100ULL)) {
                break;
            }
        }
        if (!putString(transport, "Upstream", "Other") || !putString(transport, "Downstream", "Other")) {
            break;
        }
        if (!putNumber(source, "MaxSrcBufferWidth", 16384) || !putNumber(source, "MaxSrcBufferHeight", 16384) ||
            !putNumber(source, "MaxSrcRectWidth", 8192) || !putNumber(source, "MaxSrcRectTotal", 0) ||
            !putNumber(source, "IOMFBMaxCompressedSizeInBytes", 0) ||
            !putNumber(source, "IOMFBCompressionSupport", 0) ||
            !putNumber(source, "IOMFBAsyncRGBCompressionSupport", 0)) {
            break;
        }
        if (!putNumber(scaling, "RGBLayer_MinScaleFraction", 4) || !putNumber(scaling, "RGBLayer_MaxScale", 4)) {
            break;
        }
        done = setProperty("DisplayAttributes", attributes) && setProperty("Transport", transport) &&
               setProperty("ColorElements", colors) && setProperty("TimingElements", timings) &&
               setProperty("PreferredTimingElements", preferred) &&
               setProperty("DisplayWidth", width, 32) && setProperty("DisplayHeight", height, 32) &&
               setProperty("DPTimingModeId", tbPanelActive, 32) &&
               setProperty("IOMFBMaxSrcPixels", source) && setProperty("IOMFBScalingLimits", scaling);
    } while (false);

    OSSafeReleaseNULL(attributes);
    OSSafeReleaseNULL(product);
    OSSafeReleaseNULL(chromaticity);
    OSSafeReleaseNULL(white);
    OSSafeReleaseNULL(transport);
    OSSafeReleaseNULL(source);
    OSSafeReleaseNULL(scaling);
    OSSafeReleaseNULL(colors);
    OSSafeReleaseNULL(timings);
    OSSafeReleaseNULL(preferred);
    OSSafeReleaseNULL(timingColors);
    OSSafeReleaseNULL(color);
    return done;
}

bool tbPanelBuildEdid(uint8_t edid[256], uint32_t width, uint32_t height)
{
    uint32_t pitch = 0U, widthMm = 0U, heightMm = 0U;
    if (getDotPitch(&pitch) == kIOReturnSuccess && pitch) {
        widthMm = (uint32_t)(width * 254ULL / pitch / 10ULL);
        heightMm = (uint32_t)(height * 254ULL / pitch / 10ULL);
    }
    uint8_t uuid[16] = {};
    containerID(uuid);
    return baldur_panel_build_edid(edid, width, height, widthMm, heightMm,
                                   uuid, tbPanelModeMask, tbPanelPreferredHz());
}

void tbPanelApplyRateGated(uint32_t hz, uint32_t timingID)
{
    if (tbExternal || !primary || hz < 30U || hz > 240U) {
        return;
    }
    if (timingID) {
        tbPanelActive = timingID;
    }
    const uint64_t ns = baldur_panel_period_ns(hz);
    vsyncHz = hz;
    nanoseconds_to_absolutetime(ns, &vsyncInterval);
    if (vsyncInterval && vsyncPllMaxSlew > vsyncInterval / 4ULL) {
        vsyncPllMaxSlew = vsyncInterval / 4ULL;
    }
    vsyncNext = mach_absolute_time() + vsyncInterval;
    vsyncPllAnchor = 0ULL;
    latchCoarseWake = false;
    periodEst.reset();
    measuredPeriod = 0ULL;
    lastConfirmedLatchAbs = 0ULL;

    if (vsyncTimer) {
        vsyncTimer->cancelTimeout();
        vsyncArmed = false;
        if (vsyncWanted()) {
            armVsync();
        }
    }
    /* Clear stale scanout waiter/counter baseline without dropping pending swaps or overlays. */
    if (tbVblTimer) {
        tbVblTimer->cancelTimeout();
    }
    native_legacy_cancel_scanout_wait();
    baldur_gop_scanout_rate_reset();

    uint32_t width = 0U, height = 0U;
    getDisplayDimensions(&width, &height);
    setProperty("DisplayWidth", width, 32);
    setProperty("DisplayHeight", height, 32);
    setProperty("DPTimingModeId", tbPanelActive, 32);
    native_legacy_set_refresh_properties(this);
    if (!transferred && pendingSwapRequest()) {
        kickSwapQueue();
    }
}

void tbPanelReconcileGated(uint32_t hz, uint32_t generation, int status)
{
    if (tbExternal || !primary) {
        return;
    }
    if (generation != 0U && generation < tbPanelGeneration) {
        return;
    }
    if (generation != 0U) {
        tbPanelGeneration = generation;
    }
    uint32_t tid = baldur_panel_mode_id(hz);
    if (!tid || !baldur_panel_mode_enabled(tbPanelModeMask, tid)) {
        tid = tbPanelActive;
    }
    tbPanelApplyRateGated(hz, tid);
    IOLog("BALDUR GopDisplay: panel rate synced %uHz tid=%u gen=%u status=%d\n",
          hz, tbPanelActive, tbPanelGeneration, status);
}

IOReturn tbPanelSelectGated(uint32_t timingID)
{
    if (!primary || tbPlaneAsleep()) {
        return kIOReturnOffline;
    }
    const uint32_t hz = baldur_panel_mode_hz(timingID);
    if (!hz || !baldur_panel_mode_enabled(tbPanelModeMask, timingID)) {
        return kIOReturnBadArgument;
    }
    if (tbPanelSwitching) {
        return kIOReturnBusy;
    }
    const bool dfpsOk = baldur_dpu_dfps_ready();
    const uint32_t curHw = baldur_dpu_live_hz();
    if (timingID == tbPanelActive && (!dfpsOk || curHw == hz)) {
        uint32_t width = 0U, height = 0U;
        getDisplayDimensions(&width, &height);
        setProperty("DisplayWidth", width, 32);
        setProperty("DisplayHeight", height, 32);
        setProperty("DPTimingModeId", timingID, 32);
        return kIOReturnSuccess;
    }
    if (!dfpsOk) {
        return (curHw == hz) ? kIOReturnSuccess : kIOReturnUnsupported;
    }

    tbPanelSwitching = true;
    const int rc = baldur_dpu_refresh_set_ex(hz, false);
    const uint32_t actualHz = baldur_dpu_live_hz();
    const uint32_t actualGen = baldur_dpu_dfps_gen();
    tbPanelSwitching = false;

    if (rc != 0 || actualHz != hz) {
        if (actualHz >= 30U && actualHz <= 240U) {
            tbPanelReconcileGated(actualHz, actualGen, rc ? rc : -1);
        }
        IOLog("BALDUR GopDisplay: panel mode %uHz tid=%u failed rc=%d live=%uHz\n",
              hz, timingID, rc, actualHz);
        return kIOReturnNotReady;
    }

    tbPanelGeneration = actualGen;
    tbPanelApplyRateGated(hz, timingID);
    uint32_t width = 0U, height = 0U;
    getDisplayDimensions(&width, &height);
    IOLog("BALDUR GopDisplay: panel mode %ux%u@%uHz tid=%u gen=%u\n",
          width, height, hz, timingID, tbPanelGeneration);
    return kIOReturnSuccess;
}

IOReturn tbPanelSelect(uint32_t colorID, uint32_t timingID)
{
    if (colorID != BALDUR_PANEL_COLOR_ID || !baldur_panel_mode_enabled(tbPanelModeMask, timingID)) {
        native_legacy_mode_observed(1, colorID, timingID, kIOReturnBadArgument);
        return kIOReturnBadArgument;
    }
    if (!primary || tbPlaneAsleep()) {
        native_legacy_mode_observed(1, colorID, timingID, kIOReturnOffline);
        return kIOReturnOffline;
    }
    IOReturn rc = kIOReturnSuccess;
    if (IOWorkLoop *wl = getWorkLoop()) {
        struct SelectArgs { uint32_t tid; } args = { timingID };
        rc = wl->runAction([](OSObject *o, void *a0, void *, void *, void *) -> IOReturn {
            return static_cast<NativeLegacyDisplay *>(o)->tbPanelSelectGated(
                static_cast<SelectArgs *>(a0)->tid);
        }, this, &args);
    } else {
        rc = tbPanelSelectGated(timingID);
    }
    native_legacy_mode_observed(1, colorID, timingID, rc);
    return rc;
}

bool tbPanelRefresh(uint64_t *words, bool fixed)
{
    if (!words || !native_legacy_parent_refresh_attributes(this, words, fixed)) {
        return false;
    }
    const uint32_t hz = tbPanelActiveHz();
    if (hz < 30U || hz > 240U) {
        return true;
    }
    const uint64_t q32 = baldur_panel_q32_interval(hz);
    const uint64_t ns = baldur_panel_period_ns(hz);
    uint64_t machTime = 0ULL;
    nanoseconds_to_absolutetime(ns, &machTime);
    words[0] = q32;
    words[1] = machTime;
    /* Keep fixed discrete rate by default (no ProMotion VRR unless explicitly
     * opted in via boot-arg baldur-promotion=1). */
    static int promoOpt = -1;
    if (promoOpt < 0) {
        unsigned v = 0U;
        PE_parse_boot_argn("baldur-promotion", &v, sizeof(v));
        promoOpt = (v == 1U) ? 1 : 0;
    }
    if (fixed || promoOpt == 0) {
        words[2] = q32;
        words[3] = machTime;
    }
    native_legacy_vsync_observed(5, hz);
    return true;
}

void tbPanelCleanup()
{
    if (!tbExternal && tbPrimaryPanelSlot() == this) {
        tbPrimaryPanelSlot(nullptr, true);
    }
}
