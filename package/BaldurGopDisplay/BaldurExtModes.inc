// SPDX-License-Identifier: BSD-2-Clause-Patent
// NativeLegacyDisplay members, macOS 26C5035r. The DP worker supplies a
// generation-consistent EDID and the ordered subset it can actually scan.
bool tbExtRelbuf = false;
unsigned tbExtEdgeMode = 0;
bool tbExtBaseline()
{
    if (tbExtBaselineReady) return true;
    primary = false;
    tbExtWidth = 1920U;
    tbExtHeight = 1080U;
    tbExtHz = 60U;
    installBootDimensions(tbExtWidth, tbExtHeight);
    // An external connector must never acquire the built-in digitizer's
    // UUID. Keep it stable across mode changes and partial extension reads.
    uint8_t u[16];
    containerID(u);
    u[0] ^= 0x80;
    char uuid[37];
    snprintf(uuid, sizeof(uuid), "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             u[0],u[1],u[2],u[3],u[4],u[5],u[6],u[7],u[8],u[9],u[10],u[11],u[12],u[13],u[14],u[15]);

    OSDictionary *limits = OSDictionary::withCapacity(1);
    tbExtBaselineReady = limits && putNumber(limits, "MaxNumLayers", 1) &&
                         setProperty("IOMFBNumLayers", limits) &&
                         setProperty("IOMFBUUID", uuid) && setProperty("external", kOSBooleanTrue);
    OSSafeReleaseNULL(limits);
    if (tbExtBaselineReady) {
        // Publish a stable capability before the first client opens. Never
        // promise a callback if the family's real release sender is absent.
        unsigned enable = 1;
        PE_parse_boot_argn("tb-rel", &enable, sizeof(enable));
        (void)PE_parse_boot_argn("tb-zc-edge", &tbExtEdgeMode, sizeof(tbExtEdgeMode));
        tbExtRelbuf = enable == 1 && legacyRelbufInfoEnabled() && baldur_gop_relbuf_available() &&
                      setProperty("SupportRelbufInfoCb", 1ULL, 32);
        native_legacy_hotplug_notify(this, 0);
    }
    return tbExtBaselineReady;
}

bool tbExtPublish(const BaldurDpTiming *modes, unsigned count, unsigned selected,
                  const uint8_t *edid, unsigned bytes)
{
    IOService *provider = getProvider();
    if (!provider || !modes || selected >= count || count > baldurVideo::DesktopCount ||
        !edid || bytes < 128U || bytes > 512U || (bytes & 127U)) return false;
    // Keep the worker's compact indices. QHD and UHD can share timings
    // with diagnostic modes, but only the desktop list has full BGRA slots.
    // Physical transport feasibility was checked by the DP worker. Never
    // impose a second list of model-specific resolutions on that snapshot.
    // A scaler may accept UHD on a QHD or ultrawide panel. Use the
    // base preferred DTD for geometry, even when the exact blanking was
    // deduplicated. If the link cannot carry it, keep the active geometry.
    const uint8_t *dtd = edid + 54;
    const unsigned w = dtd[2] | ((dtd[4] & 0xf0U) << 4);
    const unsigned h = dtd[5] | ((dtd[7] & 0xf0U) << 4);
    const unsigned clock = (dtd[0] | (unsigned(dtd[1]) << 8)) * 10U;
    // Some 1.3 displays omit the preferred flag. The first DTD is
    // still a geometry hint, but its rate has no special priority.
    const bool preferredDTD = edid[19] >= 4U || (edid[24] & 2U);
    const bool detailed = clock && (dtd[17] & 0xf8U) == 0x18U && !dtd[15] && !dtd[16];
    unsigned best = selected, rank = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto &m = modes[i];
        if (!m.width || !m.height || m.width > 3840 || m.height > 2160 ||
            !m.pclk_khz || !m.refresh_hz || m.refresh_hz > 240U) return false;
        if (!detailed || m.width != w || m.height != h) continue;
        const unsigned candidate = preferredDTD && m.pclk_khz == clock ? 3U : m.refresh_hz == 60U ? 2U : 1U;
        if (candidate > rank) { best = i; rank = candidate; }
    }

    const unsigned vendor = (unsigned(edid[8]) << 8) | edid[9];
    const unsigned product = edid[10] | (unsigned(edid[11]) << 8);
    uint32_t serial;
    memcpy(&serial, edid + 12, sizeof(serial));
    char maker[4] = {};
    for (unsigned i = 0; i < 3; ++i) {
        const unsigned c = (vendor >> (10 - 5*i)) & 31U;
        maker[i] = c && c <= 26 ? char('A' + c - 1) : 'X';
    }
    char name[14] = {};
    for (unsigned off = 54; off <= 108 && !name[0]; off += 18) {
        const uint8_t *d = edid + off;
        if (d[0] || d[1] || d[2] || d[3] != 0xfc) continue;
        unsigned n = 0;
        while (n < 13 && d[5+n] >= 32 && d[5+n] < 127) {
            name[n] = char(d[5+n]);
            ++n;
        }
        while (n && name[n-1] == ' ') name[--n] = 0;
    }

    // IOAV Colorimetry 1 selects 8-bit sRGB BGRA for an external display.
    OSObject *rgb = native_legacy_ioav_color(2, 8, 0, 0, 0, 1, false, nullptr, nullptr, nullptr, nullptr);
    OSData *raw = OSData::withBytes(edid, bytes);
    OSArray *colors = OSArray::withCapacity(1), *timings = OSArray::withCapacity(count);
    OSArray *preferred = OSArray::withCapacity(1);
    OSDictionary *attrs = OSDictionary::withCapacity(12), *identity = OSDictionary::withCapacity(4);
    OSDictionary *transport = OSDictionary::withCapacity(2), *layers = OSDictionary::withCapacity(1);
    OSDictionary *source = OSDictionary::withCapacity(7), *scale = OSDictionary::withCapacity(2);
    // EDID stores eight 10-bit fractions, IOAV uses 16.16 values.
    // A missing colour block falls back to the original sRGB values.
    unsigned xy[8] = {41943, 21627, 19661, 39322, 9830, 3932, 20493, 21561};
    unsigned reported[8];
    bool valid = true;
    for (unsigned i = 0; i < 8; ++i) {
        const unsigned low = (edid[25 + i / 4] >> (6 - 2 * (i % 4))) & 3U;
        reported[i] = ((unsigned(edid[27 + i]) << 2) | low) << 6;
        if ((i & 1U) && (!reported[i] || reported[i] + reported[i-1] > 65536U)) valid = false;
    }
    if (valid) memcpy(xy, reported, sizeof(xy));
    const unsigned gamma = edid[23] == 255 ? 144179U : ((100U + edid[23]) * 65536U + 50U) / 100U;
    OSDictionary *primaries = OSDictionary::withCapacity(3), *white = point(xy[6], xy[7]);
    const auto &active = modes[selected];
    const auto &native = modes[best];
    auto identify = [](OSObject *obj, uint64_t id, uint32_t score) {
        uint8_t *base = reinterpret_cast<uint8_t *>(obj);
        memcpy(base + kIOAVElementID, &id, sizeof(id));
        memcpy(base + kIOAVElementScore, &score, sizeof(score));
    };
    bool ok = false;
    do {
        if (!rgb || !raw || !colors || !timings || !preferred || !attrs || !identity ||
            !transport || !layers || !source || !scale || !primaries || !white) break;
        identify(rgb, 200, 200);
        if (!colors->setObject(rgb)) break;
        for (unsigned i = 0; i < count; ++i) {
            const auto &m = modes[i];
            // IOAVVideoTimingElement::initWithData uses 80 bytes, Q16 Hz
            // and a full pixel clock in Hz, including both blanking periods.
            uint32_t td[20] = {};
            td[1] = m.width + m.h_sync_width + m.h_back_porch + m.h_front_porch;
            td[2] = m.width;
            td[3] = m.h_sync_width;
            td[4] = m.h_back_porch;
            td[5] = m.h_front_porch;
            td[7] = m.hsync_pos;
            td[9] = m.height + m.v_sync_width + m.v_back_porch + m.v_front_porch;
            td[10] = m.height;
            td[11] = m.v_sync_width;
            td[12] = m.v_back_porch;
            td[13] = m.v_front_porch;
            td[14] = m.refresh_hz << 16;
            td[17] = m.pclk_khz * 1000U;
            OSObject *te = native_legacy_ioav_timing(td, 2, 4);
            if (!te) break;
            identify(te, 2000U + i, i == best ? 200000U : 100000U + (m.width == native.width && m.height == native.height ? 10000U : 0U) + (m.refresh_hz == 60U));
            native_legacy_ioav_timing_colors(te, colors);
            const bool added = timings->setObject(te) && (i != best || preferred->setObject(te));
            te->release();
            if (!added) break;
        }
        if (timings->getCount() != count || !preferred->getCount()) break;
        if (!putString(identity, "ManufacturerID", maker) || !putNumber(identity, "ProductID", product) ||
            !putNumber(identity, "SerialNumber", serial) ||
            !putString(identity, "ProductName", name[0] ? name : "DisplayPort") ||
            !attrs->setObject("ProductAttributes", identity)) break;
        if (!putPoint(primaries, "Red", xy[0], xy[1]) || !putPoint(primaries, "Green", xy[2], xy[3]) ||
            !putPoint(primaries, "Blue", xy[4], xy[5]) || !putNumber(white, "Gamma", gamma) ||
            !attrs->setObject("Chromaticity", primaries) || !attrs->setObject("DefaultWhitePoint", white) ||
            !attrs->setObject("DefaultColorSpaceIsSRGB", (!valid || (edid[24] & 4U)) ? kOSBooleanTrue : kOSBooleanFalse) ||
            !attrs->setObject("SupportsPQEOTF", kOSBooleanFalse)) break;
        if (!putNumber(attrs, "ContinuousFrequencySupport", 3) ||
            !putNumber(attrs, "NativeFormatHorizontalPixels", native.width) ||
            !putNumber(attrs, "NativeFormatVerticalPixels", native.height) ||
            !putNumber(attrs, "PreciseAspectRatio", (uint64_t(native.width) << 16) / native.height)) break;
        if (edid[21] && edid[22] && (!putNumber(attrs, "MaxHorizontalImageSize", edid[21]) ||
                                     !putNumber(attrs, "MaxVerticalImageSize", edid[22]))) break;
        const unsigned ratio = baldur_dp_external_scale ? 8U : 1U;
        if (!putString(transport, "Upstream", "DisplayPort") || !putString(transport, "Downstream", "DisplayPort") ||
            !putNumber(layers, "MaxNumLayers", 1) || !putNumber(scale, "RGBLayer_MinScaleFraction", ratio) ||
            !putNumber(scale, "RGBLayer_MaxScale", ratio) || !putNumber(source, "MaxSrcBufferWidth", 16384) ||
            !putNumber(source, "MaxSrcBufferHeight", 16384) || !putNumber(source, "MaxSrcRectWidth", 8192) ||
            !putNumber(source, "MaxSrcRectTotal", 0) || !putNumber(source, "IOMFBMaxCompressedSizeInBytes", 0) ||
            !putNumber(source, "IOMFBCompressionSupport", 0) || !putNumber(source, "IOMFBAsyncRGBCompressionSupport", 0)) break;
        ok = provider->setProperty("external", kOSBooleanTrue) && setProperty("external", kOSBooleanTrue) &&
             setProperty("NativeDisplayEDID", raw) &&
             setProperty("IODisplayEDID", raw) && setProperty("DisplayVendorID", vendor, 32) &&
             setProperty("DisplayProductID", product, 32) && setProperty("DisplayAttributes", attrs) &&
             setProperty("Transport", transport) && setProperty("IOMFBNumLayers", layers) &&
             setProperty("IOMFBMaxSrcPixels", source) && setProperty("IOMFBScalingLimits", scale) &&
             setProperty("ColorElements", colors) && setProperty("TimingElements", timings) &&
             setProperty("PreferredTimingElements", preferred) && setProperty("DisplayWidth", active.width, 32) &&
             setProperty("DisplayHeight", active.height, 32) && setProperty("DPTimingModeId", 2000U + selected, 32);
    } while (false);
    OSSafeReleaseNULL(white);
    OSSafeReleaseNULL(primaries);
    OSSafeReleaseNULL(scale);
    OSSafeReleaseNULL(source);
    OSSafeReleaseNULL(layers);
    OSSafeReleaseNULL(transport);
    OSSafeReleaseNULL(identity);
    OSSafeReleaseNULL(attrs);
    OSSafeReleaseNULL(preferred);
    OSSafeReleaseNULL(timings);
    OSSafeReleaseNULL(colors);
    OSSafeReleaseNULL(raw);
    OSSafeReleaseNULL(rgb);
    return ok;
}
