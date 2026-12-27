/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Pure helpers for the SYSTEMPORT flowtable offload: classifier key, bucket
 * hash, SPE command list encoder and mangle folding. They use no driver
 * state.
 */
#ifndef SPE_FT_ENC_H
#define SPE_FT_ENC_H

#define SPE_FT_BUCKETS		4096
#define SPE_FT_L2_MAX		16	/* 12 MAC bytes + 4-byte brcm tag */
#define SPE_FT_MAX_WORDS	17

struct spe_ft_rule {
	u8 da[ETH_ALEN], sa[ETH_ALEN];
	__be32 saddr, daddr, new_saddr, new_daddr;
	__be16 sport, dport, new_sport, new_dport;
	u8 proto, in_port, out_port;
	u16 mtu;
};

static inline u32 spe_ft_fold(u32 sum)
{
	sum = (sum & 0xffff) + (sum >> 16);
	return (sum & 0xffff) + (sum >> 16);
}

static inline u32 spe_ft_csum32(__be32 old, __be32 new)
{
	u32 o = be32_to_cpu(old), n = ~be32_to_cpu(new);

	return (o >> 16) + (o & 0xffff) + (n >> 16) + (n & 0xffff);
}

/* Classifier key: bytes 16..31 of the receive status block (RSB). */
static void spe_ft_key(const struct spe_ft_rule *r, u32 key[4], u32 mask[4])
{
	u8 k[16] = {};

	k[2] = r->proto;
	k[3] = 0x80 | 1 << 5 | (r->in_port & 7);	/* valid, UCAST_L3, phy 0 */
	put_unaligned_le32(be32_to_cpu(r->daddr), k + 4);
	put_unaligned_le32(be32_to_cpu(r->saddr), k + 8);
	put_unaligned_le16(be16_to_cpu(r->dport), k + 12);
	put_unaligned_le16(be16_to_cpu(r->sport), k + 14);
	for (int i = 0; i < 4; i++)
		key[i] = get_unaligned_le32(k + 4 * i);
	/* TOS is not in the flowtable tuple; byte 1 and the phy field are not modelled. */
	mask[0] = 0xe7ff0000;	/* tos, byte 1 (unknown), ingress phy */
	mask[1] = ~0U;
	mask[2] = ~0U;
	mask[3] = ~0U;
	key[0] &= mask[0];
}

static inline u32 spe_ft_hash(u32 w0, u32 w1, u32 w2, u32 w3)
{
	u32 h = w1 ^ w2 ^ w3 ^ ((w0 >> 16) & 0xff);	/* addresses, ports, proto */

	h ^= h >> 16;
	return (h ^ h >> 8) & (SPE_FT_BUCKETS - 1);
}

#define SPE_W_REPLACE(byte, v)	(0x43800000 | ((byte) / 2) << 16 | (v))

/*
 * L2 header of a flow on the way out, up to the EtherType: the MAC addresses,
 * and the Broadcom tag if the frame goes to a port of a switch. Returns its
 * length.
 */
static unsigned int spe_ft_l2(const struct spe_ft_rule *r, bool tag, u8 *l2)
{
	memcpy(l2, r->da, ETH_ALEN);
	memcpy(l2 + ETH_ALEN, r->sa, ETH_ALEN);
	if (!tag)
		return 2 * ETH_ALEN;
	put_unaligned_be16(0x2000, l2 + 12);	/* brcm egress tag, opcode 1 */
	put_unaligned_be16(BIT(r->out_port), l2 + 14);
	return 2 * ETH_ALEN + 4;
}

/*
 * Build the SPE command words for a flow whose frame begins at the given offset
 * and has an L2 header of l2_len bytes in front of the EtherType. Returns the
 * word count.
 */
static int spe_ft_encode(const struct spe_ft_rule *r, const u8 *l2,
			 unsigned int l2_len, unsigned int start, __be32 *out)
{
	u32 w[SPE_FT_MAX_WORDS], ip = 0, l4 = 0;
	unsigned int ip_off = start + l2_len + 2;
	unsigned int n = 0, i, l4csum;
	bool nat = false;

	for (i = 0; i < l2_len; i += 2)
		w[n++] = SPE_W_REPLACE(start + i, l2[i] << 8 | l2[i + 1]);
	if (r->saddr != r->new_saddr || r->sport != r->new_sport) {
		u32 a = be32_to_cpu(r->new_saddr);

		w[n++] = SPE_W_REPLACE(ip_off + 12, a >> 16);
		w[n++] = SPE_W_REPLACE(ip_off + 14, a & 0xffff);
		w[n++] = SPE_W_REPLACE(ip_off + 20, be16_to_cpu(r->new_sport));
		ip += spe_ft_csum32(r->saddr, r->new_saddr);
		l4 += be16_to_cpu(r->sport) + (be16_to_cpu(r->new_sport) ^ 0xffff);
		nat = true;
	}
	if (r->daddr != r->new_daddr || r->dport != r->new_dport) {
		u32 a = be32_to_cpu(r->new_daddr);

		w[n++] = SPE_W_REPLACE(ip_off + 16, a >> 16);
		w[n++] = SPE_W_REPLACE(ip_off + 18, a & 0xffff);
		w[n++] = SPE_W_REPLACE(ip_off + 22, be16_to_cpu(r->new_dport));
		ip += spe_ft_csum32(r->daddr, r->new_daddr);
		l4 += be16_to_cpu(r->dport) + (be16_to_cpu(r->new_dport) ^ 0xffff);
		nat = true;
	}
	ip = spe_ft_fold(ip);
	/* TTL is the high byte of word 4 of the IPv4 header */
	w[n++] = 0x4a8080ff | ((ip_off + 8) / 2) << 16 | ((ip_off + 8) / 2) << 8;
	w[n++] = 0x50800000 | ((ip_off + 10) / 2) << 16 | spe_ft_fold(ip + 0x100);
	if (nat) {
		l4csum = ip_off + (r->proto == IPPROTO_UDP ? 26 : 36);
		w[n++] = (r->proto == IPPROTO_UDP ? 0x51800000 : 0x50800000) |
			 (l4csum / 2) << 16 | spe_ft_fold(ip + l4);
	}
	w[n - 1] |= 0x80000000;				/* END */
	for (i = 0; i < n; i++)
		out[i] = cpu_to_be32(w[i]);
	return n;
}

/*
 * Apply one FLOW_ACTION_MANGLE (memory-order mask/val, mask bits kept) to a
 * byte image. Only whole-byte replacement is accepted.
 */
static int spe_ft_mangle(u8 *img, u8 *set, unsigned int size, unsigned int off,
			 u32 mask, u32 val)
{
	const u8 *m = (const u8 *)&mask, *v = (const u8 *)&val;

	if (off + 4 > size)
		return -EOPNOTSUPP;
	for (int i = 0; i < 4; i++) {
		if (m[i] == 0xff)
			continue;
		if (m[i])
			return -EOPNOTSUPP;
		img[off + i] = v[i];
		set[off + i] = 1;
	}
	return 0;
}

#endif
