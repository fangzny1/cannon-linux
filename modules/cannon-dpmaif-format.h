/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CANNON_DPMAIF_FORMAT_H
#define CANNON_DPMAIF_FORMAT_H

#include <linux/bits.h>
#include <linux/errno.h>
#include <linux/types.h>

/*
 * MT6853 / MT6297 DPMAIF descriptor sizes and ring dimensions.
 * Matches pecm30-dpmaif-hw.h register setup:
 *   DPMAIF_AO_DL_PKTINFO_CON1 = 3080
 *   DPMAIF_AO_DL_PKTINFO_CON2 = (124 << 24) | (13 << 8)  -> 13 * 128 = 1664
 *   DPMAIF_PD_DL_PIT_INIT_CON3 = (1024 << 16) | BIT(0)   -> md_dummy = 1024
 */
#define CANNON_DPMAIF_TX_QUEUES		4U
#define CANNON_DPMAIF_BAT_ENTRIES	1024U
#define CANNON_DPMAIF_PIT_ENTRIES	2048U
#define CANNON_DPMAIF_DRB_ENTRIES	1024U
#define CANNON_DPMAIF_PACKET_BUF_SIZE	3080U
#define CANNON_DPMAIF_FRAG_BUF_SIZE	1664U

/* Compatibility aliases for dpmaif-hw.h */
#define PECM30_DPMAIF_TX_QUEUES		CANNON_DPMAIF_TX_QUEUES
#define PECM30_DPMAIF_BAT_ENTRIES	CANNON_DPMAIF_BAT_ENTRIES
#define PECM30_DPMAIF_PIT_ENTRIES	CANNON_DPMAIF_PIT_ENTRIES
#define PECM30_DPMAIF_DRB_ENTRIES	CANNON_DPMAIF_DRB_ENTRIES

struct cannon_dpmaif_bat {
	__le32 addr_l;
	__le32 addr_h;
};

struct cannon_dpmaif_pit {
	__le32 word[4];
};

struct cannon_dpmaif_drb {
	__le32 word[2]; /* MT6853 / MT6297 DPMAIF DRB is 8 bytes (2 x u32) */
};

struct cannon_dpmaif_rx_info {
	bool message;
	bool ignore;
	bool continued;
	bool fragment;
	bool drop;
	bool error;
	u8 channel;
	u16 length;
	u16 buffer_id;
	u16 sequence;
	dma_addr_t data_addr;
};

static inline int cannon_dpmaif_encode_bat(struct cannon_dpmaif_bat *bat,
					   dma_addr_t addr, u32 size)
{
	if (!bat || !size || upper_32_bits(addr) > 0xff)
		return -ERANGE;
	bat->addr_l = cpu_to_le32(lower_32_bits(addr));
	bat->addr_h = cpu_to_le32(upper_32_bits(addr));
	return 0;
}

/*
 * PIT layout (MT6297 / t7xx):
 *   word[0]: [31:16] data_len, [15:3] bid_lo, [2] buf_type(frag), [1] cont, [0] pkt_type(1=MSG,0=PD)
 *   MSG word[0]: bit 31 drop, [23:16] channel_id, bit 4 err
 *   PD  word[1]: data_addr_l
 *   PD  word[2]: data_addr_h
 *   PD  word[3]: bit 16 ignore/dummy, [15:0] pit_seq
 *   (MT6297 uses 16-bit seq in word[3][15:0]; bit 23 requests dummy reload)
 */
static inline void cannon_dpmaif_decode_pit(const struct cannon_dpmaif_pit *pit,
					    struct cannon_dpmaif_rx_info *info)
{
	u32 w0 = le32_to_cpu(pit->word[0]);
	u32 w1 = le32_to_cpu(pit->word[1]);
	u32 w2 = le32_to_cpu(pit->word[2]);
	u32 w3 = le32_to_cpu(pit->word[3]);

	info->ignore = !!(w3 & BIT(16));
	info->message = !!(w0 & BIT(0));
	info->continued = !!(w0 & BIT(1));
	info->fragment = !!(w0 & BIT(2));
	info->sequence = w3 & 0xffff;

	if (info->message) {
		info->drop = !!(w0 & BIT(31));
		info->error = !!(w0 & BIT(4));
		info->channel = (w0 >> 16) & 0xff;
		info->length = 0;
		info->buffer_id = 0;
		info->data_addr = 0;
	} else {
		info->drop = false;
		info->error = false;
		info->channel = 0;
		info->length = (w0 >> 16) & 0xffff;
		info->buffer_id = (w0 >> 3) & 0x1fff;
		info->data_addr = ((dma_addr_t)(w2 & 0xff) << 32) | w1;
	}
}

static inline int cannon_dpmaif_rx_bounds(const struct cannon_dpmaif_rx_info *info,
					  dma_addr_t buf_base, u32 buf_size,
					  u32 *offset_out)
{
	u64 off;

	if (info->data_addr < buf_base)
		return -ERANGE;
	off = info->data_addr - buf_base;
	if (off >= buf_size || info->length > buf_size - off)
		return -ERANGE;
	*offset_out = (u32)off;
	return 0;
}

/*
 * ULQ_STA0 >> 16 reports 4-byte word units; each DRB is 8 bytes (2 units).
 * Matches stock dpmaif_drv_v3: DRBSIZE_ADDRH = (entries * 8) / 4 = entries * 2,
 * and ULQ_ADD_DESC_CH = BIT(31) | 4 for a 2-DRB (MSG + PD) packet.
 */
static inline int cannon_dpmaif_drb_index(u32 hw_units, u32 *drb_idx)
{
	if (hw_units & 1U)
		return -EUCLEAN;
	*drb_idx = (hw_units >> 1) % CANNON_DPMAIF_DRB_ENTRIES;
	return 0;
}

static inline int cannon_dpmaif_encode_tx(struct cannon_dpmaif_drb entries[2],
					  dma_addr_t addr, u32 len, u8 channel)
{
	if (!len || len > 0xffff || upper_32_bits(addr) > 0xff)
		return -EINVAL;

	/*
	 * MT6853 / MT6297 8-byte dpmaif_drb_msg:
	 *   word[0]: dtyp[1:0]=1, c_bit[2]=1, rsv[15:3]=0, packet_len[31:16]=len
	 *   word[1]: count_l[15:0]=len, channel_id[23:16]=channel, network_type[26:24]=0
	 */
	entries[0].word[0] = cpu_to_le32((len << 16) | BIT(2) | 1U);
	entries[0].word[1] = cpu_to_le32(((u32)channel << 16) | (len & 0xffff));

	/*
	 * MT6853 / MT6297 8-byte dpmaif_drb_pd:
	 *   word[0]: dtyp[1:0]=0, c_bit[2]=0, rsv[7:3]=0, data_addr_ext[15:8], data_len[31:16]=len
	 *   word[1]: p_data_addr (low 32 bits)
	 */
	entries[1].word[0] = cpu_to_le32((len << 16) | ((upper_32_bits(addr) & 0xff) << 8));
	entries[1].word[1] = cpu_to_le32(lower_32_bits(addr));

	return 0;
}

#endif /* CANNON_DPMAIF_FORMAT_H */
