/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * RXCHK MAC lookup table (MLT).
 *
 * RXCHK emits the IPv4 5-tuple key (RSB tuple type 1) only for frames whose
 * destination MAC is a host MAC in the MLT. Frames to any other address get
 * an L2 key (EtherType and the CRC-32 of both MAC addresses), which is the
 * same for all traffic between two hosts. The table is enabled by
 * RXCHK_MLT_EN but starts empty.
 *
 * Command encoding:
 *   MLT_DATA0    = MAC bytes 2..5, big-endian
 *   MLT_CMDDATA1 = START_BUSY | cmd << 24 | MAC bytes 0..1; a write
 *                  (cmd 0, hash table) also carries the host flags 0x18 << 16,
 *                  search (3) and clear (4) carry only the MAC bits
 *   result bit 21 = match, bit 11 of a write result = success
 */
#ifndef SPE_MLT_H
#define SPE_MLT_H

#define RXCHK_MLT_CMDDATA1	0x0358
#define RXCHK_MLT_DATA0		0x035c
#define  MLT_START_BUSY		BIT(28)
#define  MLT_CMD_WR		0
#define  MLT_CMD_SEARCH		3
#define  MLT_CMD_CLR		4
#define  MLT_MATCH		BIT(21)
#define  MLT_HOST_FLAGS		(0x18 << 16)
#define  MLT_RESULT_OK		BIT(11)

/* Returns the raw result word (>= 0) or -ETIMEDOUT. Caller serialises. */
static int sysport_mlt_cmd(struct bcmbca_sysport *priv, const u8 *mac, u32 cmd)
{
	u32 val;
	int ret;

	sysport_writel(priv, get_unaligned_be32(mac + 2), RXCHK_MLT_DATA0);
	sysport_writel(priv, MLT_START_BUSY | cmd << 24 |
			     (cmd == MLT_CMD_WR ? MLT_HOST_FLAGS : 0) |
			     get_unaligned_be16(mac), RXCHK_MLT_CMDDATA1);
	ret = readl_poll_timeout_atomic(priv->base + RXCHK_MLT_CMDDATA1, val,
					!(val & MLT_START_BUSY), 2, 1000);
	return ret ? ret : (int)(val & 0x7fffffff);
}

/* Clear an entry and check with a search that it is gone. */
static int sysport_mlt_clear(struct bcmbca_sysport *priv, const u8 *mac)
{
	int ret = sysport_mlt_cmd(priv, mac, MLT_CMD_CLR);

	if (ret < 0)
		return ret;
	ret = sysport_mlt_cmd(priv, mac, MLT_CMD_SEARCH);
	if (ret < 0)
		return ret;
	return (ret & MLT_MATCH) ? -EEXIST : 0;
}

#endif
