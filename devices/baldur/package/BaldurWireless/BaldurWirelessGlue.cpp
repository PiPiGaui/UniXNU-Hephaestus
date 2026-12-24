/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * BaldurWireless platform glue: bridges WCN7860 Wi-Fi 7 & Bluetooth 6.0
 * to BaldurPlatformIpc, NativeUfs LUN 4 read-only storage, and Macos27Services.
 */
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

#include <IOKit/IOLib.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"
#include "BaldurWireless.h"
#include "wuji_goodix_proto.h"
#include "wuji_bt.h"

extern "C" {
void wuji_wifi_init(void);
int  native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst)
    __attribute__((weak_import));
}

extern "C" void
wuji_boot_log(const char *fmt, ...)
{
	char buf[384];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	baldur_boot_log("%s", buf);
}

extern "C" uint32_t
wuji_tlmm_build_gpio_cfg(uint32_t old_cfg, bool output, uint32_t pull, uint32_t drv_str)
{
	uint32_t cfg = (pull & 3U) | ((drv_str & 7U) << 6) | (output ? (1U << 9) : 0U);
	if ((old_cfg & WUJI_TLMM_EGPIO_PRESENT) != 0U) {
		cfg |= WUJI_TLMM_EGPIO_ENABLE;
	}
	return cfg;
}

extern "C" uint32_t
wuji_tlmm_build_func_cfg(uint32_t old_cfg, uint32_t func, uint32_t pull, uint32_t drv_str)
{
	uint32_t cfg = (pull & 3U) | ((func & 0xFU) << 2) | ((drv_str & 7U) << 6);
	if ((old_cfg & WUJI_TLMM_EGPIO_PRESENT) != 0U) {
		cfg |= WUJI_TLMM_EGPIO_ENABLE;
	}
	return cfg;
}

extern "C" uint32_t
wuji_gcc_rcg2_dfs_calc_hz(uint32_t perf_cfg, uint32_t perf_m, uint32_t perf_n)
{
	uint32_t src_cfg = (perf_cfg >> 8) & 0x7U;
	uint64_t parent_hz = 0ULL;
	if (src_cfg == 0U) {
		parent_hz = 19200000ULL;  /* bi_tcxo */
	} else if (src_cfg == 1U) {
		parent_hz = 600000000ULL; /* gcc_gpll0 */
	} else if (src_cfg == 6U) {
		parent_hz = 300000000ULL; /* gcc_gpll0_out_even */
	} else {
		return 0U;
	}
	uint32_t hid_div = perf_cfg & 0x1FU;
	uint64_t rate = parent_hz;
	if (hid_div > 1U) {
		rate = (rate * 2ULL) / (uint64_t)(hid_div + 1U);
	}
	uint32_t mode = (perf_cfg >> 12) & 0x3U;
	if (mode != 0U) {
		uint32_t m = perf_m & 0xFFFFU;
		uint32_t not_n_minus_m = (~perf_n) & 0xFFFFU;
		uint32_t n = not_n_minus_m + m;
		if (m == 0U || n == 0U || m > n) {
			return 0U;
		}
		rate = (rate * (uint64_t)m) / (uint64_t)n;
	}
	return (rate > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (uint32_t)rate;
}

extern "C" int
wuji_ufs_lun4_read(uint64_t lba, uint32_t count, void *dst)
{
	if (!dst || count == 0U) return -EINVAL;
	if (!native_ufs_part_read) return -EAGAIN;
	/* NativeUfs::native_ufs_part_read returns 1 on success, 0 on failure */
	return native_ufs_part_read(4U, lba, count, dst) ? 0 : -EIO;
}

extern "C" int
wuji_ufs_lun4_capacity(uint64_t *blocks_out, uint32_t *block_bytes_out)
{
	if (!blocks_out || !block_bytes_out) return -EINVAL;
	*blocks_out = 0ULL;
	*block_bytes_out = 0U;
	if (!native_ufs_part_read) return -EAGAIN;

	uint8_t *hdr = static_cast<uint8_t *>(IOMallocData(4096U));
	if (!hdr) return -ENOMEM;
	int ok = native_ufs_part_read(4U, 1ULL, 1U, hdr);
	if (!ok) {
		IOFreeData(hdr, 4096U);
		return -EAGAIN;
	}
	if (memcmp(hdr, "EFI PART", 8U) != 0) {
		IOFreeData(hdr, 4096U);
		return -EINVAL;
	}
	uint64_t altLba = 0ULL;
	uint64_t lastUsable = 0ULL;
	memcpy(&altLba, hdr + 32U, sizeof(altLba));
	memcpy(&lastUsable, hdr + 48U, sizeof(lastUsable));
	IOFreeData(hdr, 4096U);

	uint64_t total = (altLba > 0ULL) ? (altLba + 1ULL) : ((lastUsable > 0ULL) ? (lastUsable + 6ULL) : 0ULL);
	if (total < 64ULL) return -EINVAL;
	*blocks_out = total;
	*block_bytes_out = 4096U;
	return 0;
}

extern "C" void
baldur_wifi_start(void)
{
	wuji_wifi_init();
}

extern "C" void
baldur_bt_start(void)
{
	wuji_bt_init();
}
