/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Netfilter flowtable offload between the two SYSTEMPORTs of the BCM47622,
 * included by bcmbca_sysport.c. It follows the offload of the BCM63178 in
 * bcmbca_sysport_ft.h, which found out how the packet engine works.
 *
 * There is no flow classifier in the hardware. The RX NAPI looks a frame up by
 * the addresses and ports that RXCHK writes into the status block in front of
 * it, and sends the same buffer out through the SYSTEMPORT of the other port.
 * The packet engine (SPE) of that SYSTEMPORT edits the headers on the way: MAC
 * addresses, Broadcom tag, TTL, NAT and checksums. The CPU does not touch the
 * frame.
 *
 * A frame from the switch has a Broadcom tag of 4 bytes behind its MAC
 * addresses, one of the 2.5G port has none. It is taken out or put in by the
 * position where the frame begins on the way out: all bytes in front of the
 * EtherType are written anew by the command list.
 *
 * Each SYSTEMPORT has a TDMA ring for each SYSTEMPORT that sends to it. So there
 * is one producer for each ring, the RX NAPI of the other side, and no lock. The
 * same NAPI takes the sent buffers back, and puts them into its RX ring again.
 *
 * Offloaded are IPv4 TCP and UDP flows without VLAN, PPPoE or tunnels.
 * Everything else is refused and stays in the software flowtable.
 */

#include <linux/hashtable.h>
#include <linux/ip.h>
#include <linux/rculist.h>
#include <net/flow_offload.h>

#include "bcmbca_sysport_ft_enc.h"

#define SP_FLOW_LISTS_BYTES	(SP_FLOW_LISTS * SP_FLOW_LIST_BYTES)

struct bcmbca_sp_flow {
	/* For the RX NAPI, one cache line */
	struct hlist_node node;
	u32 key[4];
	u32 key_mask;
	struct bcmbca_sp *in;
	struct bcmbca_sp *out;
	u16 list;
	u16 mtu;
	u8 addr[ETH_ALEN];	/* of the router, where the frames come in */
	u8 l2_len;		/* where they go out, without the EtherType */

	struct u64_stats_sync syncp ____cacheline_aligned;
	u64_stats_t packets;
	u64_stats_t bytes;
	unsigned long last_used;

	struct hlist_node cookie_node;
	unsigned long cookie;
	u64 packets_reported;
	u64 bytes_reported;
	struct rcu_head rcu;
};

/* The flows of both SYSTEMPORTs, changed under the mutex */
static struct hlist_head bcmbca_sp_flows[SPE_FT_BUCKETS];
static DEFINE_HASHTABLE(bcmbca_sp_flow_cookies, 10);
static unsigned int bcmbca_sp_num_flows;
static DEFINE_MUTEX(bcmbca_sp_flow_mutex);
static LIST_HEAD(bcmbca_sp_flow_block_list);
static LIST_HEAD(bcmbca_sp_flow_indr_list);

static struct bcmbca_sp __rcu *bcmbca_sps[SP_NUM_FWDQ];
static atomic_t bcmbca_sp_flow_users = ATOMIC_INIT(0);

/*
 * Fast path, in the RX NAPI
 */

static void bcmbca_sp_fwd_put(struct bcmbca_sp *priv,
			      const struct bcmbca_sp_fwd_slot *slot)
{
	struct bcmbca_sp_rx_buf *buf;

	if (unlikely(slot->pool != priv->page_pool)) {
		/* The RX ring was set up anew since */
		page_pool_put_full_page(slot->pool, slot->page, false);
	} else if (priv->num_spare < SP_RX_SPARE) {
		buf = &priv->spare[priv->num_spare++];
		buf->page = slot->page;
		buf->dma = slot->rx_dma;
	} else {
		page_pool_recycle_direct(priv->page_pool, slot->page);
	}
}

/* Takes back the buffers that the other SYSTEMPORTs have sent */
static void bcmbca_sp_fwd_reclaim(struct bcmbca_sp *priv)
{
	unsigned int i;

	for (i = 0; i < SP_NUM_FWDQ; i++) {
		struct bcmbca_sp *out = rcu_dereference_bh(bcmbca_sps[i]);
		struct bcmbca_sp_fwdq *fwdq;
		u16 hw_cons;

		if (!out || !READ_ONCE(out->fwd_up))
			continue;
		fwdq = &out->fwdqs[priv->id];
		if (fwdq->cons == fwdq->prod)
			continue;

		hw_cons = FIELD_GET(TDMA_CONS,
				    sp_read(out, TDMA_PROD_CONS(SP_FWDQ(priv->id))));
		if (hw_cons == fwdq->cons) {
			/* Full and nothing sent for seconds */
			if ((u16)(fwdq->prod - fwdq->cons) == SP_FWD_RING_SIZE &&
			    time_after(jiffies, fwdq->last_sent + 5 * HZ)) {
				fwdq->last_sent = jiffies;
				schedule_delayed_work(&out->reset_work, 0);
			}
			continue;
		}
		if (WARN_ON_ONCE((u16)(hw_cons - fwdq->cons) >
				 (u16)(fwdq->prod - fwdq->cons)))
			continue;

		fwdq->last_sent = jiffies;
		while (fwdq->cons != hw_cons) {
			struct bcmbca_sp_fwd_slot *slot;

			slot = &fwdq->slots[fwdq->cons % SP_FWD_RING_SIZE];
			dma_unmap_page_attrs(out->dev, slot->dma, slot->len,
					     DMA_TO_DEVICE,
					     DMA_ATTR_SKIP_CPU_SYNC);
			bcmbca_sp_fwd_put(priv, slot);
			slot->page = NULL;
			fwdq->cons++;
		}
	}
}

/* Tells the TDMAs about the frames of this poll */
static void bcmbca_sp_fwd_kick(struct bcmbca_sp *priv)
{
	unsigned int i;

	for (i = 0; i < SP_NUM_FWDQ; i++) {
		struct bcmbca_sp *out = rcu_dereference_bh(bcmbca_sps[i]);
		struct bcmbca_sp_fwdq *fwdq;

		if (!out)
			continue;
		fwdq = &out->fwdqs[priv->id];
		if (!fwdq->new_packets)
			continue;

		sp_write(out, TDMA_PROD_CONS(SP_FWDQ(priv->id)), fwdq->prod);
		dev_sw_netstats_tx_add(out->ndev, fwdq->new_packets,
				       fwdq->new_bytes);
		fwdq->packets += fwdq->new_packets;
		fwdq->new_packets = 0;
		fwdq->new_bytes = 0;
	}
}

/* The frame behind the status block is len bytes long. True: it is taken. */
static bool bcmbca_sp_fwd(struct bcmbca_sp *priv, struct page *page,
			  dma_addr_t rx_dma, const struct bcmbca_sp_rsb *rsb,
			  unsigned int len)
{
	u32 key[4], l3, info = le32_to_cpu(rsb->info);
	unsigned int l2_len, l3_len, offset, tx_len;
	struct bcmbca_sp_fwd_slot *slot;
	struct bcmbca_sp_tx_desc *desc;
	struct bcmbca_sp_fwdq *fwdq;
	struct bcmbca_sp_flow *flow;
	struct bcmbca_sp *out;
	dma_addr_t dma;

	/* Plain IPv4 without options, not a fragment, no SYN, FIN or RST */
	if ((info & (RSB_INFO_L3_TYPE | RSB_INFO_EXCEPTION)) !=
	    FIELD_PREP(RSB_INFO_L3_TYPE, RSB_INFO_L3_TYPE_IPV4))
		return false;

	key[0] = le32_to_cpu(rsb->l4);
	key[1] = le32_to_cpu(rsb->ip_dst);
	key[2] = le32_to_cpu(rsb->ip_src);
	key[3] = le32_to_cpu(rsb->ports);

	hlist_for_each_entry_rcu_bh(flow,
				    &bcmbca_sp_flows[spe_ft_hash(key[0], key[1],
								 key[2], key[3])],
				    node)
		if (flow->key[1] == key[1] && flow->key[2] == key[2] &&
		    flow->key[3] == key[3] && flow->in == priv &&
		    flow->key[0] == (key[0] & flow->key_mask))
			goto found;
	return false;

found:
	if (!ether_addr_equal_unaligned((const u8 *)rsb + SP_RX_PREFIX_LEN,
					flow->addr))
		return false;

	l3 = le32_to_cpu(rsb->l3);
	l3_len = FIELD_GET(RSB_L3_LEN, l3);
	if (unlikely(l3_len > flow->mtu))
		return false;

	out = flow->out;
	if (unlikely(!READ_ONCE(out->fwd_up)))
		return false;

	fwdq = &out->fwdqs[priv->id];
	if (unlikely((u16)(fwdq->prod - fwdq->cons) == SP_FWD_RING_SIZE)) {
		const struct bcmbca_sp_fwd_slot drop = {
			.pool = priv->page_pool,
			.page = page,
			.rx_dma = rx_dma,
		};

		fwdq->drops++;
		bcmbca_sp_fwd_put(priv, &drop);
		return true;
	}

	/* The IP header stays where it is, the frame begins somewhere else */
	l2_len = FIELD_GET(RSB_L3_OFFSET, l3) - (SP_RX_PREFIX_LEN - sizeof(*rsb));
	offset = SP_RX_BUF_OFFSET + SP_RX_PREFIX_LEN + l2_len -
		 (flow->l2_len + 2);
	tx_len = flow->l2_len + 2 + len - l2_len;

	dma = dma_map_page_attrs(out->dev, page, offset, tx_len, DMA_TO_DEVICE,
				 DMA_ATTR_SKIP_CPU_SYNC);
	if (unlikely(dma_mapping_error(out->dev, dma)))
		return false;

	slot = &fwdq->slots[fwdq->prod % SP_FWD_RING_SIZE];
	slot->pool = priv->page_pool;
	slot->page = page;
	slot->rx_dma = rx_dma;
	slot->dma = dma;
	slot->len = tx_len;

	desc = &fwdq->ring[fwdq->prod % SP_FWD_RING_SIZE];
	desc->addr = cpu_to_le32(lower_32_bits(dma));
	desc->status = cpu_to_le32(FIELD_PREP(DESC_LEN, tx_len) |
				   FIELD_PREP(DESC_ADDR_HI, upper_32_bits(dma)) |
				   DESC_SOP | DESC_EOP | DESC_TX_APPEND_CRC);
	desc->csum = 0;
	desc->list = cpu_to_le32(FIELD_PREP(DESC_LIST_INDEX, flow->list));
	WRITE_ONCE(fwdq->prod, fwdq->prod + 1);
	fwdq->new_packets++;
	fwdq->new_bytes += tx_len;

	u64_stats_update_begin(&flow->syncp);
	u64_stats_inc(&flow->packets);
	u64_stats_add(&flow->bytes, l3_len);
	u64_stats_update_end(&flow->syncp);
	if (READ_ONCE(flow->last_used) != jiffies)
		WRITE_ONCE(flow->last_used, jiffies);

	return true;
}

/*
 * Start and stop of a SYSTEMPORT, under RTNL
 */

/* With the DMA stopped */
static void bcmbca_sp_fwd_init(struct bcmbca_sp *priv)
{
	unsigned int i;

	for (i = 0; i < SP_NUM_FWDQ; i++) {
		struct bcmbca_sp_fwdq *fwdq = &priv->fwdqs[i];

		bcmbca_sp_tdma_ring_init(priv, SP_FWDQ(i), fwdq->ring_dma,
					 SP_FWD_RING_SIZE);
		fwdq->prod = 0;
		fwdq->cons = 0;
		fwdq->last_sent = jiffies;
	}

	/* The command lists are big endian */
	sp_maskset(priv, TOPCTRL_SWAP_CFG, SWAP_CFG_SPE, 0);
	sp_write(priv, SPE_LIST_ADDR_LO, lower_32_bits(priv->lists_dma));
	sp_write(priv, SPE_LIST_ADDR_HI, upper_32_bits(priv->lists_dma));
	sp_maskset(priv, SPE_CONTROL, 0, SPE_EN);
}

/*
 * Nobody sends to this SYSTEMPORT any more when it returns. phylink has taken
 * the link down before.
 */
static void bcmbca_sp_fwd_down(struct bcmbca_sp *priv)
{
	WRITE_ONCE(priv->fwd_up, false);
	synchronize_net();
}

/* With the DMA stopped, after bcmbca_sp_fwd_down() */
static void bcmbca_sp_fwd_free(struct bcmbca_sp *priv)
{
	unsigned int i;

	for (i = 0; i < SP_NUM_FWDQ; i++) {
		struct bcmbca_sp_fwdq *fwdq = &priv->fwdqs[i];

		while (fwdq->cons != fwdq->prod) {
			struct bcmbca_sp_fwd_slot *slot;

			slot = &fwdq->slots[fwdq->cons % SP_FWD_RING_SIZE];
			dma_unmap_page_attrs(priv->dev, slot->dma, slot->len,
					     DMA_TO_DEVICE,
					     DMA_ATTR_SKIP_CPU_SYNC);
			page_pool_put_full_page(slot->pool, slot->page, false);
			slot->page = NULL;
			fwdq->cons++;
		}
		fwdq->new_packets = 0;
		fwdq->new_bytes = 0;
	}
}

/*
 * Control path, under bcmbca_sp_flow_mutex
 */

/* The SYSTEMPORT of a network device, and the port if it is one of the switch */
static struct bcmbca_sp *bcmbca_sp_flow_port(struct net_device *dev, u8 *port,
					     bool *tag)
{
	struct dsa_port *dp = NULL;

	if (IS_ENABLED(CONFIG_NET_DSA))
		dp = dsa_port_from_netdev(dev);

	*tag = !IS_ERR_OR_NULL(dp);
	*port = 0;
	if (*tag) {
		if (dp->cpu_dp->tag_ops->proto != DSA_TAG_PROTO_BRCM ||
		    dp->index > 7)
			return NULL;
		*port = dp->index;
		dev = dsa_port_to_conduit(dp);
	} else if (netdev_uses_dsa(dev)) {
		return NULL;
	}

	return dev->netdev_ops == &bcmbca_sp_netdev_ops ? netdev_priv(dev) : NULL;
}

static int bcmbca_sp_flow_parse(struct net *net, struct flow_cls_offload *cls,
				struct spe_ft_rule *r,
				struct bcmbca_sp_flow *flow, bool *tag)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(cls);
	u8 eth[2 * ETH_ALEN] = {}, eth_set[2 * ETH_ALEN] = {};
	u8 ip[8], ip_set[8] = {}, l4[4], l4_set[4] = {};
	struct flow_match_ipv4_addrs addrs;
	struct flow_action_entry *act;
	struct flow_match_basic basic;
	struct flow_match_ports ports;
	struct net_device *in, *upper;
	struct flow_match_meta meta;
	bool in_tag;
	int i, err;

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
	    (basic.key->ip_proto != IPPROTO_TCP &&
	     basic.key->ip_proto != IPPROTO_UDP))
		return -EOPNOTSUPP;
	r->proto = basic.key->ip_proto;

	flow_rule_match_meta(rule, &meta);
	in = dev_get_by_index(net, meta.key->ingress_ifindex);
	if (!in)
		return -ENODEV;
	flow->in = bcmbca_sp_flow_port(in, &r->in_port, &in_tag);
	/* The frames are addressed to the interface with the IP address */
	rcu_read_lock();
	upper = netdev_master_upper_dev_get_rcu(in);
	ether_addr_copy(flow->addr, upper ? upper->dev_addr : in->dev_addr);
	rcu_read_unlock();
	dev_put(in);
	if (!flow->in)
		return -EOPNOTSUPP;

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
				err = spe_ft_mangle(eth, eth_set, sizeof(eth),
						    act->mangle.offset,
						    act->mangle.mask,
						    act->mangle.val);
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_IP4:
				if (act->mangle.offset <
				    offsetof(struct iphdr, saddr))
					return -EOPNOTSUPP;
				err = spe_ft_mangle(ip, ip_set, sizeof(ip),
						    act->mangle.offset -
						    offsetof(struct iphdr, saddr),
						    act->mangle.mask,
						    act->mangle.val);
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_TCP:
			case FLOW_ACT_MANGLE_HDR_TYPE_UDP:
				err = spe_ft_mangle(l4, l4_set, sizeof(l4),
						    act->mangle.offset,
						    act->mangle.mask,
						    act->mangle.val);
				break;
			default:
				err = -EOPNOTSUPP;
			}
			if (err)
				return err;
			break;
		case FLOW_ACTION_CSUM:
			break;
		case FLOW_ACTION_REDIRECT:
			if (flow->out || !act->dev)
				return -EOPNOTSUPP;
			flow->out = bcmbca_sp_flow_port(act->dev, &r->out_port,
							tag);
			if (!flow->out)
				return -EOPNOTSUPP;
			flow->mtu = READ_ONCE(act->dev->mtu);
			break;
		default:	/* VLAN, PPPoE, tunnels, drop, ... */
			return -EOPNOTSUPP;
		}
	}

	/* The output port and both MAC addresses are needed */
	if (!flow->out || memchr_inv(eth_set, 1, sizeof(eth_set)))
		return -EOPNOTSUPP;

	memcpy(r->da, eth, ETH_ALEN);
	memcpy(r->sa, eth + ETH_ALEN, ETH_ALEN);
	memcpy(&r->new_saddr, ip, 4);
	memcpy(&r->new_daddr, ip + 4, 4);
	memcpy(&r->new_sport, l4, 2);
	memcpy(&r->new_dport, l4 + 2, 2);

	return 0;
}

/*
 * A free command list. After a flow is gone, descriptors in the ring can still
 * use its list, up to the producer index at that time.
 */
static int bcmbca_sp_list_alloc(struct bcmbca_sp *out)
{
	u16 cons[SP_NUM_FWDQ];
	unsigned int i, n, list = out->next_list;

	for (i = 0; i < SP_NUM_FWDQ; i++)
		cons[i] = FIELD_GET(TDMA_CONS,
				    sp_read(out, TDMA_PROD_CONS(SP_FWDQ(i))));

	for (n = 0; n < SP_FLOW_LISTS; n++, list++) {
		struct bcmbca_sp_list *l;

		list %= SP_FLOW_LISTS;
		if (test_bit_acquire(list, out->lists_used))
			continue;
		l = &out->lists_free[list];
		if ((s16)(cons[l->fwdq] - l->prod) < 0)
			continue;
		set_bit(list, out->lists_used);
		out->next_list = list + 1;
		return list;
	}

	return -ENOSPC;
}

/* No NAPI uses the flow any more */
static void bcmbca_sp_flow_free(struct rcu_head *head)
{
	struct bcmbca_sp_flow *flow = container_of(head, struct bcmbca_sp_flow,
						   rcu);
	struct bcmbca_sp *out = flow->out;
	struct bcmbca_sp_list *l = &out->lists_free[flow->list];

	l->fwdq = flow->in->id;
	l->prod = READ_ONCE(out->fwdqs[l->fwdq].prod);
	clear_bit_unlock(flow->list, out->lists_used);
	kfree(flow);
}

static struct bcmbca_sp_flow *bcmbca_sp_flow_find(unsigned long cookie)
{
	struct bcmbca_sp_flow *flow;

	hash_for_each_possible(bcmbca_sp_flow_cookies, flow, cookie_node, cookie)
		if (flow->cookie == cookie)
			return flow;

	return NULL;
}

static int bcmbca_sp_flow_add(struct net *net, struct flow_cls_offload *cls)
{
	__be32 words[SPE_FT_MAX_WORDS];
	struct bcmbca_sp_flow *flow;
	struct spe_ft_rule r = {};
	unsigned int n, l2_len;
	struct bcmbca_sp *out;
	u8 l2[SPE_FT_L2_MAX];
	int list, err;
	u32 mask[4];
	void *mem;
	bool tag;
	u32 val;

	if (bcmbca_sp_flow_find(cls->cookie))
		return -EEXIST;

	flow = kzalloc(sizeof(*flow), GFP_KERNEL);
	if (!flow)
		return -ENOMEM;

	err = bcmbca_sp_flow_parse(net, cls, &r, flow, &tag);
	if (err)
		goto err_free;

	out = flow->out;
	err = -EOPNOTSUPP;
	if (!READ_ONCE(out->fwd_up) ||
	    !(out->ndev->features & flow->in->ndev->features & NETIF_F_HW_TC))
		goto err_free;

	list = bcmbca_sp_list_alloc(out);
	if (list < 0) {
		err = list;
		goto err_free;
	}

	l2_len = spe_ft_l2(&r, tag, l2);
	n = spe_ft_encode(&r, l2, l2_len, 0, words);
	mem = out->lists + list * SP_FLOW_LIST_BYTES;
	memset(mem, 0xff, SP_FLOW_LIST_BYTES);
	memcpy(mem, words, n * sizeof(words[0]));

	/* The write waits for the list to reach the memory */
	sp_write(out, SPE_CACHE_CMD, SPE_CACHE_BUSY | list);
	err = readl_poll_timeout(out->base + SPE_CACHE_CMD, val,
				 !(val & SPE_CACHE_BUSY), 2, 3000);
	if (err) {
		clear_bit(list, out->lists_used);
		goto err_free;
	}

	flow->list = list;
	flow->l2_len = l2_len;
	flow->cookie = cls->cookie;
	flow->last_used = jiffies;
	u64_stats_init(&flow->syncp);
	spe_ft_key(&r, flow->key, mask);
	flow->key_mask = mask[0];

	hash_add(bcmbca_sp_flow_cookies, &flow->cookie_node, flow->cookie);
	hlist_add_head_rcu(&flow->node,
			   &bcmbca_sp_flows[spe_ft_hash(flow->key[0], flow->key[1],
							flow->key[2], flow->key[3])]);
	WRITE_ONCE(bcmbca_sp_num_flows, bcmbca_sp_num_flows + 1);

	return 0;

err_free:
	kfree(flow);
	return err;
}

static void bcmbca_sp_flow_del(struct bcmbca_sp_flow *flow)
{
	hlist_del_rcu(&flow->node);
	hash_del(&flow->cookie_node);
	WRITE_ONCE(bcmbca_sp_num_flows, bcmbca_sp_num_flows - 1);
	call_rcu(&flow->rcu, bcmbca_sp_flow_free);
}

static void bcmbca_sp_flow_stats(struct bcmbca_sp_flow *flow,
				 struct flow_cls_offload *cls)
{
	unsigned int start;
	u64 packets, bytes;

	do {
		start = u64_stats_fetch_begin(&flow->syncp);
		packets = u64_stats_read(&flow->packets);
		bytes = u64_stats_read(&flow->bytes);
	} while (u64_stats_fetch_retry(&flow->syncp, start));

	flow_stats_update(&cls->stats, bytes - flow->bytes_reported,
			  packets - flow->packets_reported, 0,
			  READ_ONCE(flow->last_used),
			  FLOW_ACTION_HW_STATS_IMMEDIATE);
	flow->packets_reported = packets;
	flow->bytes_reported = bytes;
}

static int bcmbca_sp_flow_block_cb(enum tc_setup_type type, void *type_data,
				   void *cb_priv)
{
	struct flow_cls_offload *cls = type_data;
	struct bcmbca_sp_flow *flow;
	int err = 0;

	if (type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;

	mutex_lock(&bcmbca_sp_flow_mutex);
	switch (cls->command) {
	case FLOW_CLS_REPLACE:
		err = bcmbca_sp_flow_add(cb_priv, cls);
		break;
	case FLOW_CLS_DESTROY:
	case FLOW_CLS_STATS:
		flow = bcmbca_sp_flow_find(cls->cookie);
		if (!flow)
			err = -ENOENT;
		else if (cls->command == FLOW_CLS_DESTROY)
			bcmbca_sp_flow_del(flow);
		else
			bcmbca_sp_flow_stats(flow, cls);
		break;
	default:
		err = -EOPNOTSUPP;
	}
	mutex_unlock(&bcmbca_sp_flow_mutex);

	return err;
}

/* All ports of a flowtable share one callback */
static int bcmbca_sp_setup_ft(struct net_device *ndev,
			      struct flow_block_offload *f)
{
	struct net *net = dev_net(ndev);
	struct flow_block_cb *block_cb;
	struct bcmbca_sp_flow *flow;
	struct hlist_node *tmp;
	int bkt, err = 0;

	if (f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	f->driver_block_list = &bcmbca_sp_flow_block_list;

	mutex_lock(&bcmbca_sp_flow_mutex);
	block_cb = flow_block_cb_lookup(f->block, bcmbca_sp_flow_block_cb, net);
	switch (f->command) {
	case FLOW_BLOCK_BIND:
		if (block_cb) {
			flow_block_cb_incref(block_cb);
			break;
		}
		block_cb = flow_block_cb_alloc(bcmbca_sp_flow_block_cb, net, net,
					       NULL);
		if (IS_ERR(block_cb)) {
			err = PTR_ERR(block_cb);
			break;
		}
		flow_block_cb_incref(block_cb);
		flow_block_cb_add(block_cb, f);
		list_add_tail(&block_cb->driver_list, &bcmbca_sp_flow_block_list);
		break;
	case FLOW_BLOCK_UNBIND:
		if (!block_cb) {
			err = -ENOENT;
			break;
		}
		if (flow_block_cb_decref(block_cb))
			break;
		flow_block_cb_remove(block_cb, f);
		list_del(&block_cb->driver_list);
		if (!list_empty(&bcmbca_sp_flow_block_list))
			break;
		hash_for_each_safe(bcmbca_sp_flow_cookies, bkt, tmp, flow,
				   cookie_node)
			bcmbca_sp_flow_del(flow);
		break;
	default:
		err = -EOPNOTSUPP;
	}
	mutex_unlock(&bcmbca_sp_flow_mutex);

	return err;
}

static int bcmbca_sp_setup_tc(struct net_device *ndev, enum tc_setup_type type,
			      void *type_data)
{
	return type == TC_SETUP_FT ? bcmbca_sp_setup_ft(ndev, type_data) :
				     -EOPNOTSUPP;
}

/*
 * The firewall of OpenWrt puts all interfaces into one flowtable, and that can
 * only have the offload flag when each of them supports it. Accept those that
 * do not, such as Wi-Fi, and refuse their flows: these stay in software.
 */
static int bcmbca_sp_flow_indr_cb(enum tc_setup_type type, void *type_data,
				  void *cb_priv)
{
	return -EOPNOTSUPP;
}

static int bcmbca_sp_flow_indr_setup(struct net_device *dev, struct Qdisc *sch,
				     void *cb_priv, enum tc_setup_type type,
				     void *type_data, void *data,
				     void (*cleanup)(struct flow_block_cb *block_cb))
{
	struct flow_block_offload *f = type_data;
	struct flow_block_cb *block_cb;
	int err = 0;

	if (type != TC_SETUP_FT || !f ||
	    f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	f->driver_block_list = &bcmbca_sp_flow_indr_list;

	mutex_lock(&bcmbca_sp_flow_mutex);
	block_cb = flow_block_cb_lookup(f->block, bcmbca_sp_flow_indr_cb, dev);
	switch (f->command) {
	case FLOW_BLOCK_BIND:
		if (block_cb) {
			err = -EBUSY;
			break;
		}
		block_cb = flow_indr_block_cb_alloc(bcmbca_sp_flow_indr_cb, dev,
						    dev, NULL, f, dev, sch, data,
						    cb_priv, cleanup);
		if (IS_ERR(block_cb)) {
			err = PTR_ERR(block_cb);
			break;
		}
		flow_block_cb_add(block_cb, f);
		list_add_tail(&block_cb->driver_list, &bcmbca_sp_flow_indr_list);
		break;
	case FLOW_BLOCK_UNBIND:
		if (!block_cb) {
			err = -ENOENT;
			break;
		}
		flow_indr_block_cb_remove(block_cb, f);
		list_del(&block_cb->driver_list);
		break;
	default:
		err = -EOPNOTSUPP;
	}
	mutex_unlock(&bcmbca_sp_flow_mutex);

	return err;
}

/*
 * Probe
 */

static void bcmbca_sp_flow_free_mem(void *data)
{
	struct bcmbca_sp *priv = data;
	unsigned int i;

	if (priv->dma_stuck)
		return;

	if (priv->lists)
		dma_free_coherent(priv->dev, SP_FLOW_LISTS_BYTES, priv->lists,
				  priv->lists_dma);
	for (i = 0; i < SP_NUM_FWDQ; i++)
		if (priv->fwdqs[i].ring)
			dma_free_coherent(priv->dev, SP_FWD_RING_BYTES,
					  priv->fwdqs[i].ring,
					  priv->fwdqs[i].ring_dma);
}

static int bcmbca_sp_flow_alloc(struct bcmbca_sp *priv)
{
	unsigned int i;
	int err;

	err = devm_add_action(priv->dev, bcmbca_sp_flow_free_mem, priv);
	if (err)
		return err;

	priv->lists = dma_alloc_coherent(priv->dev, SP_FLOW_LISTS_BYTES,
					 &priv->lists_dma, GFP_KERNEL);
	if (!priv->lists)
		return -ENOMEM;
	memset(priv->lists, 0xff, SP_FLOW_LISTS_BYTES);

	for (i = 0; i < SP_NUM_FWDQ; i++) {
		struct bcmbca_sp_fwdq *fwdq = &priv->fwdqs[i];

		fwdq->ring = dma_alloc_coherent(priv->dev, SP_FWD_RING_BYTES,
						&fwdq->ring_dma, GFP_KERNEL);
		if (!fwdq->ring)
			return -ENOMEM;
	}

	return 0;
}

static void bcmbca_sp_flow_indr_release(void *cb_priv)
{
}

/* The device is about to go */
static void bcmbca_sp_flow_unregister(void *data)
{
	struct bcmbca_sp *priv = data;

	if (atomic_dec_and_test(&bcmbca_sp_flow_users))
		flow_indr_dev_unregister(bcmbca_sp_flow_indr_setup, NULL,
					 bcmbca_sp_flow_indr_release);
	rcu_assign_pointer(bcmbca_sps[priv->id], NULL);
	synchronize_net();
	rcu_barrier();
}

static int bcmbca_sp_flow_register(struct bcmbca_sp *priv)
{
	int err;

	if (atomic_inc_return(&bcmbca_sp_flow_users) == 1) {
		err = flow_indr_dev_register(bcmbca_sp_flow_indr_setup, NULL);
		if (err) {
			atomic_dec(&bcmbca_sp_flow_users);
			return err;
		}
	}

	rcu_assign_pointer(bcmbca_sps[priv->id], priv);

	return devm_add_action_or_reset(priv->dev, bcmbca_sp_flow_unregister,
					priv);
}
