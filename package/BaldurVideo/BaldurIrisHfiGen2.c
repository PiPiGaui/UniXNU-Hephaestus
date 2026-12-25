/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Mainline-aligned HFI Gen2 Phase-0 Queue & Packet Codec (SYS_INIT + IMAGE_VERSION).
 */
#include "BaldurIrisHfiGen2.h"
#include "BaldurHardware.h"

#include <string.h>

struct hfi_qhdr {
	uint32_t status;
	uint32_t start_addr;
	uint16_t queue_type;
	uint16_t header_type;
	uint32_t q_size;
	uint32_t pkt_size;
	uint32_t pkt_drop_cnt;
	uint32_t rx_wm;
	uint32_t tx_wm;
	uint32_t rx_req;
	uint32_t tx_req;
	uint32_t rx_irq_status;
	uint32_t tx_irq_status;
	uint32_t read_idx;
	uint32_t write_idx;
};

struct hfi_qtbl {
	uint32_t        version;
	uint32_t        size;
	uint32_t        qhdr0_offset;
	uint32_t        qhdr_size;
	uint32_t        num_q;
	uint32_t        num_active_q;
	uint64_t        device_addr;
	char            name[256];
	struct hfi_qhdr q_hdr[3];
};

struct hfi_hdr {
	uint32_t size;
	uint32_t session_id;
	uint32_t header_id;
	uint32_t reserved[4];
	uint32_t num_packets;
};

struct hfi_pkt {
	uint32_t size;
	uint32_t type;
	uint32_t flags;
	uint32_t payload_info;
	uint32_t port;
	uint32_t packet_id;
	uint32_t reserved[2];
};

_Static_assert(sizeof(struct hfi_qhdr) == 56U, "iris_hfi_queue_header");
_Static_assert(sizeof(struct hfi_qtbl) == BALDUR_IRIS_QTBL_BYTES, "iris_hfi_queue_table");
_Static_assert(sizeof(struct hfi_hdr) == 32U, "iris_hfi_header");
_Static_assert(sizeof(struct hfi_pkt) == 32U, "iris_hfi_packet");

static void hfi_barrier(void)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#if defined(__aarch64__)
	__asm__ volatile("dsb sy" ::: "memory");
#endif
}

static void vcopy_in(volatile uint8_t *dst, const uint8_t *src, uint32_t n)
{
	for (uint32_t i = 0U; i < n; ++i) dst[i] = src[i];
}

static void vcopy_out(uint8_t *dst, const volatile uint8_t *src, uint32_t n)
{
	for (uint32_t i = 0U; i < n; ++i) dst[i] = src[i];
}

static uint32_t queue_off(uint32_t id)
{
	return (uint32_t)sizeof(struct hfi_qtbl) + id * BALDUR_IRIS_IFACEQ_QUEUE_SIZE;
}

bool baldur_iris_hfi_init_region(struct baldur_iris_hfi_state *st,
                                 volatile uint8_t *uc_va, uint32_t uc_size,
                                 uint32_t uc_iova)
{
	if (!st || !uc_va || uc_size < BALDUR_IRIS_UC_MAP_BYTES) return false;
	if (uc_iova < BALDUR_IRIS_IOVA_START ||
	    uc_iova > BALDUR_IRIS_IOVA_END - BALDUR_IRIS_UC_REGION_SIZE ||
	    (uc_iova & 0xFFFFFU) != 0U) {
		return false;
	}
	memset(st, 0, sizeof(*st));
	for (uint32_t i = 0U; i < BALDUR_IRIS_QTBL_BYTES; ++i) uc_va[i] = 0U;
	for (uint32_t i = 0U; i < BALDUR_IRIS_SFR_BYTES; ++i) uc_va[BALDUR_IRIS_SFR_OFF + i] = 0U;
	st->uc_va = uc_va;
	st->uc_iova = uc_iova;

	volatile struct hfi_qtbl *t = (volatile struct hfi_qtbl *)uc_va;
	for (uint32_t id = 0U; id < 3U; ++id) {
		volatile struct hfi_qhdr *q = &t->q_hdr[id];
		q->status        = 1U;
		q->start_addr    = uc_iova + queue_off(id);
		q->queue_type    = (uint16_t)id;
		q->header_type   = 0x0101U; /* IFACEQ_DFLT_QHDR */
		q->q_size        = BALDUR_IRIS_IFACEQ_QUEUE_SIZE / 4U; /* in 32-bit words */
		q->pkt_size      = 0U;
		q->pkt_drop_cnt  = 0U;
		q->rx_wm         = 1U;
		q->tx_wm         = 1U;
		q->rx_req        = (id == 2U) ? 0U : 1U;
		q->tx_req        = 0U;
		q->rx_irq_status = 0U;
		q->tx_irq_status = 0U;
		q->read_idx      = 0U;
		q->write_idx     = 0U;
	}
	t->version      = 0U;
	t->size         = (uint32_t)sizeof(struct hfi_qtbl);
	t->qhdr0_offset = (uint32_t)(sizeof(struct hfi_qtbl) - 3U * sizeof(struct hfi_qhdr));
	t->qhdr_size    = (uint32_t)sizeof(struct hfi_qhdr);
	t->num_q        = 3U;
	t->num_active_q = 3U;
	t->device_addr  = 0ULL;
	static const char kName[] = "iris-hfi-queues";
	vcopy_in((volatile uint8_t *)t->name, (const uint8_t *)kName, (uint32_t)sizeof(kName));

	volatile uint32_t *sfr = (volatile uint32_t *)(uc_va + BALDUR_IRIS_SFR_OFF);
	sfr[0] = BALDUR_IRIS_SFR_BYTES;
	hfi_barrier();
	return true;
}

static bool cmdq_write(struct baldur_iris_hfi_state *st, const void *pkt, uint32_t bytes)
{
	if (!st || !st->uc_va || !pkt || bytes == 0U || (bytes & 3U) != 0U) return false;
	volatile struct hfi_qtbl *t = (volatile struct hfi_qtbl *)st->uc_va;
	volatile struct hfi_qhdr *q = &t->q_hdr[0];
	const uint32_t q_bytes = BALDUR_IRIS_IFACEQ_QUEUE_SIZE;
	const uint32_t wr = q->write_idx * 4U;
	const uint32_t rd = q->read_idx * 4U;
	if (wr >= q_bytes || rd >= q_bytes) return false;
	const uint32_t empty = (wr < rd) ? (rd - wr) : (q_bytes - (wr - rd));
	if (empty <= bytes) return false;

	q->tx_req = 0U;
	volatile uint8_t *ring = st->uc_va + queue_off(0U);
	uint32_t new_wr = wr + bytes;
	if (new_wr < q_bytes) {
		vcopy_in(ring + wr, (const uint8_t *)pkt, bytes);
	} else {
		const uint32_t rem = new_wr - q_bytes;
		vcopy_in(ring + wr, (const uint8_t *)pkt, bytes - rem);
		vcopy_in(ring, (const uint8_t *)pkt + (bytes - rem), rem);
		new_wr = rem;
	}
	hfi_barrier();
	q->write_idx = new_wr / 4U;
	hfi_barrier();
	return true;
}

static uint32_t append_pkt(uint8_t *buf, uint32_t off, uint32_t cap,
                           uint32_t type, uint32_t flags, uint32_t payload_info,
                           uint32_t packet_id, const void *payload, uint32_t plen)
{
	const uint32_t psz = (uint32_t)sizeof(struct hfi_pkt) + plen;
	if (!off || (plen & 3U) != 0U || off + psz > cap) return 0U;
	struct hfi_pkt p;
	memset(&p, 0, sizeof(p));
	p.size         = psz;
	p.type         = type;
	p.flags        = flags;
	p.payload_info = payload_info;
	p.port         = BALDUR_HFI_PORT_NONE;
	p.packet_id    = packet_id;
	memcpy(buf + off, &p, sizeof(p));
	if (plen && payload) memcpy(buf + off + sizeof(p), payload, plen);
	return off + psz;
}

bool baldur_iris_hfi_enqueue_sys_init(struct baldur_iris_hfi_state *st, uint32_t ubwc_hbb)
{
	if (!st || !st->uc_va) return false;
	uint8_t msg[512];
	memset(msg, 0, sizeof(msg));
	uint32_t off = (uint32_t)sizeof(struct hfi_hdr);
	const uint32_t init_flags = BALDUR_HFI_HOST_FLAGS_RESP_REQ |
	                            BALDUR_HFI_HOST_FLAGS_INTR_REQ |
	                            BALDUR_HFI_HOST_FLAGS_NON_DISCARD;
	const uint32_t arch = BALDUR_HFI_VIDEO_ARCH_LX;
	const uint32_t hbb = (ubwc_hbb >= 14U && ubwc_hbb <= 17U) ? ubwc_hbb : 16U;

	off = append_pkt(msg, off, sizeof(msg), BALDUR_HFI_CMD_INIT, init_flags,
	                 BALDUR_HFI_PAYLOAD_U32, st->packet_id++, &arch, 4U);
	const struct { uint32_t id; uint32_t val; } kUbwc[7] = {
		{ BALDUR_HFI_PROP_UBWC_MAX_CH,      8U  },
		{ BALDUR_HFI_PROP_UBWC_MAL_LEN,     32U },
		{ BALDUR_HFI_PROP_UBWC_HBB,         hbb },
		{ BALDUR_HFI_PROP_UBWC_BANK_SWZL1,  0U  },
		{ BALDUR_HFI_PROP_UBWC_BANK_SWZL2,  1U  },
		{ BALDUR_HFI_PROP_UBWC_BANK_SWZL3,  1U  },
		{ BALDUR_HFI_PROP_UBWC_BANK_SPREAD, 1U  },
	};
	for (uint32_t i = 0U; i < 7U; ++i) {
		uint32_t v = kUbwc[i].val;
		off = append_pkt(msg, off, sizeof(msg), kUbwc[i].id, BALDUR_HFI_HOST_FLAGS_NONE,
		                 BALDUR_HFI_PAYLOAD_U32, st->packet_id++, &v, 4U);
	}
	if (!off) return false;

	struct hfi_hdr hdr;
	memset(&hdr, 0, sizeof(hdr));
	hdr.size        = off;
	hdr.session_id  = 0U;
	hdr.header_id   = st->header_id++;
	hdr.num_packets = 8U;
	memcpy(msg, &hdr, sizeof(hdr));
	return cmdq_write(st, msg, off);
}

bool baldur_iris_hfi_enqueue_get_version(struct baldur_iris_hfi_state *st)
{
	if (!st || !st->uc_va) return false;
	uint8_t msg[128];
	memset(msg, 0, sizeof(msg));
	uint32_t off = (uint32_t)sizeof(struct hfi_hdr);
	const uint32_t flags = BALDUR_HFI_HOST_FLAGS_RESP_REQ |
	                       BALDUR_HFI_HOST_FLAGS_INTR_REQ |
	                       BALDUR_HFI_HOST_FLAGS_GET_PROP;
	off = append_pkt(msg, off, sizeof(msg), BALDUR_HFI_PROP_IMAGE_VERSION, flags,
	                 BALDUR_HFI_PAYLOAD_NONE, st->packet_id++, NULL, 0U);
	if (!off) return false;

	struct hfi_hdr hdr;
	memset(&hdr, 0, sizeof(hdr));
	hdr.size        = off;
	hdr.session_id  = 0U;
	hdr.header_id   = st->header_id++;
	hdr.num_packets = 1U;
	memcpy(msg, &hdr, sizeof(hdr));
	return cmdq_write(st, msg, off);
}

static int queue_read_one(struct baldur_iris_hfi_state *st, uint32_t id,
                          uint8_t *out, uint32_t cap)
{
	if (!st || !st->uc_va || (id != 1U && id != 2U)) return -1;
	volatile struct hfi_qtbl *t = (volatile struct hfi_qtbl *)st->uc_va;
	volatile struct hfi_qhdr *q = &t->q_hdr[id];
	const uint32_t q_bytes = BALDUR_IRIS_IFACEQ_QUEUE_SIZE;
	const uint32_t rx_req = (id == 1U) ? 1U : 0U;
	const uint32_t wr = q->write_idx * 4U;
	const uint32_t rd = q->read_idx * 4U;
	if (rd == wr) {
		q->rx_req = rx_req;
		hfi_barrier();
		return 0;
	}
	if (rd > q_bytes - 4U || wr >= q_bytes) return -1;
	hfi_barrier();
	volatile uint8_t *ring = st->uc_va + queue_off(id);
	uint32_t size = 0U;
	vcopy_out((uint8_t *)&size, ring + rd, 4U);
	if (size == 0U || (size & 3U) != 0U) {
		q->read_idx = wr / 4U;
		q->rx_req = rx_req;
		hfi_barrier();
		return -1;
	}
	uint32_t new_rd = rd + size;
	int ret = (int)size;
	if (size <= BALDUR_IRIS_CORE_PKT_SIZE && size <= cap) {
		if (new_rd < q_bytes) {
			vcopy_out(out, ring + rd, size);
		} else {
			const uint32_t rem = new_rd - q_bytes;
			vcopy_out(out, ring + rd, size - rem);
			vcopy_out(out + (size - rem), ring, rem);
			new_rd = rem;
		}
	} else {
		new_rd = wr;
		ret = -1;
	}
	q->rx_req = rx_req;
	q->read_idx = new_rd / 4U;
	hfi_barrier();
	return ret;
}

uint32_t baldur_iris_hfi_drain_msgq(struct baldur_iris_hfi_state *st)
{
	if (!st || !st->uc_va) return 0U;
	uint8_t msg[BALDUR_IRIS_CORE_PKT_SIZE];
	uint32_t count = 0U;
	while (count < 64U) {
		int n = queue_read_one(st, 1U, msg, sizeof(msg));
		if (n == 0) break;
		if (n < (int)(sizeof(struct hfi_hdr) + sizeof(struct hfi_pkt))) {
			st->sys_error = true;
			break;
		}
		++count;
		++st->msg_packets;
		struct hfi_hdr hdr;
		memcpy(&hdr, msg, sizeof(hdr));
		if (hdr.size > (uint32_t)n || hdr.size < sizeof(hdr) + sizeof(struct hfi_pkt)) {
			st->sys_error = true;
			break;
		}
		uint32_t off = (uint32_t)sizeof(hdr);
		for (uint32_t i = 0U; i < hdr.num_packets && off + sizeof(struct hfi_pkt) <= hdr.size; ++i) {
			struct hfi_pkt p;
			memcpy(&p, msg + off, sizeof(p));
			if (p.size < sizeof(p) || (p.size & 3U) != 0U || off + p.size > hdr.size) break;
			if ((p.flags & BALDUR_HFI_FW_FLAGS_SYSTEM_ERR) != 0U ||
			    (p.type > BALDUR_HFI_SYS_ERR_BEGIN && p.type < BALDUR_HFI_SYS_ERR_END)) {
				st->sys_error = true;
				st->last_error = p.type;
			} else if (p.type == BALDUR_HFI_PROP_IMAGE_VERSION && p.size > sizeof(p)) {
				const uint32_t plen = p.size - (uint32_t)sizeof(p);
				const uint32_t cap = (uint32_t)sizeof(st->fw_version) - 1U;
				const uint32_t copy = plen < cap ? plen : cap;
				const uint8_t *src = msg + off + sizeof(p);
				/* Firmware packs NUL-separated version segments; convert NULs to spaces. */
				for (uint32_t k = 0U; k < copy; ++k) {
					uint8_t c = src[k];
					st->fw_version[k] = (c >= 0x20U && c <= 0x7EU) ? (char)c : ' ';
				}
				/* Trim trailing spaces. */
				uint32_t end = copy;
				while (end > 0U && st->fw_version[end - 1U] == ' ') --end;
				st->fw_version[end] = '\0';
			} else if (p.type == BALDUR_HFI_CMD_INIT) {
				if ((p.flags & BALDUR_HFI_FW_FLAGS_SUCCESS) != 0U) st->init_done = true;
				else st->init_failed = true;
			}
			off += p.size;
		}
	}
	return count;
}

uint32_t baldur_iris_hfi_drain_dbgq(struct baldur_iris_hfi_state *st)
{
	if (!st || !st->uc_va) return 0U;
	uint8_t msg[BALDUR_IRIS_CORE_PKT_SIZE];
	uint32_t count = 0U;
	while (count < 32U) {
		int n = queue_read_one(st, 2U, msg, sizeof(msg));
		if (n <= 0) break;
		++count;
		++st->dbg_packets;
	}
	return count;
}

void baldur_iris_hfi_read_sfr(struct baldur_iris_hfi_state *st)
{
	if (!st || !st->uc_va) return;
	const volatile uint8_t *sfr = st->uc_va + BALDUR_IRIS_SFR_OFF + 4U;
	size_t n = 0U;
	while (n + 1U < sizeof(st->sfr_msg) && n < BALDUR_IRIS_SFR_BYTES - 4U) {
		uint8_t c = sfr[n];
		if (c == 0U) break;
		st->sfr_msg[n] = (c >= 0x20U && c <= 0x7EU) ? (char)c : ' ';
		++n;
	}
	st->sfr_msg[n] = '\0';
}
