// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// NativeUfs selects the source-storage path before including this file. Omit
// both the update entry and its WRITE(10) exception in unbound builds.
#if !defined(BALDUR_BOOT_GPT_BOUND) || !BALDUR_BOOT_GPT_BOUND
#undef BALDUR_BOOT_UPDATE
#else
#include "BaldurDataWindow.h"
#include "BaldurSlotAb.h"

// Fixed TB323FU development target. No request contains a LUN, LBA or SCSI CDB.
namespace baldurBoot {
constexpr uint8_t kLun = 4;
constexpr uint32_t kFirst = 489006, kBlocks = 24576, kLastLunBlock = 1048575;
constexpr uint32_t kBytes = kBlocks * 4096, kChunk = 128 * 1024;
constexpr uint32_t kSectors = kChunk / 4096, kChunks = kBytes / kChunk;
constexpr uint32_t kTableBlocks = 4, kGptBlocks = 1 + kTableBlocks;
static_assert (kChunks * kChunk == kBytes, "partial boot transfer");

enum Operation : uint32_t { Capture = 1, Read, Begin, Upload, Commit, Close };
struct Request {
  uint32_t op, offset;     // byte offset for Read / Upload
  uint64_t address;       // current task's user address, one kChunk transfer
  uint8_t oldSHA256[32], newSHA256[32];  // Begin only
};
static_assert (sizeof (Request) == 80, "BaldurBootUpdate ABI");

// Both 5-block ranges are in disk order, starting at LBA 1 and 1048571.
// Restrict the endpoint to the disk and partition GUIDs in the TB323FU dumps.
static inline bool validGpt (const uint8_t *primary, const uint8_t *backup)
{
  static const uint8_t diskGuid[16] = BALDUR_BOOT_DISK_GUID;
  static const uint8_t bootGuid[16] = BALDUR_BOOT_PARTITION_GUID;
  const auto header = [] (const uint8_t *h, uint64_t self, uint64_t other, uint64_t entries) {
    return !memcmp (h, "EFI PART", 8) && baldurLe32 (h + 8) == 0x10000 &&
        baldurLe32 (h + 12) == 92 && baldurLe32 (h + 16) == baldurCrc32 (h, 92, true) &&
        !baldurLe32 (h + 20) && baldurLe64 (h + 24) == self && baldurLe64 (h + 32) == other &&
        baldurLe64 (h + 40) == 6 && baldurLe64 (h + 48) == kLastLunBlock - kGptBlocks &&
        !memcmp (h + 56, diskGuid, 16) && baldurLe64 (h + 72) == entries &&
        baldurLe32 (h + 80) == 128 && baldurLe32 (h + 84) == 128;
  };
  constexpr size_t tableBytes = kTableBlocks * 4096;
  const uint8_t *entries = primary + 4096, *secondary = backup + tableBytes;
  if (!header (primary, 1, kLastLunBlock, 2) ||
      !header (secondary, kLastLunBlock, 1, kLastLunBlock - kTableBlocks) ||
      baldurLe32 (primary + 88) != baldurLe32 (secondary + 88) ||
      baldurCrc32 (entries, tableBytes) != baldurLe32 (primary + 88) ||
      memcmp (entries, backup, tableBytes)) return false;

  bool a = false, b = false;
  for (unsigned i = 0; i < 128; ++i) {
    const uint8_t *entry = entries + i * 128;
    if (!baldurGptEntryUsed (entry)) continue;
    const uint64_t first = baldurLe64 (entry + 32), last = baldurLe64 (entry + 40);
    if (first < 6 || last < first || last > kLastLunBlock - kGptBlocks) return false;
    const bool active = (entry[54] & kBaldurAbSlotActiveBit) != 0;
    if (baldurAbGptNameEquals (entry, "boot_b")) {
      if (b || !active || (entry[54] & 0x80) || first != kFirst || last != kFirst + kBlocks - 1 ||
          memcmp (entry + 16, bootGuid, 16)) return false;
      b = true;
    } else {
      if (first < kFirst + kBlocks && last >= kFirst) return false;
      if (baldurAbGptNameEquals (entry, "boot_a")) {
        if (a || active || first != 119078 || last != 143653) return false;
        a = true;
      }
    }
  }
  return a && b;
}

// Match scripts/pack-phase2-boot.py. The packed FAT and the signed VBMeta
// object move with compression. This checks framing, not the signing policy.
static inline bool validImage (uint8_t *const *chunks)
{
  const uint8_t *h = chunks[0], *shim = h + 4096;
  constexpr uint32_t payload = 0x301000;
  const uint32_t size = baldurLe32 (h + 8);
  if (memcmp (h, "ANDROID!", 8) || baldurLe32 (h + 12) || baldurLe32 (h + 20) != 1584 ||
      baldurLe32 (h + 40) != 4 || baldurLe32 (h + 1580) != 4096 ||
      size <= payload || size > payload + (64U << 20) || (size & 4095) ||
      memcmp (shim + 56, "ARM\x64", 4) || baldurLe64 (shim + 8) ||
      baldurLe64 (shim + 16) != size || baldurLe64 (shim + 24) != 10) return false;
  constexpr uint32_t packedAt = 4096 + payload;
  static_assert (packedAt % kChunk + 24 + 256 * 8 <= kChunk, "split payload header");
  const uint8_t *fat = chunks[packedAt / kChunk] + packedAt % kChunk;
  if (memcmp (fat, "UNXNFAT1", 8) || baldurLe64 (fat + 8) != (256U << 20) ||
      baldurLe32 (fat + 16) != (1U << 20) || baldurLe32 (fat + 20) != 256) return false;
  uint32_t end = 24 + 256 * 8;
  for (unsigned i = 0; i < 256; ++i) {
    const uint32_t at = baldurLe32 (fat + 24 + i * 8), len = baldurLe32 (fat + 28 + i * 8);
    if (at != end || !len || len > size - payload - end) return false;
    end += len;
  }
  const uint8_t *footer = chunks[kChunks - 1] + kChunk - 64;
  const auto big64 = [] (const uint8_t *p) { return __builtin_bswap64 (baldurLe64 (p)); };
  const uint32_t at = size + 8192;
  const uint64_t bytes = big64 (footer + 28);
  const uint8_t *vb = chunks[at / kChunk] + at % kChunk;
  return !memcmp (footer, "AVBf\0\0\0\1\0\0\0\0", 12) && big64 (footer + 12) == at &&
      big64 (footer + 20) == at && bytes > 256 && bytes <= kBytes - at - 64 &&
      !memcmp (vb, "AVB0", 4) && big64 (vb + 12) > 0 && big64 (vb + 12) <= bytes - 256 &&
      big64 (vb + 20) == bytes - 256 - big64 (vb + 12);
}

// Final admission at hostScsiIssue. Exactly one aligned FUA chunk is armed by
// the synchronous writer. Data, GPT, boot_a and other LUNs cannot match.
static inline bool allowed (uint32_t armed, uint8_t lun, const uint8_t *cdb, unsigned length,
                            unsigned direction, uint32_t bytes)
{
  if (lun != kLun || length != 10 || direction != 1 || bytes != kChunk ||
      armed < kFirst || armed > kFirst + kBlocks - kSectors || (armed - kFirst) % kSectors) return false;
  return cdb[0] == 0x2a && cdb[1] == 8 && __builtin_bswap32 (baldurLe32 (cdb + 2)) == armed &&
         !cdb[6] && !cdb[7] && cdb[8] == kSectors && !cdb[9];
}
} // namespace baldurBoot
#endif // BALDUR_BOOT_GPT_BOUND
