/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P)
 * Pure-kernel UVC 1.1 Bulk-IN protocol descriptors & packet helpers.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace baldur_uvc {

constexpr uint32_t kCamRear  = 0U; /* Samsung S5KJNS */
constexpr uint32_t kCamFront = 1U; /* GalaxyCore GC08A8 */
constexpr uint32_t kCamCount = 2U;

constexpr uint16_t kUsbVendorId     = 0x17EFU; /* Lenovo */
constexpr uint16_t kUsbProductFront = 0x8850U;
constexpr uint16_t kUsbProductRear  = 0x8851U;

constexpr uint32_t kFrameWidth       = 1280U;
constexpr uint32_t kFrameHeight      = 720U;
constexpr uint32_t kFrameBytes       = kFrameWidth * kFrameHeight * 2U; /* 1,843,200 B YUY2 */
constexpr uint32_t kMaxPayloadBytes  = 65536U;
constexpr uint32_t kFrameInterval100 = 333333U;   /* 30 fps in 100 ns units */
constexpr uint32_t kClockHz          = 48000000U;
constexpr uint32_t kHeaderBytes      = 12U;

struct __attribute__((packed)) UsbSetupPacket {
	uint8_t  bmRequestType;
	uint8_t  bRequest;
	uint16_t wValue;
	uint16_t wIndex;
	uint16_t wLength;
};
static_assert(sizeof(UsbSetupPacket) == 8, "USB setup packet size");

struct __attribute__((packed)) UvcProbeCommit {
	uint16_t bmHint;
	uint8_t  bFormatIndex;
	uint8_t  bFrameIndex;
	uint32_t dwFrameInterval;
	uint16_t wKeyFrameRate;
	uint16_t wPFrameRate;
	uint16_t wCompQuality;
	uint16_t wCompWindowSize;
	uint16_t wDelay;
	uint32_t dwMaxVideoFrameSize;
	uint32_t dwMaxPayloadTransferSize;
	uint32_t dwClockFrequency;
	uint8_t  bmFramingInfo;
	uint8_t  bPreferedVersion;
	uint8_t  bMinVersion;
	uint8_t  bMaxVersion;
};
static_assert(sizeof(UvcProbeCommit) == 34, "UVC 1.1 Probe/Commit struct size");

inline constexpr uint8_t kDeviceDescTemplate[18] = {
	18, 0x01, 0x00, 0x02,
	0xEF, 0x02, 0x01, 64,
	0xEF, 0x17, /* idVendor = 0x17EF (Lenovo) */
	0x51, 0x88, /* idProduct patched per camera */
	0x00, 0x01,
	1, 2, 3, 1,
};

inline constexpr uint8_t kDeviceQualDesc[10] = {
	10, 0x06, 0x00, 0x02, 0xEF, 0x02, 0x01, 64, 1, 0
};

inline constexpr uint8_t kConfigDesc[182] = {
	9, 0x02, 182, 0, 2, 1, 0, 0x80, 250,
	8, 0x0B, 0, 2, 0x0E, 0x03, 0x00, 2,
	/* VC Interface 0 */
	9, 0x04, 0, 0, 1, 0x0E, 0x01, 0x00, 2,
	13, 0x24, 0x01, 0x10, 0x01, 51, 0x00, 0x00, 0x6C, 0xDC, 0x02, 1, 1,
	18, 0x24, 0x02, 1, 0x01, 0x02, 0, 0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 3, 0x00, 0x00, 0x00,
	11, 0x24, 0x05, 2, 1, 0x00, 0x00, 2, 0x00, 0x00, 0,
	9, 0x24, 0x03, 3, 0x01, 0x01, 0, 2, 0,
	7, 0x05, 0x82, 0x03, 16, 0x00, 8,
	5, 0x25, 0x03, 16, 0x00,
	/* VS Interface 1 Bulk-IN */
	9, 0x04, 1, 0, 1, 0x0E, 0x02, 0x00, 0,
	14, 0x24, 0x01, 1, 77, 0x00, 0x81, 0x00, 3, 0x00, 0x00, 0x00, 1, 0x00,
	27, 0x24, 0x04, 1, 1,
	0x59, 0x55, 0x59, 0x32, 0x00, 0x00, 0x10, 0x00,
	0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71,
	16, 1, 16, 9, 0x00, 0x00,
	30, 0x24, 0x05, 1, 0x00, 0x00, 0x05, 0xD0, 0x02,
	0x00, 0x00, 0x5E, 0x1A, 0x00, 0x00, 0x5E, 0x1A,
	0x00, 0x20, 0x1C, 0x00, 0x15, 0x16, 0x05, 0x00,
	1, 0x15, 0x16, 0x05, 0x00,
	6, 0x24, 0x0D, 1, 1, 4,
	7, 0x05, 0x81, 0x02, 0x00, 0x02, 0x00,
};

inline uint32_t buildDeviceDesc(uint32_t camIdx, uint8_t out[18])
{
	memcpy(out, kDeviceDescTemplate, sizeof(kDeviceDescTemplate));
	uint16_t pid = (camIdx == kCamFront) ? kUsbProductFront : kUsbProductRear;
	out[10] = static_cast<uint8_t>(pid & 0xFFU);
	out[11] = static_cast<uint8_t>(pid >> 8);
	return sizeof(kDeviceDescTemplate);
}

inline uint32_t buildStringDesc(uint8_t idx, uint32_t camIdx, uint8_t *out, uint32_t cap)
{
	if (idx == 0U) {
		if (cap < 4U) return 0U;
		out[0] = 4U; out[1] = 0x03U; out[2] = 0x09U; out[3] = 0x04U;
		return 4U;
	}
	const char *s = nullptr;
	if (idx == 1U)      s = "Lenovo";
	else if (idx == 2U) s = (camIdx == kCamRear) ? "Legion Y700 Rear Camera"
	                                             : "Legion Y700 Front Camera";
	else if (idx == 3U) s = (camIdx == kCamRear) ? "BALDUR-S5KJNS-REAR"
	                                             : "BALDUR-GC08A8-FRONT";
	else return 0U;

	size_t len = strlen(s);
	uint32_t total = static_cast<uint32_t>(2U + len * 2U);
	if (total > 254U) total = 254U;
	if (total > cap) total = cap;
	if (total < 2U) return 0U;
	out[0] = static_cast<uint8_t>(2U + len * 2U);
	out[1] = 0x03U;
	for (size_t i = 0; i < len && (2U + i * 2U + 1U) < total; ++i) {
		out[2U + i * 2U]      = static_cast<uint8_t>(s[i]);
		out[2U + i * 2U + 1U] = 0U;
	}
	return total;
}

inline UvcProbeCommit defaultProbeCommit()
{
	UvcProbeCommit p{};
	p.bmHint = 1U;
	p.bFormatIndex = 1U;
	p.bFrameIndex = 1U;
	p.dwFrameInterval = kFrameInterval100;
	p.wDelay = 33U;
	p.dwMaxVideoFrameSize = kFrameBytes;
	p.dwMaxPayloadTransferSize = kMaxPayloadBytes;
	p.dwClockFrequency = kClockHz;
	p.bmFramingInfo = 0x03U;
	p.bPreferedVersion = 1U;
	p.bMinVersion = 1U;
	p.bMaxVersion = 1U;
	return p;
}

inline uint32_t computeChunkSize(uint32_t frameOff, uint32_t reqLen, bool *isEof)
{
	uint32_t maxChunk = (reqLen > kHeaderBytes) ? (reqLen - kHeaderBytes) : 0U;
	uint32_t rem = (frameOff < kFrameBytes) ? (kFrameBytes - frameOff) : 0U;
	uint32_t payload = (rem < maxChunk) ? rem : maxChunk;
	if (isEof) *isEof = (frameOff + payload >= kFrameBytes);
	return payload;
}

inline void buildPayloadHeader(uint8_t hdr[12], uint8_t fid, bool isEof, uint32_t framePts, uint16_t sof)
{
	hdr[0] = static_cast<uint8_t>(kHeaderBytes);
	hdr[1] = static_cast<uint8_t>((fid & 1U) | 0x80U | 0x04U | 0x08U | (isEof ? 0x02U : 0x00U));
	memcpy(hdr + 2, &framePts, 4);
	memcpy(hdr + 6, &framePts, 4);
	memcpy(hdr + 10, &sof, 2);
}

} /* namespace baldur_uvc */
