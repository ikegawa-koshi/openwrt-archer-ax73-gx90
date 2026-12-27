/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Netfilter flowtable hardware offload for the BCM63178 SYSTEMPORT, built
 * with CONFIG_BCMBCA_SYSPORT_FLOW_OFFLOAD and included by bcmbca_sysport.c.
 *
 * The BCM63178 has no hardware RX flow classifier. Offloaded flows are
 * matched in the RX NAPI poll on the 5-tuple key that RXCHK writes into the
 * receive status block (RSB), and the RX buffer is sent back zero-copy on
 * the TDMA ring of its egress port with an SPE command list. The SPE rewrites the MAC addresses,
 * the Broadcom tag, TTL, the NAT fields and the checksums. Such packets
 * bypass GRO, DSA, netfilter and qdiscs, as any offloaded flow does.
 *
 * Scope: IPv4 TCP/UDP between DSA user ports of this conduit with the
 * Broadcom tag, without VLAN, PPPoE or tunnels. Everything else is refused
 * with -EOPNOTSUPP and stays in the software flowtable.
 *
 * Hardware notes:
 * - The RSB tuple is only valid with RXCHK_CONTROL bit 3 (Broadcom tag
 *   parsing) set, so starting the engine sets it.
 * - RXCHK produces the L3 5-tuple only for frames addressed to a host MAC in
 *   its MAC lookup table (see bcmbca_sysport_mlt.h). The egress source MAC of
 *   each flow, which is the router MAC the reverse direction is addressed to,
 *   is entered there with a reference count.
 * - The flow is looked up with a software hash of the tuple; the hardware
 *   tuple hash is not used.
 */
#include <linux/hashtable.h>
#include <linux/ip.h>
#include <linux/rculist.h>
#include <net/dsa.h>
#include <net/flow_offload.h>

#define SPE_FT_SLOTS		1024		/* 128 KiB of lists, one per direction */
#define SPE_FT_PUNT14		0x3b	/* RST/SYN/FIN, frag, TTL expired, options, version */
#define RXCHK_PARSE_BRCM_TAG	BIT(3)

#include "bcmbca_sysport_ft_enc.h"
#include "bcmbca_sysport_mlt.h"

#define SPE_FT_MACS		8

/* ---- kernel integration ---- */

struct spe_ft_flow {
	struct hlist_node node;		/* bucket chain (RCU) */
	struct hlist_node cnode;	/* cookie hash (mutex) */
	struct list_head retire;
	struct rcu_head rcu;
	struct spe_ft *ft;
	unsigned long cookie;
	u32 key[4], mask0;
	struct sysport_tx_ring *ring;	/* of the egress port */
	u16 slot, mtu, retire_prod;
	u8 mac_idx;			/* ft->macs[] entry for this flow's egress SA */
	struct u64_stats_sync syncp;
	u64_stats_t packets, bytes;
	unsigned long last_used;
	u64 rep_packets, rep_bytes;	/* already reported */
};

struct spe_ft {
	struct hlist_head buckets[SPE_FT_BUCKETS];
	DECLARE_HASHTABLE(cookies, 10);
	struct bcmbca_sysport *priv;
	void *lists;
	dma_addr_t lists_dma;
	DECLARE_BITMAP(used, SPE_FT_SLOTS);
	spinlock_t retire_lock;	/* protects the retire list */
	struct list_head retired;
	unsigned int nflows;
	bool hw_on;
	u32 rxchk_saved;
	struct {
		u8 addr[ETH_ALEN];
		unsigned int refs;
		int result;		/* last MLT write result */
	} macs[SPE_FT_MACS];
	u64 hits, punts, busy, drops, refused;
};

static DEFINE_MUTEX(spe_ft_mutex);	/* control path; one SYSPORT instance */
static LIST_HEAD(spe_ft_block_list);

static u16 sysport_tx_avail(struct sysport_tx_ring *ring);
static u16 sysport_tx_submit(struct bcmbca_sysport *priv,
			     struct sysport_tx_ring *ring, struct sk_buff *skb,
			     dma_addr_t dma, u16 spe_index);

static int sysport_spe_wait_tx(struct bcmbca_sysport *priv)
{
	unsigned int r;
	u16 cons;
	int ret;

	/* Same completion boundary used by TX NAPI to release packet DMA. */
	for (r = 0; r < priv->soc->tx_rings; r++) {
		ret = read_poll_timeout_atomic(le16_to_cpu, cons,
					       cons == priv->tx[r].prod,
					       2, SPE_DRAIN_TIMEOUT_US, false,
					       READ_ONCE(priv->csb[r]));
		if (ret)
			return ret;
	}
	return 0;
}

static int sysport_spe_invalidate(struct bcmbca_sysport *priv, u16 slot)
{
	u32 value;

	sysport_writel(priv, SPE_CACHE_BUSY | slot, SPE_CACHE_CMD);
	return readl_poll_timeout_atomic(priv->base + SPE_CACHE_CMD, value,
					 !(value & SPE_CACHE_BUSY), 2,
					 SPE_TIMEOUT_US);
}

static bool spe_ft_xmit(struct bcmbca_sysport *priv, struct spe_ft *ft,
			struct spe_ft_flow *f, void *buf, unsigned int len,
			unsigned int l3len)
{
	struct netdev_queue *txq = netdev_get_tx_queue(priv->ndev, f->ring->index);
	struct sk_buff *skb;
	dma_addr_t dma;

	if (!__netif_tx_trylock(txq)) {
		ft->busy++;
		return false;
	}
	if (netif_xmit_frozen_or_stopped(txq) || !sysport_tx_avail(f->ring)) {
		__netif_tx_unlock(txq);
		ft->busy++;
		return false;
	}
	skb = napi_build_skb(buf, RX_BUF_ALLOC);
	if (!skb) {
		__netif_tx_unlock(txq);
		ft->busy++;
		return false;
	}
	skb_reserve(skb, NET_SKB_PAD + RSB_LEN);
	skb_put(skb, len);
	dma = dma_map_single(priv->dev, skb->data, skb->len, DMA_TO_DEVICE);
	if (dma_mapping_error(priv->dev, dma)) {
		__netif_tx_unlock(txq);
		dev_kfree_skb_any(skb);
		ft->drops++;
		return true;
	}
	sysport_tx_submit(priv, f->ring, skb, dma, f->slot);
	netif_txq_maybe_stop(txq, sysport_tx_avail(f->ring), 1, TX_RING_SIZE / 2);
	__netif_tx_unlock(txq);

	u64_stats_update_begin(&f->syncp);
	u64_stats_inc(&f->packets);
	u64_stats_add(&f->bytes, l3len);
	u64_stats_update_end(&f->syncp);
	if (READ_ONCE(f->last_used) != jiffies)
		WRITE_ONCE(f->last_used, jiffies);
	ft->hits++;
	return true;
}

/* NAPI context, after the RX status/length checks. True: buffer consumed. */
static bool spe_ft_rx(struct bcmbca_sysport *priv, void *buf, unsigned int len)
{
	const u8 *rsb = buf + NET_SKB_PAD;
	struct spe_ft_flow *f;
	struct spe_ft *ft;
	u32 w0, w1, w2, w3;
	bool sent = false;

	if (!rcu_access_pointer(priv->spe_ft))
		return false;
	/* rx errors, exceptions, not plain IPv4 (VLAN/PPPoE/LLC/tunnel), not valid UCAST_L3 */
	if ((rsb[1] & 0x70) || (rsb[14] & SPE_FT_PUNT14) || rsb[15] != 0x01 ||
	    (rsb[19] & 0xe0) != 0xa0)
		return false;
	w0 = get_unaligned_le32(rsb + 16);
	w1 = get_unaligned_le32(rsb + 20);
	w2 = get_unaligned_le32(rsb + 24);
	w3 = get_unaligned_le32(rsb + 28);

	rcu_read_lock();
	ft = rcu_dereference(priv->spe_ft);
	if (!ft || !READ_ONCE(ft->hw_on))
		goto out;
	hlist_for_each_entry_rcu(f, &ft->buckets[spe_ft_hash(w0, w1, w2, w3)], node) {
		if (f->key[1] != w1 || f->key[2] != w2 || f->key[3] != w3 ||
		    (w0 & f->mask0) != f->key[0])
			continue;
		/* stock MTU gate; DF/fragmentation handled by the software path */
		if (get_unaligned_le16(rsb + 8) > f->mtu) {
			ft->punts++;
			break;
		}
		sent = spe_ft_xmit(priv, ft, f, buf, len, get_unaligned_le16(rsb + 8));
		break;
	}
out:
	rcu_read_unlock();
	return sent;
}

/* ---- slots ---- */

static void spe_ft_reap(struct spe_ft *ft, bool all)
{
	struct spe_ft_flow *f, *tmp;
	u16 cons;

	spin_lock_bh(&ft->retire_lock);
	list_for_each_entry_safe(f, tmp, &ft->retired, retire) {
		/* pairs with the TX NAPI store of cons */
		cons = smp_load_acquire(&f->ring->cons);
		if (!all && (s16)(cons - f->retire_prod) < 0)
			continue;
		clear_bit(f->slot, ft->used);
		list_del(&f->retire);
		kfree(f);
	}
	spin_unlock_bh(&ft->retire_lock);
}

/* After a grace period no NAPI pass can submit the slot any more. */
static void spe_ft_rcu_retire(struct rcu_head *head)
{
	struct spe_ft_flow *f = container_of(head, struct spe_ft_flow, rcu);
	struct spe_ft *ft = f->ft;

	/* every descriptor naming the slot is at or below this producer index */
	f->retire_prod = READ_ONCE(f->ring->prod);
	spin_lock(&ft->retire_lock);
	list_add_tail(&f->retire, &ft->retired);
	spin_unlock(&ft->retire_lock);
}

static int spe_ft_slot_alloc(struct spe_ft *ft)
{
	unsigned int slot = find_first_zero_bit(ft->used, SPE_FT_SLOTS);

	if (slot >= SPE_FT_SLOTS) {
		spe_ft_reap(ft, false);
		slot = find_first_zero_bit(ft->used, SPE_FT_SLOTS);
		if (slot >= SPE_FT_SLOTS)
			return -ENOSPC;
	}
	set_bit(slot, ft->used);
	return slot;
}

/* ---- engine on/off (mutex held) ---- */

static int spe_ft_hw_start(struct spe_ft *ft)
{
	struct bcmbca_sysport *priv = ft->priv;
	unsigned int slot;
	int ret = 0;

	netif_tx_lock_bh(priv->ndev);
	if ((sysport_readl(priv, SPE_CONTROL) & SPE_EN) ||
	    sysport_readl(priv, SPE_LIST_LO) || sysport_readl(priv, SPE_LIST_HI)) {
		ret = -EBUSY;	/* engine already in use */
		goto unlock;
	}
	dma_wmb();
	sysport_writel(priv, lower_32_bits(ft->lists_dma), SPE_LIST_LO);
	sysport_writel(priv, upper_32_bits(ft->lists_dma), SPE_LIST_HI);
	sysport_rmw(priv, SPE_CONTROL, 0, SPE_EN);
	sysport_readl(priv, SPE_CONTROL);
	/* let RXCHK parse past the in-frame Broadcom tag, as the vendor driver does */
	ft->rxchk_saved = sysport_readl(priv, RXCHK_CONTROL);
	sysport_rmw(priv, RXCHK_CONTROL, 0, RXCHK_PARSE_BRCM_TAG);
	/* a reopen may have reset the MAC lookup table */
	for (slot = 0; slot < SPE_FT_MACS; slot++)
		if (ft->macs[slot].refs)
			ft->macs[slot].result = sysport_mlt_cmd(priv, ft->macs[slot].addr,
								MLT_CMD_WR);
	/* after a reopen the cache may hold stale copies of live slots */
	for_each_set_bit(slot, ft->used, SPE_FT_SLOTS) {
		ret = sysport_spe_invalidate(priv, slot);
		if (ret)
			break;
	}
	if (ret) {
		sysport_writel(priv, ft->rxchk_saved, RXCHK_CONTROL);
		sysport_rmw(priv, SPE_CONTROL, SPE_EN, 0);
		sysport_writel(priv, 0, SPE_LIST_LO);
		sysport_writel(priv, 0, SPE_LIST_HI);
	} else {
		WRITE_ONCE(ft->hw_on, true);
	}
unlock:
	netif_tx_unlock_bh(priv->ndev);
	return ret;
}

static int spe_ft_hw_stop(struct spe_ft *ft)
{
	struct bcmbca_sysport *priv = ft->priv;
	int ret;

	if (!ft->hw_on)
		return 0;
	WRITE_ONCE(ft->hw_on, false);
	synchronize_net();
	netif_tx_lock_bh(priv->ndev);
	ret = sysport_spe_wait_tx(priv);
	sysport_rmw(priv, SPE_CONTROL, SPE_EN, 0);
	sysport_readl(priv, SPE_CONTROL);
	sysport_writel(priv, ft->rxchk_saved, RXCHK_CONTROL);
	if (!ret) {
		sysport_writel(priv, 0, SPE_LIST_LO);
		sysport_writel(priv, 0, SPE_LIST_HI);
	}
	netif_tx_unlock_bh(priv->ndev);
	return ret;
}

/* ---- flow_cls commands (mutex held) ---- */

static struct net_device *spe_ft_user_port(struct bcmbca_sysport *priv,
					   struct net_device *dev, u8 *port)
{
	struct dsa_port *dp = dsa_port_from_netdev(dev);

	if (IS_ERR_OR_NULL(dp) || dsa_port_to_conduit(dp) != priv->ndev ||
	    dp->cpu_dp->tag_ops->proto != DSA_TAG_PROTO_BRCM || dp->index > 7)
		return NULL;
	*port = dp->index;
	return dev;
}

static int spe_ft_parse(struct bcmbca_sysport *priv, struct flow_cls_offload *cls,
			struct spe_ft_rule *r)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(cls);
	u8 eth[12] = {}, eth_set[12] = {}, ip[8], ip_set[8] = {}, l4[4], l4_set[4] = {};
	struct flow_match_ipv4_addrs addrs;
	struct flow_match_basic basic;
	struct flow_match_ports ports;
	struct flow_match_meta meta;
	struct flow_action_entry *act;
	struct net_device *in;
	bool redirect = false;
	int i, ret;

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_VLAN) ||
	    flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CVLAN) ||
	    flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ENC_CONTROL) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_META) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV4_ADDRS) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS))
		return -EOPNOTSUPP;

	flow_rule_match_basic(rule, &basic);
	if (basic.key->n_proto != htons(ETH_P_IP) ||
	    (basic.key->ip_proto != IPPROTO_TCP && basic.key->ip_proto != IPPROTO_UDP))
		return -EOPNOTSUPP;
	r->proto = basic.key->ip_proto;

	flow_rule_match_meta(rule, &meta);
	in = dev_get_by_index(dev_net(priv->ndev), meta.key->ingress_ifindex);
	if (!in)
		return -ENODEV;
	ret = spe_ft_user_port(priv, in, &r->in_port) ? 0 : -EOPNOTSUPP;
	dev_put(in);
	if (ret)
		return ret;

	flow_rule_match_ipv4_addrs(rule, &addrs);
	flow_rule_match_ports(rule, &ports);
	r->saddr = addrs.key->src;
	r->daddr = addrs.key->dst;
	r->sport = ports.key->src;
	r->dport = ports.key->dst;
	memcpy(ip, &r->saddr, 4);
	memcpy(ip + 4, &r->daddr, 4);
	memcpy(l4, &r->sport, 2);
	memcpy(l4 + 2, &r->dport, 2);

	flow_action_for_each(i, act, &rule->action) {
		switch (act->id) {
		case FLOW_ACTION_MANGLE:
			switch (act->mangle.htype) {
			case FLOW_ACT_MANGLE_HDR_TYPE_ETH:
				ret = spe_ft_mangle(eth, eth_set, sizeof(eth),
						    act->mangle.offset,
						    act->mangle.mask, act->mangle.val);
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_IP4:
				if (act->mangle.offset < offsetof(struct iphdr, saddr))
					return -EOPNOTSUPP;
				ret = spe_ft_mangle(ip, ip_set, sizeof(ip),
						    act->mangle.offset - offsetof(struct iphdr, saddr),
						    act->mangle.mask, act->mangle.val);
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_TCP:
			case FLOW_ACT_MANGLE_HDR_TYPE_UDP:
				ret = spe_ft_mangle(l4, l4_set, sizeof(l4),
						    act->mangle.offset,
						    act->mangle.mask, act->mangle.val);
				break;
			default:
				ret = -EOPNOTSUPP;
			}
			if (ret)
				return ret;
			break;
		case FLOW_ACTION_CSUM:
			break;
		case FLOW_ACTION_REDIRECT:
			if (redirect || !act->dev ||
			    !spe_ft_user_port(priv, act->dev, &r->out_port))
				return -EOPNOTSUPP;
			r->mtu = READ_ONCE(act->dev->mtu);
			redirect = true;
			break;
		default:	/* VLAN, PPPoE, tunnels, drop, ... */
			return -EOPNOTSUPP;
		}
	}
	if (!redirect || memchr_inv(eth_set, 1, sizeof(eth_set)))
		return -EOPNOTSUPP;	/* need the output port and both MACs */
	memcpy(r->da, eth, ETH_ALEN);
	memcpy(r->sa, eth + ETH_ALEN, ETH_ALEN);
	memcpy(&r->new_saddr, ip, 4);
	memcpy(&r->new_daddr, ip + 4, 4);
	memcpy(&r->new_sport, l4, 2);
	memcpy(&r->new_dport, l4 + 2, 2);
	return 0;
}

/* Router MAC refcount in the RXCHK MAC lookup table (mutex held). */
static int spe_ft_mac_get(struct spe_ft *ft, const u8 *mac)
{
	int i, free = -1;

	for (i = 0; i < SPE_FT_MACS; i++) {
		if (ft->macs[i].refs && ether_addr_equal(ft->macs[i].addr, mac)) {
			ft->macs[i].refs++;
			return i;
		}
		if (!ft->macs[i].refs && free < 0)
			free = i;
	}
	if (free < 0)
		return -ENOSPC;
	ft->macs[free].result = sysport_mlt_cmd(ft->priv, mac, MLT_CMD_WR);
	if (ft->macs[free].result < 0)
		return ft->macs[free].result;
	if (!(ft->macs[free].result & MLT_RESULT_OK))
		netdev_warn(ft->priv->ndev, "SPE ft MLT add %pM result %08x\n",
			    mac, ft->macs[free].result);
	ether_addr_copy(ft->macs[free].addr, mac);
	ft->macs[free].refs = 1;
	return free;
}

static void spe_ft_mac_put(struct spe_ft *ft, unsigned int i)
{
	int ret;

	if (WARN_ON_ONCE(!ft->macs[i].refs) || --ft->macs[i].refs)
		return;
	ret = sysport_mlt_clear(ft->priv, ft->macs[i].addr);
	if (ret)
		netdev_warn(ft->priv->ndev, "SPE ft MLT clear %pM failed: %d\n",
			    ft->macs[i].addr, ret);
}

static struct spe_ft_flow *spe_ft_find(struct spe_ft *ft, unsigned long cookie)
{
	struct spe_ft_flow *f;

	hash_for_each_possible(ft->cookies, f, cnode, cookie)
		if (f->cookie == cookie)
			return f;
	return NULL;
}

static void spe_ft_unlink(struct spe_ft *ft, struct spe_ft_flow *f)
{
	hlist_del_rcu(&f->node);
	hash_del(&f->cnode);
	spe_ft_mac_put(ft, f->mac_idx);
	ft->nflows--;
	call_rcu(&f->rcu, spe_ft_rcu_retire);
}

static int spe_ft_replace(struct spe_ft *ft, struct flow_cls_offload *cls)
{
	struct bcmbca_sysport *priv = ft->priv;
	__be32 words[SPE_FT_MAX_WORDS];
	struct spe_ft_rule r = {};
	u8 l2[SPE_FT_L2_MAX];
	struct spe_ft_flow *f;
	u32 mask[4];
	int n, slot, ret;

	if (!(priv->ndev->features & NETIF_F_HW_TC) || !ft->hw_on)
		return -EOPNOTSUPP;
	if (spe_ft_find(ft, cls->cookie))
		return -EEXIST;
	ret = spe_ft_parse(priv, cls, &r);
	if (ret) {
		ft->refused++;
		return ret;
	}
	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	slot = spe_ft_slot_alloc(ft);
	if (slot < 0) {
		kfree(f);
		return slot;
	}
	n = spe_ft_encode(&r, l2, spe_ft_l2(&r, true, l2), 0, words);
	memset(ft->lists + slot * SPE_LIST_SIZE, 0xff, SPE_LIST_SIZE);
	memcpy(ft->lists + slot * SPE_LIST_SIZE, words, n * sizeof(words[0]));
	wmb();		/* list in memory before the cache can refetch it */
	ret = sysport_spe_invalidate(priv, slot);
	if (!ret) {
		/* frames of the opposite direction are addressed to this SA */
		ret = spe_ft_mac_get(ft, r.sa);
		if (ret >= 0) {
			f->mac_idx = ret;
			ret = 0;
		}
	}
	if (ret) {
		clear_bit(slot, ft->used);
		kfree(f);
		return ret;
	}

	f->ft = ft;
	f->ring = &priv->tx[r.out_port < priv->soc->tx_rings ? r.out_port : 0];
	f->cookie = cls->cookie;
	f->slot = slot;
	f->mtu = r.mtu;
	spe_ft_key(&r, f->key, mask);
	f->mask0 = mask[0];
	u64_stats_init(&f->syncp);
	f->last_used = jiffies;
	hash_add(ft->cookies, &f->cnode, f->cookie);
	hlist_add_head_rcu(&f->node,
			   &ft->buckets[spe_ft_hash(f->key[0], f->key[1], f->key[2], f->key[3])]);
	ft->nflows++;
	return 0;
}

static int spe_ft_stats(struct spe_ft *ft, struct flow_cls_offload *cls)
{
	struct spe_ft_flow *f = spe_ft_find(ft, cls->cookie);
	unsigned int start;
	u64 pkts, bytes;

	if (!f)
		return -ENOENT;
	do {
		start = u64_stats_fetch_begin(&f->syncp);
		pkts = u64_stats_read(&f->packets);
		bytes = u64_stats_read(&f->bytes);
	} while (u64_stats_fetch_retry(&f->syncp, start));
	flow_stats_update(&cls->stats, bytes - f->rep_bytes, pkts - f->rep_packets,
			  0, READ_ONCE(f->last_used), FLOW_ACTION_HW_STATS_IMMEDIATE);
	f->rep_packets = pkts;
	f->rep_bytes = bytes;
	return 0;
}

static int spe_ft_block_cb(enum tc_setup_type type, void *type_data, void *cb_priv)
{
	struct flow_cls_offload *cls = type_data;
	struct net_device *ndev = cb_priv;
	struct bcmbca_sysport *priv = netdev_priv(ndev);
	struct spe_ft_flow *f;
	struct spe_ft *ft;
	int ret = -EOPNOTSUPP;

	if (type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;
	mutex_lock(&spe_ft_mutex);
	ft = rcu_dereference_protected(priv->spe_ft, lockdep_is_held(&spe_ft_mutex));
	if (!ft)
		goto out;
	switch (cls->command) {
	case FLOW_CLS_REPLACE:
		ret = spe_ft_replace(ft, cls);
		break;
	case FLOW_CLS_DESTROY:
		f = spe_ft_find(ft, cls->cookie);
		ret = f ? 0 : -ENOENT;
		if (f)
			spe_ft_unlink(ft, f);
		break;
	case FLOW_CLS_STATS:
		ret = spe_ft_stats(ft, cls);
		break;
	default:
		break;
	}
out:
	mutex_unlock(&spe_ft_mutex);
	return ret;
}

/* ---- lifetime (mutex held) ---- */

static int spe_ft_create(struct bcmbca_sysport *priv)
{
	struct spe_ft *ft;
	int ret;

	ft = kvzalloc_obj(*ft, GFP_KERNEL);
	if (!ft)
		return -ENOMEM;
	ft->lists = dma_alloc_coherent(priv->dev, SPE_FT_SLOTS * SPE_LIST_SIZE,
				       &ft->lists_dma, GFP_KERNEL);
	if (!ft->lists) {
		kvfree(ft);
		return -ENOMEM;
	}
	memset(ft->lists, 0xff, SPE_FT_SLOTS * SPE_LIST_SIZE);
	ft->priv = priv;
	hash_init(ft->cookies);
	spin_lock_init(&ft->retire_lock);
	INIT_LIST_HEAD(&ft->retired);
	if (netif_running(priv->ndev)) {
		ret = spe_ft_hw_start(ft);
		if (ret) {
			dma_free_coherent(priv->dev, SPE_FT_SLOTS * SPE_LIST_SIZE,
					  ft->lists, ft->lists_dma);
			kvfree(ft);
			return ret;
		}
	}
	rcu_assign_pointer(priv->spe_ft, ft);
	return 0;
}

static void spe_ft_destroy(struct bcmbca_sysport *priv)
{
	struct spe_ft *ft = rcu_dereference_protected(priv->spe_ft,
						      lockdep_is_held(&spe_ft_mutex));
	struct spe_ft_flow *f;
	struct hlist_node *tmp;
	int bkt;

	if (!ft)
		return;
	hash_for_each_safe(ft->cookies, bkt, tmp, f, cnode)
		spe_ft_unlink(ft, f);
	if (spe_ft_hw_stop(ft)) {
		/* a descriptor may still reference the lists: leak them */
		netdev_warn(priv->ndev, "SPE flowtable drain failed, lists retained\n");
		RCU_INIT_POINTER(priv->spe_ft, NULL);
		return;
	}
	RCU_INIT_POINTER(priv->spe_ft, NULL);
	synchronize_net();
	rcu_barrier();		/* all spe_ft_rcu_retire() callbacks have run */
	spe_ft_reap(ft, true);	/* TX drained, engine off */
	dma_free_coherent(priv->dev, SPE_FT_SLOTS * SPE_LIST_SIZE,
			  ft->lists, ft->lists_dma);
	kvfree(ft);
}

static int sysport_setup_tc_ft(struct net_device *ndev, struct flow_block_offload *f)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);
	struct flow_block_cb *block_cb;
	int ret = 0;

	if (!of_device_is_compatible(priv->dev->of_node, "brcm,bcm63178-systemport-spe"))
		return -EOPNOTSUPP;
	if (f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;
	f->driver_block_list = &spe_ft_block_list;

	mutex_lock(&spe_ft_mutex);
	switch (f->command) {
	case FLOW_BLOCK_BIND:
		block_cb = flow_block_cb_lookup(f->block, spe_ft_block_cb, ndev);
		if (block_cb) {
			flow_block_cb_incref(block_cb);
			break;
		}
		if (!rcu_access_pointer(priv->spe_ft)) {
			ret = spe_ft_create(priv);
			if (ret)
				break;
		}
		block_cb = flow_block_cb_alloc(spe_ft_block_cb, ndev, ndev, NULL);
		if (IS_ERR(block_cb)) {
			ret = PTR_ERR(block_cb);
			if (list_empty(&spe_ft_block_list))
				spe_ft_destroy(priv);
			break;
		}
		flow_block_cb_incref(block_cb);
		flow_block_cb_add(block_cb, f);
		list_add_tail(&block_cb->driver_list, &spe_ft_block_list);
		break;
	case FLOW_BLOCK_UNBIND:
		block_cb = flow_block_cb_lookup(f->block, spe_ft_block_cb, ndev);
		if (!block_cb) {
			ret = -ENOENT;
			break;
		}
		if (!flow_block_cb_decref(block_cb)) {
			flow_block_cb_remove(block_cb, f);
			list_del(&block_cb->driver_list);
			if (list_empty(&spe_ft_block_list))
				spe_ft_destroy(priv);
		}
		break;
	default:
		ret = -EOPNOTSUPP;
	}
	mutex_unlock(&spe_ft_mutex);
	return ret;
}

static int sysport_setup_tc(struct net_device *ndev, enum tc_setup_type type,
			    void *type_data)
{
	return type == TC_SETUP_FT ? sysport_setup_tc_ft(ndev, type_data) : -EOPNOTSUPP;
}

/*
 * fw4 puts every zone device into one "flags offload" flowtable, and binding
 * fails (-EOPNOTSUPP) if any device has neither ndo_setup_tc nor an indirect
 * block callback; brcmfmac (wlan0, the AP interfaces) has neither. fw4 then
 * falls back to software for all devices. So claim such devices with a block
 * that refuses every rule: the flowtable binds, flows between our DSA ports
 * are offloaded by spe_ft_block_cb, and flows touching the other devices stay
 * on the software flowtable fast path. They are retried at most once a
 * second per flow (flow_offload_refresh).
 */
static LIST_HEAD(spe_ft_indr_list);

static int spe_ft_indr_noop_cb(enum tc_setup_type type, void *type_data, void *cb_priv)
{
	return -EOPNOTSUPP;
}

static int spe_ft_indr_setup(struct net_device *dev, struct Qdisc *sch, void *cb_priv,
			     enum tc_setup_type type, void *type_data, void *data,
			     void (*cleanup)(struct flow_block_cb *block_cb))
{
	struct bcmbca_sysport *priv = cb_priv;
	struct flow_block_offload *f = type_data;
	struct flow_block_cb *block_cb;
	int ret = 0;

	if (type != TC_SETUP_FT || !f || f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS ||
	    !net_eq(dev_net(dev), dev_net(priv->ndev)))
		return -EOPNOTSUPP;
	f->driver_block_list = &spe_ft_indr_list;

	mutex_lock(&spe_ft_mutex);
	switch (f->command) {
	case FLOW_BLOCK_BIND:
		if (flow_block_cb_lookup(f->block, spe_ft_indr_noop_cb, dev)) {
			ret = -EBUSY;
			break;
		}
		block_cb = flow_indr_block_cb_alloc(spe_ft_indr_noop_cb, dev, dev, NULL,
						    f, dev, sch, data, priv, cleanup);
		if (IS_ERR(block_cb)) {
			ret = PTR_ERR(block_cb);
			break;
		}
		flow_block_cb_add(block_cb, f);
		list_add_tail(&block_cb->driver_list, &spe_ft_indr_list);
		break;
	case FLOW_BLOCK_UNBIND:
		block_cb = flow_block_cb_lookup(f->block, spe_ft_indr_noop_cb, dev);
		if (!block_cb) {
			ret = -ENOENT;
			break;
		}
		flow_indr_block_cb_remove(block_cb, f);
		list_del(&block_cb->driver_list);
		break;
	default:
		ret = -EOPNOTSUPP;
	}
	mutex_unlock(&spe_ft_mutex);
	return ret;
}

static void spe_ft_indr_release(void *cb_priv)
{
}

/* probe, after register_netdev(); remove, before unregister_netdev() */
static void spe_ft_probe(struct bcmbca_sysport *priv)
{
	if (of_device_is_compatible(priv->dev->of_node, "brcm,bcm63178-systemport-spe") &&
	    flow_indr_dev_register(spe_ft_indr_setup, priv))
		netdev_warn(priv->ndev, "SPE flowtable: no indirect block for Wi-Fi devices\n");
}

static void spe_ft_remove(struct bcmbca_sysport *priv)
{
	if (of_device_is_compatible(priv->dev->of_node, "brcm,bcm63178-systemport-spe"))
		flow_indr_dev_unregister(spe_ft_indr_setup, priv, spe_ft_indr_release);
}

/* ndo_open after sysport_hw_init(), ndo_stop before NAPI/DMA teardown. */
static void spe_ft_open(struct bcmbca_sysport *priv)
{
	struct spe_ft *ft;

	mutex_lock(&spe_ft_mutex);
	ft = rcu_dereference_protected(priv->spe_ft, lockdep_is_held(&spe_ft_mutex));
	if (ft && spe_ft_hw_start(ft))
		netdev_warn(priv->ndev, "SPE flowtable engine not restarted\n");
	mutex_unlock(&spe_ft_mutex);
}

static void spe_ft_stop(struct bcmbca_sysport *priv)
{
	struct spe_ft *ft;

	mutex_lock(&spe_ft_mutex);
	ft = rcu_dereference_protected(priv->spe_ft, lockdep_is_held(&spe_ft_mutex));
	if (ft) {
		if (spe_ft_hw_stop(ft))
			netdev_warn(priv->ndev, "SPE flowtable drain failed on stop\n");
		/* ring indexes restart at 0 on open: settle retirements now */
		rcu_barrier();
		spe_ft_reap(ft, true);
	}
	mutex_unlock(&spe_ft_mutex);
}

static unsigned int spe_ft_nmacs(struct spe_ft *ft)
{
	unsigned int i, n = 0;

	for (i = 0; i < SPE_FT_MACS; i++)
		n += !!ft->macs[i].refs;
	return n;
}

static ssize_t spe_ft_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct net_device *ndev = dev_get_drvdata(dev);
	struct bcmbca_sysport *priv = netdev_priv(ndev);
	struct spe_ft *ft;
	ssize_t len;

	mutex_lock(&spe_ft_mutex);
	ft = rcu_dereference_protected(priv->spe_ft, lockdep_is_held(&spe_ft_mutex));
	len = sysfs_emit(buf,
			 "active=%d hw=%d flows=%u slots=%u hits=%llu punts=%llu busy=%llu drops=%llu refused=%llu\n"
			 "spe_ctrl=%08x miss=%u hit=%u rxchk=%08x macs=%u\n",
			 !!ft, ft ? ft->hw_on : 0, ft ? ft->nflows : 0,
			 ft ? (unsigned int)bitmap_weight(ft->used, SPE_FT_SLOTS) : 0,
			 ft ? ft->hits : 0, ft ? ft->punts : 0, ft ? ft->busy : 0,
			 ft ? ft->drops : 0, ft ? ft->refused : 0,
			 sysport_readl(priv, SPE_CONTROL),
			 sysport_readl(priv, SPE_CACHE_MISS), sysport_readl(priv, SPE_CACHE_HIT),
			 sysport_readl(priv, RXCHK_CONTROL), ft ? spe_ft_nmacs(ft) : 0);
	mutex_unlock(&spe_ft_mutex);
	return len;
}
static DEVICE_ATTR_RO(spe_ft);

static struct attribute *sysport_spe_attrs[] = {
	&dev_attr_spe_ft.attr,
	NULL,
};
ATTRIBUTE_GROUPS(sysport_spe);
