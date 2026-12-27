// SPDX-License-Identifier: GPL-2.0-only
/*
 * Broadcom BCMBCA SYSTEMPORT Ethernet driver (BCM47622, BCM63178)
 *
 * Copyright (C) 2026 Wadim Mueller <wafgo01@gmail.com>
 *
 * Only RX queue 0 and TX ring 0 are used, no Broadcom tag offload.
 *
 * BCM47622 has a UniMAC behind the DMA and drives a PHY. BCM63178 (BCM6750)
 * has a GIB (gigabit interface block) in its place that feeds the IMP port of
 * the integrated switch, so there it is a DSA conduit on a fixed link.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/dsa/brcm.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_net.h>
#include <linux/phylink.h>
#include <linux/platform_device.h>
#include <linux/u64_stats_sync.h>
#include <net/dsa.h>
#include <net/netdev_queues.h>

#include "unimac.h"

/* Top level control */
#define TOPCTRL_REV_CNTL		0x0000
#define  REV_MASK			0xffff
#define TOPCTRL_RX_FLUSH_CNTL		0x0004
#define TOPCTRL_TX_FLUSH_CNTL		0x0008
#define  TOPCTRL_FLUSH			BIT(0)
#define TOPCTRL_MISC_CNTL		0x000c
#define  MISC_CNTL_CLK_DIV		GENMASK(15, 8)
#define  MISC_CNTL_CLK_DIV_VENDOR	8
#define TOPCTRL_PM_CNTL			0x0010
#define  PM_CNTL_EEE_EN			BIT(0)
#define  PM_CNTL_TX_PM_EN		BIT(1)
#define  PM_CNTL_RX_PM_EN		BIT(2)
#define TOPCTRL_TIMER_TICK_CNTL		0x0018
#define  TIMER_TICK_VENDOR		0xfa
#define TOPCTRL_MISC_SWAP_CFG		0x0020
#define  SWAP_CFG_SPE_SWAP		GENMASK(13, 12)

/* RX checker */
#define RXCHK_CONTROL			0x0300
#define  RXCHK_EN			BIT(0)
#define  RXCHK_SKIP_FCS			BIT(1)
#define  RXCHK_LLCSNAP_HDR_ERR_ACT	BIT(19)
#define  RXCHK_PPPOE_HDR_ERR_ACT	BIT(20)
#define  RXCHK_MLT_EN			BIT(27)
/* RSB32 content selection, vendor values, layout unknown */
#define RXCHK_RSB32BX_CFG1		0x0368
#define  RSB32BX_CFG1_VENDOR		0xf
#define RXCHK_RSB32BX_CFG2		0x036c
#define  RSB32BX_CFG2_VENDOR		0x3ffff

/* RX buffer */
#define RBUF_CONTROL			0x0400
#define  RBUF_RSB_MODE			GENMASK(2, 0)
#define  RBUF_RSB_MODE_RSB32		2
#define  RBUF_BTAG_STRIP			BIT(3)
#define  RBUF_BAD_PKT_DISCARD		BIT(4)

#define SYS_PORT_UMAC_OFFSET		0x0800

/* RX DMA */
#define RDMA_CONTROL			0x3080
#define  RDMA_EN			BIT(0)
#define  RDMA_RING_CFG			GENMASK(2, 1)
#define  RDMA_RING_CFG_DDR_DESC		FIELD_PREP(RDMA_RING_CFG, 1)
/* BCM63178: DDR descriptor rings are bit 14, bit 2 discards on no buffer */
#define  RDMA_63178_DISCARD_EN		BIT(2)
#define  RDMA_63178_RING_CFG_DDR	BIT(14)
#define RDMA_STATUS			0x3084
#define  RDMA_DISABLED			BIT(0)
#define RDMA_LOCRAM_DESCRING_SIZE(q)	(0x30b0 + (q) * 4)
#define  LOCRAM_RING_EN			BIT(17)
#define  LOCRAM_RING_SIZE		GENMASK(15, 0)
#define  LOCRAM_RING_SIZE_VENDOR	128
#define RDMA_PINDEX(q)			(0x30f0 + (q) * 4)
#define RDMA_CINDEX(q)			(0x3110 + (q) * 4)
#define RDMA_BUFDONE_INTR_CFG(q)	(0x3130 + (q) * 4)
#define  RDMA_INTR_THRESH		GENMASK(7, 0)
#define  RDMA_INTR_TIMEOUT		GENMASK(31, 16)
#define RDMA_DDR_DESC_RING_START_LO(q)	(0x3170 + (q) * 8)
#define RDMA_DDR_DESC_RING_START_HI(q)	(0x3174 + (q) * 8)
#define RDMA_DDR_DESC_RING_SIZE(q)	(0x31b0 + (q) * 4)

/* TX DMA */
#define TDMA_DESC_RING_CONTROL(r)	(0x4200 + (r) * 4)
#define  TDMA_RING_EN			BIT(1)
#define TDMA_DESC_RING_MAX_THRESHOLD(r)	(0x4380 + (r) * 4)
#define TDMA_DESC_RING_INTR_CONTROL(r)	(0x4400 + (r) * 4)
#define  RING_INTR_THRESH		GENMASK(10, 0)
#define  RING_INTR_TIMEOUT		GENMASK(31, 16)
#define TDMA_DESC_RING_PROD_CONS(r)	(0x4480 + (r) * 4)
#define TDMA_DESC_RING_MAPPING(r)	(0x4500 + (r) * 4)
#define  TDMA_MAPPING_PORT		GENMASK(5, 3)
#define  TDMA_MAPPING_IGNORE_STATUS	BIT(6)
#define TDMA_DDR_DESC_RING_START_LO(r)	(0x4600 + (r) * 8)
#define TDMA_DDR_DESC_RING_START_HI(r)	(0x4604 + (r) * 8)
#define TDMA_DDR_DESC_RING_SIZE(r)	(0x4700 + (r) * 4)
/* DDR ring prefetch control, vendor value, layout unknown */
#define TDMA_DDR_DESC_RING_CTRL(r)	(0x4780 + (r) * 4)
#define  DDR_DESC_RING_CTRL_VENDOR	0x808
#define TDMA_DDR_DESC_RING_PUSH_TIMER(r) (0x4800 + (r) * 4)
#define  DDR_DESC_RING_PUSH_TIMER_VENDOR 0x10
#define TDMA_CONTROL			0x4884
#define  TDMA_EN			BIT(0)
#define  TDMA_SW_BRCM_TAG		BIT(16)
#define  TDMA_RING_CFG			BIT(19)
#define  TDMA_ACB_EN			BIT(27)
#define  TDMA_CSB_WR_EN			BIT(28)
#define  TDMA_TPD_16B_EN		BIT(29)
#define TDMA_STATUS			0x4888
#define  TDMA_DISABLED			BIT(0)
#define TDMA_TIER1_ARB_CTRL(n)		(0x4890 + (n) * 4)
#define  TIER1_ARB_CREDIT		GENMASK(19, 4)
#define  TIER1_ARB_MODE_RR		1
#define TDMA_TIER1_ARB_QUEUE_EN(n)	(0x48b0 + (n) * 4)
#define TDMA_CSB_INTR_CFG		0x48e8
#define TDMA_CSB_ADDR_LO		0x48ec
#define TDMA_CSB_ADDR_HI		0x48f0

/* BCM63178 SPE. The list index is the high half of TX descriptor word 3. */
#define SPE_CONTROL			0x6000
#define  SPE_EN				BIT(0)
#define SPE_CACHE_VALID			0x604c
#define SPE_CACHE_CMD			0x6050
#define  SPE_CACHE_BUSY			BIT(18)
#define SPE_LIST_LO			0x6054
#define SPE_LIST_HI			0x6058
#define SPE_CACHE_MISS			0x6060
#define SPE_CACHE_HIT			0x6064
#define SPE_LIST_SIZE			128
#define SPE_LIST_BYPASS			0xffff	/* descriptor uses no SPE list */
#define SPE_TIMEOUT_US			3000
/* a full ring goes out at the speed of its switch port */
#define SPE_DRAIN_TIMEOUT_US		20000

/* GIB, link to the switch IMP port (BCM63178) */
#define GIB_CONTROL			0x8000
#define  GIB_TX_EN			BIT(0)
#define  GIB_RX_EN			BIT(1)
#define  GIB_TX_FLUSH			BIT(2)
#define  GIB_RX_FLUSH			BIT(3)

/* INTRL2[0]: RX, INTRL2[1]: TX completion */
#define INTRL2(n)			(0x8200 + (n) * 0x20)
#define  INTRL2_CPU_STATUS		0x00
#define  INTRL2_CPU_CLEAR		0x08
#define  INTRL2_CPU_MASK_STATUS		0x0c
#define  INTRL2_CPU_MASK_SET		0x10
#define  INTRL2_CPU_MASK_CLEAR		0x14
#define INTC(n)				(0x8300 + (n) * 0x20)
#define  INTC_MAPPING_1			0x00
#define  INTC_MAPPING_0			0x04
#define  INTC_CSB_EN			0x0c
#define  INTC_CSB_EN_ALL		GENMASK(7, 0)
#define  INTC_SEL_RDMA_BUF_DONE		1
#define  INTC_SEL_CSB_DONE		2
#define INTRL2_NUM			5

/* TX descriptor, word 1 */
#define TX_DESC_LEN			GENMASK(31, 18)
#define TX_DESC_EOP			BIT(17)
#define TX_DESC_SOP			BIT(16)
#define TX_DESC_APP_CRC			BIT(11)

/*
 * RX status block in front of each frame. Word 0 is a copy of the RX
 * descriptor status, same layout as TX descriptor word 1.
 */
#define RSB_LEN				32
#define RSB_STATUS_LEN			GENMASK(31, 18)	/* RSB + frame (+ FCS, see rx_fcs_len) */
#define RSB_STATUS_EOP			BIT(17)
#define RSB_STATUS_SOP			BIT(16)
#define RSB_STATUS_OVFLOW		BIT(13)
#define RSB_STATUS_ERR			BIT(12)

#define RX_RING_ORDER			9
#define RX_RING_SIZE			BIT(RX_RING_ORDER)
#define TX_RING_ORDER			9
#define TX_RING_SIZE			BIT(TX_RING_ORDER)
#define TX_RINGS_MAX			5
#define RX_BUF_SIZE			2048	/* RDMA_PKTBUF_SIZE reset value */
#define RX_BUF_ALLOC			(NET_SKB_PAD + RX_BUF_SIZE + \
					 SKB_DATA_ALIGN(sizeof(struct skb_shared_info)))
/* RSB and frame must fit into one RX buffer */
#define SYSPORT_MAX_MTU			(RX_BUF_SIZE - RSB_LEN - ETH_HLEN - \
					 VLAN_HLEN - ETH_FCS_LEN)
#define CSB_SIZE			128
#define NAPI_WEIGHT			64

/* interrupt coalescing, vendor defaults */
#define RX_COAL_FRAMES			32
#define RX_COAL_TIMEOUT			0xa0
#define TX_COAL_FRAMES			128
#define TX_COAL_TIMEOUT			0x33a
#define TX_RING_MAX_THRESHOLD		32

/**
 * struct bcmbca_sysport_soc - per-SoC differences
 * @has_umac: UniMAC at SYS_PORT_UMAC_OFFSET drives a PHY. Without it the
 *	port is a GIB to the integrated switch.
 * @has_rsb32bx_cfg2: RXCHK_RSB32BX_CFG2 exists (reads 0xdeaddead on 63178)
 * @pm_en: enable EEE/TX/RX power management. On 63178 the GIB link
 *	enters low-power idle and RX stalls after a few frames.
 * @timer_tick: TOPCTRL_TIMER_TICK_CNTL value from the vendor driver
 * @rdma_ddr_mask: RDMA_CONTROL bits that select the ring mode
 * @rdma_ddr_val: RDMA_CONTROL value for DDR descriptor rings
 * @rx_fcs_len: bytes of FCS included in the RSB frame length. The 63178's
 *	GIB forwards the FCS (measured: a 1500-byte tagged IP packet reached
 *	the VLAN device as 1504 bytes); the 47622's UniMAC strips it.
 * @tx_rings: number of TX rings. With an integrated switch there is one for
 *	each of its user ports, and a ring waits while the switch reports the
 *	port congested (ACB): the switch has 128 KiB of buffers in all, and
 *	drops what the CPU sends faster than the port does.
 * @rx_cindex_credit: RDMA_CINDEX counts posted buffers (consumer index
 *	plus ring size), not the consumer index. With CINDEX == PINDEX the
 *	63178 has no buffer and writes the frame to the ring base.
 */
struct bcmbca_sysport_soc {
	bool has_umac;
	bool has_rsb32bx_cfg2;
	bool pm_en;
	u32 timer_tick;
	u32 rdma_ddr_mask;
	u32 rdma_ddr_val;
	u32 rx_fcs_len;
	unsigned int tx_rings;
	bool rx_cindex_credit;
};

struct sysport_rx_desc {
	__le32 addr;
	__le32 status;
};

struct sysport_tx_desc {
	__le32 addr;
	__le32 len_status;
	__le32 tag;
	__le32 vid;
};

struct sysport_rx_slot {
	void *buf;
	dma_addr_t dma;
};

struct sysport_tx_slot {
	struct sk_buff *skb;
	dma_addr_t dma;
	unsigned int len;
};

struct sysport_tx_ring {
	/* xmit */
	u16 prod ____cacheline_aligned_in_smp;
	unsigned int index;
	struct sysport_tx_desc *desc;
	dma_addr_t desc_dma;
	struct u64_stats_sync drop_stats_sync;
	u64 dropped;

	/* TX NAPI */
	u16 cons ____cacheline_aligned_in_smp;
	struct sysport_tx_slot slots[TX_RING_SIZE];
};

struct bcmbca_sysport {
	struct net_device *ndev;
	struct device *dev;
	void __iomem *base;
	const struct bcmbca_sysport_soc *soc;
	int irq_rx;
	int irq_tx;
	char irq_rx_name[IFNAMSIZ + 3];
	char irq_tx_name[IFNAMSIZ + 3];

	struct sysport_rx_desc *rx_ring;
	__le16 *csb;
	dma_addr_t rx_ring_dma;
	dma_addr_t csb_dma;

	/* protects UMAC_CMD read-modify-write */
	spinlock_t cmd_lock;

	struct phylink *phylink;
	struct phylink_config phylink_config;
	struct notifier_block netdev_nb;

	/* RX NAPI */
	struct napi_struct rx_napi ____cacheline_aligned_in_smp;
	u16 rx_cons;
	u16 rx_missed;
	struct u64_stats_sync rx_stats_sync;
	u64 rx_packets;
	u64 rx_bytes;
	u64 rx_errors;
	u64 rx_dropped;
	u64 rx_missed_errors;
	u64 rx_length_errors;
	struct sysport_rx_slot rx_slots[RX_RING_SIZE];

#if IS_ENABLED(CONFIG_BCMBCA_SYSPORT_FLOW_OFFLOAD)
	struct spe_ft __rcu *spe_ft;
#endif

	/* TX NAPI */
	struct napi_struct tx_napi ____cacheline_aligned_in_smp;
	struct u64_stats_sync tx_stats_sync;
	u64 tx_packets;
	u64 tx_bytes;

	struct sysport_tx_ring tx[TX_RINGS_MAX];
};

static u16 sysport_rx_cindex(const struct bcmbca_sysport *priv)
{
	return priv->rx_cons + (priv->soc->rx_cindex_credit ? RX_RING_SIZE : 0);
}

static u32 sysport_readl(struct bcmbca_sysport *priv, u32 off)
{
	return readl_relaxed(priv->base + off);
}

static void sysport_writel(struct bcmbca_sysport *priv, u32 val, u32 off)
{
	writel_relaxed(val, priv->base + off);
}

static void sysport_rmw(struct bcmbca_sysport *priv, u32 off, u32 clr, u32 set)
{
	sysport_writel(priv, (sysport_readl(priv, off) & ~clr) | set, off);
}

static u32 umac_readl(struct bcmbca_sysport *priv, u32 off)
{
	return sysport_readl(priv, SYS_PORT_UMAC_OFFSET + off);
}

static void umac_writel(struct bcmbca_sysport *priv, u32 val, u32 off)
{
	sysport_writel(priv, val, SYS_PORT_UMAC_OFFSET + off);
}

static void intrl2_mask(struct bcmbca_sysport *priv, int n)
{
	sysport_writel(priv, BIT(0), INTRL2(n) + INTRL2_CPU_MASK_SET);
}

static void intrl2_unmask(struct bcmbca_sysport *priv, int n)
{
	sysport_writel(priv, BIT(0), INTRL2(n) + INTRL2_CPU_MASK_CLEAR);
}

static void intrl2_ack(struct bcmbca_sysport *priv, int n)
{
	sysport_writel(priv, BIT(0), INTRL2(n) + INTRL2_CPU_CLEAR);
}

/* ack and make sure it reached HW before we look for new work */
static void intrl2_ack_sync(struct bcmbca_sysport *priv, int n)
{
	intrl2_ack(priv, n);
	readl(priv->base + INTRL2(n) + INTRL2_CPU_STATUS);
}

static bool intrl2_pending(struct bcmbca_sysport *priv, int n)
{
	u32 stat = sysport_readl(priv, INTRL2(n) + INTRL2_CPU_STATUS);

	return stat & ~sysport_readl(priv, INTRL2(n) + INTRL2_CPU_MASK_STATUS) &
	       BIT(0);
}

static void intrl2_disable_all(struct bcmbca_sysport *priv)
{
	int n;

	for (n = 0; n < INTRL2_NUM; n++) {
		sysport_writel(priv, ~0U, INTRL2(n) + INTRL2_CPU_MASK_SET);
		sysport_writel(priv, ~0U, INTRL2(n) + INTRL2_CPU_CLEAR);
	}
}

static void *sysport_rx_alloc(struct bcmbca_sysport *priv, dma_addr_t *dma,
			      bool in_napi)
{
	void *buf;

	buf = in_napi ? napi_alloc_frag(RX_BUF_ALLOC) :
			netdev_alloc_frag(RX_BUF_ALLOC);
	if (!buf)
		return NULL;

	*dma = dma_map_single(priv->dev, buf + NET_SKB_PAD, RX_BUF_SIZE,
			      DMA_FROM_DEVICE);
	if (dma_mapping_error(priv->dev, *dma)) {
		skb_free_frag(buf);
		return NULL;
	}

	return buf;
}

static void sysport_rx_post(struct bcmbca_sysport *priv, unsigned int idx,
			    void *buf, dma_addr_t dma)
{
	priv->rx_slots[idx].buf = buf;
	priv->rx_slots[idx].dma = dma;
	priv->rx_ring[idx].addr = cpu_to_le32(lower_32_bits(dma));
	priv->rx_ring[idx].status = 0;
}

#if IS_ENABLED(CONFIG_BCMBCA_SYSPORT_FLOW_OFFLOAD)
#include "bcmbca_sysport_ft.h"
#endif

static int sysport_rx_poll(struct napi_struct *napi, int budget)
{
	struct bcmbca_sysport *priv = container_of(napi, struct bcmbca_sysport, rx_napi);
	unsigned int errors = 0, len_errors = 0, dropped = 0;
	struct net_device *ndev = priv->ndev;
	unsigned int done = 0, pkts = 0;
	u64 bytes = 0;
	u32 val;
	u16 pindex, missed;

	val = sysport_readl(priv, RDMA_PINDEX(0));
	dma_rmb();
	pindex = lower_16_bits(val);
	missed = upper_16_bits(val);

	while (done < budget && priv->rx_cons != pindex) {
		unsigned int idx = priv->rx_cons & (RX_RING_SIZE - 1);
		struct sysport_rx_slot *slot = &priv->rx_slots[idx];
		void *buf = slot->buf, *new_buf;
		struct sk_buff *skb;
		dma_addr_t new_dma;
		unsigned int len, fcs;
		u32 status;

		new_buf = sysport_rx_alloc(priv, &new_dma, true);
		if (!new_buf) {
			/* keep old buffer in the ring */
			dropped++;
			dma_sync_single_for_device(priv->dev, slot->dma,
						   RX_BUF_SIZE, DMA_FROM_DEVICE);
			goto next;
		}
		dma_unmap_single(priv->dev, slot->dma, RX_BUF_SIZE, DMA_FROM_DEVICE);
		sysport_rx_post(priv, idx, new_buf, new_dma);

		status = get_unaligned_le32(buf + NET_SKB_PAD);
		len = FIELD_GET(RSB_STATUS_LEN, status);
		fcs = priv->soc->rx_fcs_len;

		/*
		 * A frame larger than the buffer is split, drop all parts.
		 * A frame longer than UMAC_MAX_FRAME_LEN is truncated to it
		 * and delivered with a good status; without the FCS a valid
		 * frame is always shorter than that.
		 */
		if ((status & (RSB_STATUS_SOP | RSB_STATUS_EOP)) !=
		    (RSB_STATUS_SOP | RSB_STATUS_EOP) ||
		    len < RSB_LEN + ETH_ZLEN + fcs ||
		    len > RSB_LEN + READ_ONCE(ndev->mtu) + ETH_HLEN +
			  VLAN_HLEN + fcs) {
			errors++;
			len_errors++;
			skb_free_frag(buf);
			goto next;
		}
		if (status & (RSB_STATUS_ERR | RSB_STATUS_OVFLOW)) {
			errors++;
			skb_free_frag(buf);
			goto next;
		}
		len -= RSB_LEN + fcs;
#if IS_ENABLED(CONFIG_BCMBCA_SYSPORT_FLOW_OFFLOAD)
		if (spe_ft_rx(priv, buf, len)) {
			pkts++;
			bytes += len;
			goto next;
		}
#endif

		skb = napi_build_skb(buf, RX_BUF_ALLOC);
		if (!skb) {
			dropped++;
			skb_free_frag(buf);
			goto next;
		}
		skb_reserve(skb, NET_SKB_PAD + RSB_LEN);
		skb_put(skb, len);
		skb->protocol = eth_type_trans(skb, ndev);

		pkts++;
		bytes += len;
		napi_gro_receive(napi, skb);
next:
		priv->rx_cons++;
		done++;
	}

	writel(sysport_rx_cindex(priv), priv->base + RDMA_CINDEX(0));

	u64_stats_update_begin(&priv->rx_stats_sync);
	priv->rx_packets += pkts;
	priv->rx_bytes += bytes;
	priv->rx_errors += errors;
	priv->rx_length_errors += len_errors;
	priv->rx_dropped += dropped;
	priv->rx_missed_errors += (u16)(missed - priv->rx_missed);
	u64_stats_update_end(&priv->rx_stats_sync);
	priv->rx_missed = missed;

	if (done < budget) {
		/* ack first, a frame after the check raises the IRQ again */
		intrl2_ack_sync(priv, 0);
		if (lower_16_bits(sysport_readl(priv, RDMA_PINDEX(0))) !=
		    priv->rx_cons)
			return budget;
		if (napi_complete_done(napi, done))
			intrl2_unmask(priv, 0);
	}

	return done;
}

static irqreturn_t sysport_rx_isr(int irq, void *data)
{
	struct bcmbca_sysport *priv = data;

	if (!intrl2_pending(priv, 0))
		return IRQ_NONE;

	intrl2_mask(priv, 0);
	intrl2_ack(priv, 0);
	napi_schedule(&priv->rx_napi);
	return IRQ_HANDLED;
}

static u16 sysport_tx_avail(struct sysport_tx_ring *ring)
{
	/* pairs with smp_store_release() in sysport_tx_reclaim() */
	u16 cons = smp_load_acquire(&ring->cons);

	return TX_RING_SIZE - 1 - (u16)(READ_ONCE(ring->prod) - cons);
}

static void sysport_tx_reclaim(struct bcmbca_sysport *priv,
			       struct sysport_tx_ring *ring, int budget,
			       unsigned int *tx_pkts, unsigned int *tx_bytes)
{
	unsigned int pkts = 0, bytes = 0;
	u16 hw_cons, cons = ring->cons;

	hw_cons = le16_to_cpu(READ_ONCE(priv->csb[ring->index]));
	if (cons == hw_cons)
		return;
	dma_rmb();

	while (cons != hw_cons) {
		struct sysport_tx_slot *slot;

		slot = &ring->slots[cons & (TX_RING_SIZE - 1)];
		dma_unmap_single(priv->dev, slot->dma, slot->len, DMA_TO_DEVICE);
		bytes += slot->len;
		pkts++;
		napi_consume_skb(slot->skb, budget);
		slot->skb = NULL;
		cons++;
	}
	/* slots are free only after this, pairs with sysport_tx_avail() */
	smp_store_release(&ring->cons, cons);

	netif_txq_completed_wake(netdev_get_tx_queue(priv->ndev, ring->index),
				 pkts, bytes, sysport_tx_avail(ring),
				 TX_RING_SIZE / 2);
	*tx_pkts += pkts;
	*tx_bytes += bytes;
}

static int sysport_tx_poll(struct napi_struct *napi, int budget)
{
	struct bcmbca_sysport *priv = container_of(napi, struct bcmbca_sysport, tx_napi);
	unsigned int r, pkts = 0, bytes = 0;

	for (r = 0; r < priv->soc->tx_rings; r++)
		sysport_tx_reclaim(priv, &priv->tx[r], budget, &pkts, &bytes);

	u64_stats_update_begin(&priv->tx_stats_sync);
	priv->tx_packets += pkts;
	priv->tx_bytes += bytes;
	u64_stats_update_end(&priv->tx_stats_sync);

	/* netpoll calls with budget 0 and must not complete NAPI */
	if (!budget)
		return 0;

	/* ack first, a completion after the check raises the IRQ again */
	intrl2_ack_sync(priv, 1);
	for (r = 0; r < priv->soc->tx_rings; r++)
		if (le16_to_cpu(READ_ONCE(priv->csb[r])) != priv->tx[r].cons)
			return budget;
	if (napi_complete_done(napi, 0))
		intrl2_unmask(priv, 1);

	return 0;
}

static irqreturn_t sysport_tx_isr(int irq, void *data)
{
	struct bcmbca_sysport *priv = data;

	if (!intrl2_pending(priv, 1))
		return IRQ_NONE;

	intrl2_mask(priv, 1);
	intrl2_ack(priv, 1);
	napi_schedule(&priv->tx_napi);
	return IRQ_HANDLED;
}

static u16 sysport_tx_submit(struct bcmbca_sysport *priv,
			     struct sysport_tx_ring *ring, struct sk_buff *skb,
			     dma_addr_t dma, u16 spe_index)
{
	u16 prod = ring->prod;
	unsigned int idx = prod & (TX_RING_SIZE - 1);
	struct sysport_tx_slot *slot = &ring->slots[idx];
	struct sysport_tx_desc *desc = &ring->desc[idx];

	slot->skb = skb;
	slot->dma = dma;
	slot->len = skb->len;
	desc->addr = cpu_to_le32(lower_32_bits(dma));
	desc->len_status = cpu_to_le32(FIELD_PREP(TX_DESC_LEN, skb->len) |
				       TX_DESC_SOP | TX_DESC_EOP |
				       TX_DESC_APP_CRC |
				       (upper_32_bits(dma) & 0xff));
	desc->tag = 0;
	desc->vid = cpu_to_le32((u32)spe_index << 16);

	netdev_tx_sent_queue(netdev_get_tx_queue(priv->ndev, ring->index),
			     skb->len);
	WRITE_ONCE(ring->prod, ++prod);
	dma_wmb();	/* descriptor before the doorbell */
	sysport_writel(priv, prod, TDMA_DESC_RING_PROD_CONS(ring->index));
	return prod;
}

static void sysport_tx_drop(struct sysport_tx_ring *ring)
{
	u64_stats_update_begin(&ring->drop_stats_sync);
	ring->dropped++;
	u64_stats_update_end(&ring->drop_stats_sync);
}

static netdev_tx_t sysport_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);
	struct sysport_tx_ring *ring = &priv->tx[skb_get_queue_mapping(skb)];
	struct netdev_queue *txq = netdev_get_tx_queue(ndev, ring->index);
	dma_addr_t dma;

	/* the queue can be woken while the ring is still full */
	if (unlikely(!sysport_tx_avail(ring)) &&
	    !netif_txq_try_stop(txq, sysport_tx_avail(ring), 1))
		return NETDEV_TX_BUSY;

	if (unlikely(skb->len > FIELD_MAX(TX_DESC_LEN))) {
		sysport_tx_drop(ring);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	if (skb_put_padto(skb, ETH_ZLEN)) {
		sysport_tx_drop(ring);
		return NETDEV_TX_OK;
	}

	dma = dma_map_single(priv->dev, skb->data, skb->len, DMA_TO_DEVICE);
	if (dma_mapping_error(priv->dev, dma)) {
		sysport_tx_drop(ring);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	sysport_tx_submit(priv, ring, skb, dma, SPE_LIST_BYPASS);
	netif_txq_maybe_stop(txq, sysport_tx_avail(ring), 1, TX_RING_SIZE / 2);

	return NETDEV_TX_OK;
}

/* The DSA tagger has put the switch port into the queue mapping */
static u16 sysport_select_queue(struct net_device *ndev, struct sk_buff *skb,
				struct net_device *sb_dev)
{
	u16 port;

	if (!netdev_uses_dsa(ndev))
		return netdev_pick_tx(ndev, skb, sb_dev);

	port = BRCM_TAG_GET_PORT(skb_get_queue_mapping(skb));
	return port < ndev->real_num_tx_queues ? port : 0;
}

static int sysport_dma_stop(struct bcmbca_sysport *priv)
{
	u32 val;
	int ret;

	sysport_rmw(priv, RDMA_CONTROL, RDMA_EN, 0);
	sysport_rmw(priv, TDMA_CONTROL, TDMA_EN, 0);

	ret = readl_poll_timeout(priv->base + RDMA_STATUS, val,
				 val & RDMA_DISABLED, 10, 10000);
	if (ret)
		dev_warn(priv->dev, "RDMA did not stop: %08x\n", val);

	ret = readl_poll_timeout(priv->base + TDMA_STATUS, val,
				 val & TDMA_DISABLED, 10, 10000);
	if (ret)
		dev_warn(priv->dev, "TDMA did not stop: %08x\n", val);

	return 0;
}

static void sysport_free_rings(struct bcmbca_sysport *priv)
{
	unsigned int i, r;

	for (i = 0; i < RX_RING_SIZE; i++) {
		struct sysport_rx_slot *slot = &priv->rx_slots[i];

		if (!slot->buf)
			continue;
		dma_unmap_single(priv->dev, slot->dma, RX_BUF_SIZE, DMA_FROM_DEVICE);
		skb_free_frag(slot->buf);
		slot->buf = NULL;
	}

	for (r = 0; r < priv->soc->tx_rings; r++) {
		struct sysport_tx_ring *ring = &priv->tx[r];

		for (i = 0; i < TX_RING_SIZE; i++) {
			struct sysport_tx_slot *slot = &ring->slots[i];

			if (!slot->skb)
				continue;
			dma_unmap_single(priv->dev, slot->dma, slot->len,
					 DMA_TO_DEVICE);
			dev_kfree_skb_any(slot->skb);
			slot->skb = NULL;
		}
		netdev_tx_reset_queue(netdev_get_tx_queue(priv->ndev, r));
		if (ring->desc)
			dma_free_coherent(priv->dev,
					  TX_RING_SIZE * sizeof(*ring->desc),
					  ring->desc, ring->desc_dma);
		ring->desc = NULL;
	}

	if (priv->rx_ring)
		dma_free_coherent(priv->dev, RX_RING_SIZE * sizeof(*priv->rx_ring),
				  priv->rx_ring, priv->rx_ring_dma);
	if (priv->csb)
		dma_free_coherent(priv->dev, CSB_SIZE, priv->csb, priv->csb_dma);
	priv->rx_ring = NULL;
	priv->csb = NULL;
}

static int sysport_alloc_rings(struct bcmbca_sysport *priv)
{
	unsigned int i, r;

	priv->rx_ring = dma_alloc_coherent(priv->dev,
					   RX_RING_SIZE * sizeof(*priv->rx_ring),
					   &priv->rx_ring_dma, GFP_KERNEL);
	priv->csb = dma_alloc_coherent(priv->dev, CSB_SIZE, &priv->csb_dma,
				       GFP_KERNEL);
	if (!priv->rx_ring || !priv->csb)
		goto err;
	for (r = 0; r < priv->soc->tx_rings; r++) {
		struct sysport_tx_ring *ring = &priv->tx[r];

		ring->desc = dma_alloc_coherent(priv->dev,
						TX_RING_SIZE * sizeof(*ring->desc),
						&ring->desc_dma, GFP_KERNEL);
		if (!ring->desc)
			goto err;
	}

	for (i = 0; i < RX_RING_SIZE; i++) {
		dma_addr_t dma;
		void *buf;

		buf = sysport_rx_alloc(priv, &dma, false);
		if (!buf)
			goto err;
		sysport_rx_post(priv, i, buf, dma);
	}

	return 0;

err:
	sysport_free_rings(priv);
	return -ENOMEM;
}

static void sysport_set_mac(struct bcmbca_sysport *priv, const u8 *addr)
{
	if (!priv->soc->has_umac)
		return;
	umac_writel(priv, get_unaligned_be32(addr), UMAC_MAC0);
	umac_writel(priv, get_unaligned_be16(addr + 4), UMAC_MAC1);
}

static void sysport_umac_reset(struct bcmbca_sysport *priv)
{
	u32 cmd;

	if (!priv->soc->has_umac) {
		/* stop the GIB and hold its FIFOs in flush until hw_init */
		sysport_rmw(priv, GIB_CONTROL, GIB_TX_EN | GIB_RX_EN,
			    GIB_TX_FLUSH | GIB_RX_FLUSH);
		return;
	}

	spin_lock_bh(&priv->cmd_lock);
	cmd = umac_readl(priv, UMAC_CMD) & ~(CMD_TX_EN | CMD_RX_EN);
	umac_writel(priv, cmd | CMD_SW_RESET, UMAC_CMD);
	udelay(10);
	umac_writel(priv, cmd, UMAC_CMD);
	spin_unlock_bh(&priv->cmd_lock);
}

static void sysport_set_max_frame_len(struct bcmbca_sysport *priv,
				      unsigned int mtu)
{
	if (!priv->soc->has_umac)
		return;
	umac_writel(priv, mtu + ETH_HLEN + VLAN_HLEN + ETH_FCS_LEN,
		    UMAC_MAX_FRAME_LEN);
}

static int sysport_hw_init(struct bcmbca_sysport *priv)
{
	unsigned int r, n = priv->soc->tx_rings;
	u32 val;
	int ret;

	/* a pause frame can stall TDMA, reset UniMAC before draining */
	sysport_umac_reset(priv);
	sysport_dma_stop(priv);
	intrl2_disable_all(priv);
	/* rings stay off until doorbell is reset, see below */
	for (r = 0; r < n; r++)
		sysport_writel(priv, 0, TDMA_DESC_RING_CONTROL(r));

	/* ring indexes survive a soft reset, only the flush clears them */
	sysport_writel(priv, TOPCTRL_FLUSH, TOPCTRL_RX_FLUSH_CNTL);
	sysport_writel(priv, TOPCTRL_FLUSH, TOPCTRL_TX_FLUSH_CNTL);
	usleep_range(1000, 2000);
	sysport_writel(priv, 0, TOPCTRL_RX_FLUSH_CNTL);
	sysport_writel(priv, 0, TOPCTRL_TX_FLUSH_CNTL);

	/* RX/TX are enabled in mac_link_up */
	if (priv->soc->has_umac) {
		spin_lock_bh(&priv->cmd_lock);
		umac_writel(priv, 0, UMAC_CMD);
		spin_unlock_bh(&priv->cmd_lock);
	} else {
		sysport_rmw(priv, GIB_CONTROL, GIB_TX_FLUSH | GIB_RX_FLUSH, 0);
	}
	sysport_set_mac(priv, priv->ndev->dev_addr);
	sysport_set_max_frame_len(priv, priv->ndev->mtu);

	sysport_rmw(priv, TOPCTRL_MISC_SWAP_CFG, SWAP_CFG_SPE_SWAP, 0);
	sysport_writel(priv, priv->soc->timer_tick, TOPCTRL_TIMER_TICK_CNTL);

	/* do not drop frames with errors in the LLC/SNAP or PPPoE header */
	sysport_rmw(priv, RXCHK_CONTROL,
		    RXCHK_LLCSNAP_HDR_ERR_ACT | RXCHK_PPPOE_HDR_ERR_ACT,
		    RXCHK_EN | RXCHK_SKIP_FCS);
	sysport_rmw(priv, RXCHK_RSB32BX_CFG1, 0, RSB32BX_CFG1_VENDOR);
	if (priv->soc->has_rsb32bx_cfg2)
		sysport_writel(priv, RSB32BX_CFG2_VENDOR, RXCHK_RSB32BX_CFG2);
	/* a DSA conduit must hand the Broadcom tag to the stack */
	sysport_rmw(priv, RBUF_CONTROL, RBUF_RSB_MODE | RBUF_BTAG_STRIP,
		    FIELD_PREP(RBUF_RSB_MODE, RBUF_RSB_MODE_RSB32) |
		    RBUF_BAD_PKT_DISCARD);

	priv->rx_cons = 0;
	for (r = 0; r < n; r++) {
		priv->tx[r].prod = 0;
		priv->tx[r].cons = 0;
		priv->csb[r] = 0;
	}

	sysport_rmw(priv, RDMA_CONTROL, RDMA_EN | priv->soc->rdma_ddr_mask,
		    priv->soc->rdma_ddr_val);
	sysport_writel(priv, sysport_rx_cindex(priv), RDMA_CINDEX(0));
	sysport_writel(priv, lower_32_bits(priv->rx_ring_dma),
		       RDMA_DDR_DESC_RING_START_LO(0));
	sysport_writel(priv, upper_32_bits(priv->rx_ring_dma),
		       RDMA_DDR_DESC_RING_START_HI(0));
	sysport_writel(priv, RX_RING_ORDER, RDMA_DDR_DESC_RING_SIZE(0));
	sysport_writel(priv, LOCRAM_RING_EN |
		       FIELD_PREP(LOCRAM_RING_SIZE, LOCRAM_RING_SIZE_VENDOR),
		       RDMA_LOCRAM_DESCRING_SIZE(0));
	sysport_writel(priv, FIELD_PREP(RDMA_INTR_TIMEOUT, RX_COAL_TIMEOUT) |
		       FIELD_PREP(RDMA_INTR_THRESH, RX_COAL_FRAMES),
		       RDMA_BUFDONE_INTR_CFG(0));

	sysport_writel(priv, 1, TDMA_CSB_INTR_CFG);
	sysport_writel(priv, lower_32_bits(priv->csb_dma), TDMA_CSB_ADDR_LO);
	sysport_writel(priv, upper_32_bits(priv->csb_dma), TDMA_CSB_ADDR_HI);
	sysport_rmw(priv, TDMA_CONTROL, 0, TDMA_CSB_WR_EN);

	for (r = 0; r < n; r++) {
		struct sysport_tx_ring *ring = &priv->tx[r];

		sysport_writel(priv, TX_RING_MAX_THRESHOLD,
			       TDMA_DESC_RING_MAX_THRESHOLD(r));
		sysport_writel(priv, lower_32_bits(ring->desc_dma),
			       TDMA_DDR_DESC_RING_START_LO(r));
		sysport_writel(priv, upper_32_bits(ring->desc_dma),
			       TDMA_DDR_DESC_RING_START_HI(r));
		sysport_writel(priv, TX_RING_ORDER, TDMA_DDR_DESC_RING_SIZE(r));
		sysport_writel(priv, DDR_DESC_RING_CTRL_VENDOR,
			       TDMA_DDR_DESC_RING_CTRL(r));
		sysport_writel(priv, DDR_DESC_RING_PUSH_TIMER_VENDOR,
			       TDMA_DDR_DESC_RING_PUSH_TIMER(r));
		sysport_writel(priv, FIELD_PREP(RING_INTR_TIMEOUT, TX_COAL_TIMEOUT) |
			       FIELD_PREP(RING_INTR_THRESH, TX_COAL_FRAMES),
			       TDMA_DESC_RING_INTR_CONTROL(r));
		/* queue 0 of switch port r */
		sysport_writel(priv, n > 1 ? FIELD_PREP(TDMA_MAPPING_PORT, r) :
					     TDMA_MAPPING_IGNORE_STATUS,
			       TDMA_DESC_RING_MAPPING(r));
	}
	sysport_writel(priv, n > 1 ? FIELD_PREP(TIER1_ARB_CREDIT, 0x20) |
				     TIER1_ARB_MODE_RR : 0,
		       TDMA_TIER1_ARB_CTRL(0));
	sysport_writel(priv, GENMASK(n - 1, 0), TDMA_TIER1_ARB_QUEUE_EN(0));

	sysport_writel(priv, INTC_SEL_RDMA_BUF_DONE, INTC(0) + INTC_MAPPING_0);
	sysport_writel(priv, 0, INTC(1) + INTC_MAPPING_1);
	sysport_writel(priv, INTC_SEL_CSB_DONE, INTC(1) + INTC_MAPPING_0);
	sysport_writel(priv, INTC_CSB_EN_ALL, INTC(1) + INTC_CSB_EN);

	sysport_rmw(priv, TDMA_CONTROL, TDMA_SW_BRCM_TAG,
		    TDMA_TPD_16B_EN | TDMA_RING_CFG |
		    (n > 1 ? TDMA_ACB_EN : 0));
	sysport_rmw(priv, RXCHK_CONTROL, 0, RXCHK_MLT_EN);

	wmb();	/* rings before DMA enable */

	sysport_rmw(priv, RDMA_CONTROL, 0, RDMA_EN);
	ret = readl_poll_timeout(priv->base + RDMA_STATUS, val,
				 !(val & RDMA_DISABLED), 10, 10000);
	if (ret) {
		dev_err(priv->dev, "RDMA did not start: %08x\n", val);
		sysport_dma_stop(priv);
		return ret;
	}

	sysport_rmw(priv, TDMA_CONTROL, 0, TDMA_EN);
	ret = readl_poll_timeout(priv->base + TDMA_STATUS, val,
				 !(val & TDMA_DISABLED), 10, 10000);
	if (ret) {
		dev_err(priv->dev, "TDMA did not start: %08x\n", val);
		sysport_dma_stop(priv);
		return ret;
	}

	/*
	 * The doorbell is not cleared by the flush. If the ring is enabled
	 * before, HW fetches old descriptors and TX hangs.
	 */
	for (r = 0; r < n; r++) {
		sysport_writel(priv, 0, TDMA_DESC_RING_PROD_CONS(r));
		sysport_writel(priv, TDMA_RING_EN, TDMA_DESC_RING_CONTROL(r));
	}

	/* vendor clock divider setting */
	sysport_rmw(priv, TOPCTRL_MISC_CNTL, MISC_CNTL_CLK_DIV,
		    FIELD_PREP(MISC_CNTL_CLK_DIV, MISC_CNTL_CLK_DIV_VENDOR));
	if (priv->soc->pm_en)
		sysport_rmw(priv, TOPCTRL_PM_CNTL, 0,
			    PM_CNTL_EEE_EN | PM_CNTL_TX_PM_EN | PM_CNTL_RX_PM_EN);
	else
		sysport_writel(priv, 0, TOPCTRL_PM_CNTL);

	/*
	 * RDMA_PINDEX[31:16] counts frames dropped because no buffer was
	 * available. It is not reset by the DMA flush, so use the current
	 * value as the baseline.
	 */
	priv->rx_missed = upper_16_bits(sysport_readl(priv, RDMA_PINDEX(0)));

	return 0;
}

static void sysport_mac_config(struct phylink_config *config, unsigned int mode,
			       const struct phylink_link_state *state)
{
}

static void sysport_mac_link_down(struct phylink_config *config,
				  unsigned int mode, phy_interface_t interface)
{
	struct bcmbca_sysport *priv = netdev_priv(to_net_dev(config->dev));

	if (!priv->soc->has_umac) {
		sysport_rmw(priv, GIB_CONTROL, GIB_TX_EN | GIB_RX_EN, 0);
		return;
	}

	spin_lock_bh(&priv->cmd_lock);
	umac_writel(priv, umac_readl(priv, UMAC_CMD) & ~(CMD_TX_EN | CMD_RX_EN),
		    UMAC_CMD);
	spin_unlock_bh(&priv->cmd_lock);
}

static void sysport_mac_link_up(struct phylink_config *config,
				struct phy_device *phy, unsigned int mode,
				phy_interface_t interface, int speed, int duplex,
				bool tx_pause, bool rx_pause)
{
	struct bcmbca_sysport *priv = netdev_priv(to_net_dev(config->dev));
	u32 cmd = 0;

	/* the GIB runs at a fixed 1G to the switch, no pause or speed setup */
	if (!priv->soc->has_umac) {
		sysport_rmw(priv, GIB_CONTROL, 0, GIB_TX_EN | GIB_RX_EN);
		return;
	}

	switch (speed) {
	case SPEED_1000:
		cmd |= CMD_SPEED_1000 << CMD_SPEED_SHIFT;
		break;
	case SPEED_100:
		cmd |= CMD_SPEED_100 << CMD_SPEED_SHIFT;
		break;
	default:
		cmd |= CMD_SPEED_10 << CMD_SPEED_SHIFT;
		break;
	}
	if (duplex == DUPLEX_HALF)
		cmd |= CMD_HD_EN;
	if (!rx_pause)
		cmd |= CMD_RX_PAUSE_IGNORE;
	if (!tx_pause)
		cmd |= CMD_TX_PAUSE_IGNORE;

	spin_lock_bh(&priv->cmd_lock);
	cmd |= umac_readl(priv, UMAC_CMD) &
	       ~((CMD_SPEED_MASK << CMD_SPEED_SHIFT) | CMD_HD_EN |
		 CMD_RX_PAUSE_IGNORE | CMD_TX_PAUSE_IGNORE);
	umac_writel(priv, cmd | CMD_TX_EN | CMD_RX_EN, UMAC_CMD);
	spin_unlock_bh(&priv->cmd_lock);
}

static const struct phylink_mac_ops sysport_phylink_ops = {
	.mac_config	= sysport_mac_config,
	.mac_link_down	= sysport_mac_link_down,
	.mac_link_up	= sysport_mac_link_up,
};

static void sysport_set_rx_mode(struct net_device *ndev);

static int sysport_open(struct net_device *ndev)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);
	int ret;

	ret = sysport_alloc_rings(priv);
	if (ret)
		return ret;

	ret = sysport_hw_init(priv);
	if (ret)
		goto err_rings;

	ret = phylink_of_phy_connect(priv->phylink, priv->dev->of_node, 0);
	if (ret)
		goto err_dma;

	snprintf(priv->irq_rx_name, sizeof(priv->irq_rx_name), "%s-rx",
		 ndev->name);
	snprintf(priv->irq_tx_name, sizeof(priv->irq_tx_name), "%s-tx",
		 ndev->name);
	ret = request_irq(priv->irq_rx, sysport_rx_isr, 0, priv->irq_rx_name,
			  priv);
	if (ret)
		goto err_phy;
	ret = request_irq(priv->irq_tx, sysport_tx_isr, 0, priv->irq_tx_name,
			  priv);
	if (ret)
		goto err_irq_rx;

	napi_enable(&priv->rx_napi);
	napi_enable(&priv->tx_napi);
	intrl2_ack(priv, 0);
	intrl2_ack(priv, 1);
	intrl2_unmask(priv, 0);
	intrl2_unmask(priv, 1);

	phylink_start(priv->phylink);
	sysport_set_rx_mode(ndev);
#if IS_ENABLED(CONFIG_BCMBCA_SYSPORT_FLOW_OFFLOAD)
	spe_ft_open(priv);
#endif
	netif_tx_start_all_queues(ndev);
	return 0;

err_irq_rx:
	free_irq(priv->irq_rx, priv);
err_phy:
	phylink_disconnect_phy(priv->phylink);
err_dma:
	sysport_dma_stop(priv);
err_rings:
	sysport_free_rings(priv);
	return ret;
}

static int sysport_stop(struct net_device *ndev)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);

	netif_tx_stop_all_queues(ndev);
#if IS_ENABLED(CONFIG_BCMBCA_SYSPORT_FLOW_OFFLOAD)
	spe_ft_stop(priv);
#endif
	phylink_stop(priv->phylink);
	phylink_disconnect_phy(priv->phylink);

	napi_disable(&priv->rx_napi);
	napi_disable(&priv->tx_napi);
	/* a poll can still unmask right after napi_complete_done() */
	synchronize_net();
	intrl2_mask(priv, 0);
	intrl2_mask(priv, 1);
	free_irq(priv->irq_rx, priv);
	free_irq(priv->irq_tx, priv);

	/* a pause frame can stall TDMA, reset UniMAC before draining */
	sysport_umac_reset(priv);
	sysport_dma_stop(priv);
	sysport_free_rings(priv);
	return 0;
}

static int sysport_change_mtu(struct net_device *ndev, int new_mtu)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);

	WRITE_ONCE(ndev->mtu, new_mtu);
	sysport_set_max_frame_len(priv, new_mtu);
	return 0;
}

static int sysport_set_mac_address(struct net_device *ndev, void *p)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);
	int ret;

	ret = eth_mac_addr(ndev, p);
	if (ret)
		return ret;
	sysport_set_mac(priv, ndev->dev_addr);
	return 0;
}

static int sysport_ioctl(struct net_device *ndev, struct ifreq *ifr, int cmd)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);

	return phylink_mii_ioctl(priv->phylink, ifr, cmd);
}

static void sysport_set_rx_mode(struct net_device *ndev)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);
	u32 cmd;

	/* the GIB has no address filter */
	if (!priv->soc->has_umac)
		return;

	spin_lock_bh(&priv->cmd_lock);
	cmd = umac_readl(priv, UMAC_CMD);
	if (ndev->flags & IFF_PROMISC)
		cmd |= CMD_PROMISC;
	else
		cmd &= ~CMD_PROMISC;
	umac_writel(priv, cmd, UMAC_CMD);
	spin_unlock_bh(&priv->cmd_lock);
}

static void sysport_get_stats64(struct net_device *ndev,
				struct rtnl_link_stats64 *stats)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);
	unsigned int r, start;

	do {
		start = u64_stats_fetch_begin(&priv->rx_stats_sync);
		stats->rx_packets = priv->rx_packets;
		stats->rx_bytes = priv->rx_bytes;
		stats->rx_errors = priv->rx_errors;
		stats->rx_dropped = priv->rx_dropped;
		stats->rx_missed_errors = priv->rx_missed_errors;
		stats->rx_length_errors = priv->rx_length_errors;
	} while (u64_stats_fetch_retry(&priv->rx_stats_sync, start));

	do {
		start = u64_stats_fetch_begin(&priv->tx_stats_sync);
		stats->tx_packets = priv->tx_packets;
		stats->tx_bytes = priv->tx_bytes;
	} while (u64_stats_fetch_retry(&priv->tx_stats_sync, start));

	for (r = 0; r < priv->soc->tx_rings; r++) {
		struct sysport_tx_ring *ring = &priv->tx[r];
		u64 dropped;

		do {
			start = u64_stats_fetch_begin(&ring->drop_stats_sync);
			dropped = ring->dropped;
		} while (u64_stats_fetch_retry(&ring->drop_stats_sync, start));
		stats->tx_dropped += dropped;
	}
}

static const struct net_device_ops sysport_netdev_ops = {
	.ndo_open		= sysport_open,
	.ndo_stop		= sysport_stop,
	.ndo_start_xmit		= sysport_xmit,
	.ndo_select_queue	= sysport_select_queue,
	.ndo_set_mac_address	= sysport_set_mac_address,
	.ndo_change_mtu		= sysport_change_mtu,
	.ndo_set_rx_mode	= sysport_set_rx_mode,
	.ndo_get_stats64	= sysport_get_stats64,
	.ndo_validate_addr	= eth_validate_addr,
	.ndo_eth_ioctl		= sysport_ioctl,
#if IS_ENABLED(CONFIG_BCMBCA_SYSPORT_FLOW_OFFLOAD)
	.ndo_setup_tc		= sysport_setup_tc,
#endif
};

static int sysport_get_link_ksettings(struct net_device *ndev,
				      struct ethtool_link_ksettings *cmd)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);

	return phylink_ethtool_ksettings_get(priv->phylink, cmd);
}

static int sysport_set_link_ksettings(struct net_device *ndev,
				      const struct ethtool_link_ksettings *cmd)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);

	return phylink_ethtool_ksettings_set(priv->phylink, cmd);
}

static const struct ethtool_ops sysport_ethtool_ops = {
	.get_link		= ethtool_op_get_link,
	.get_link_ksettings	= sysport_get_link_ksettings,
	.set_link_ksettings	= sysport_set_link_ksettings,
};

/* A ring watches queue 0 of its switch port. DSA gives the netdev of a port one
 * TX queue for each egress queue of the switch, and the stack spreads the flows
 * over them: leave it queue 0 only.
 */
static int sysport_netdevice_event(struct notifier_block *nb,
				   unsigned long event, void *ptr)
{
	struct bcmbca_sysport *priv = container_of(nb, struct bcmbca_sysport,
						   netdev_nb);
	struct netdev_notifier_changeupper_info *info = ptr;

	if (event != NETDEV_CHANGEUPPER ||
	    netdev_notifier_info_to_dev(ptr) != priv->ndev ||
	    !info->linking || !dsa_user_dev_check(info->upper_dev))
		return NOTIFY_DONE;

	return notifier_from_errno(netif_set_real_num_tx_queues(info->upper_dev, 1));
}

static int bcmbca_sysport_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct bcmbca_sysport_soc *soc = of_device_get_match_data(dev);
	struct bcmbca_sysport *priv;
	struct net_device *ndev;
	phy_interface_t mode;
	unsigned int r;
	int ret;

	ndev = devm_alloc_etherdev_mqs(dev, sizeof(*priv), soc->tx_rings, 1);
	if (!ndev)
		return -ENOMEM;
	SET_NETDEV_DEV(ndev, dev);
	platform_set_drvdata(pdev, ndev);

	priv = netdev_priv(ndev);
	priv->ndev = ndev;
	priv->dev = dev;
	priv->soc = soc;
	spin_lock_init(&priv->cmd_lock);
	u64_stats_init(&priv->rx_stats_sync);
	u64_stats_init(&priv->tx_stats_sync);
	for (r = 0; r < soc->tx_rings; r++) {
		priv->tx[r].index = r;
		u64_stats_init(&priv->tx[r].drop_stats_sync);
	}

	priv->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->base))
		return PTR_ERR(priv->base);

	priv->irq_rx = platform_get_irq_byname(pdev, "intrl2-0");
	if (priv->irq_rx < 0)
		return priv->irq_rx;
	priv->irq_tx = platform_get_irq_byname(pdev, "intrl2-1");
	if (priv->irq_tx < 0)
		return priv->irq_tx;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	/* CFE leaves RX DMA running into its own buffers */
	sysport_umac_reset(priv);
	sysport_dma_stop(priv);
	intrl2_disable_all(priv);

	ret = of_get_ethdev_address(dev->of_node, ndev);
	if (ret == -EPROBE_DEFER)
		return ret;
	if (ret)
		eth_hw_addr_random(ndev);

	ret = of_get_phy_mode(dev->of_node, &mode);
	if (ret)
		return dev_err_probe(dev, ret, "missing phy-mode\n");

	priv->phylink_config.dev = &ndev->dev;
	priv->phylink_config.type = PHYLINK_NETDEV;
	priv->phylink_config.mac_capabilities = MAC_SYM_PAUSE | MAC_ASYM_PAUSE |
						MAC_10 | MAC_100 | MAC_1000FD;
	__set_bit(mode, priv->phylink_config.supported_interfaces);

	priv->phylink = phylink_create(&priv->phylink_config,
				       of_fwnode_handle(dev->of_node), mode,
				       &sysport_phylink_ops);
	if (IS_ERR(priv->phylink))
		return PTR_ERR(priv->phylink);

	ndev->netdev_ops = &sysport_netdev_ops;
	ndev->ethtool_ops = &sysport_ethtool_ops;
	ndev->max_mtu = SYSPORT_MAX_MTU;
#if IS_ENABLED(CONFIG_BCMBCA_SYSPORT_FLOW_OFFLOAD)
	/* flowtable offload; "ethtool -K eth0 hw-tc-offload off" refuses new flows */
	if (of_device_is_compatible(dev->of_node, "brcm,bcm63178-systemport-spe")) {
		ndev->hw_features |= NETIF_F_HW_TC;
		ndev->features |= NETIF_F_HW_TC;
	}
#endif
	netif_napi_add_weight(ndev, &priv->rx_napi, sysport_rx_poll, NAPI_WEIGHT);
	netif_napi_add_tx(ndev, &priv->tx_napi, sysport_tx_poll);

	/* before the switch finds its conduit */
	if (soc->tx_rings > 1) {
		priv->netdev_nb.notifier_call = sysport_netdevice_event;
		ret = register_netdevice_notifier(&priv->netdev_nb);
		if (ret)
			goto err_phylink;
	}

	ret = register_netdev(ndev);
	if (ret)
		goto err_notifier;
#if IS_ENABLED(CONFIG_BCMBCA_SYSPORT_FLOW_OFFLOAD)
	spe_ft_probe(priv);
#endif

	netdev_info(ndev, "BCMBCA SYSTEMPORT rev %u at %pa, irq %d/%d\n",
		    sysport_readl(priv, TOPCTRL_REV_CNTL) & REV_MASK,
		    &pdev->resource[0].start, priv->irq_rx, priv->irq_tx);
	return 0;

err_notifier:
	if (soc->tx_rings > 1)
		unregister_netdevice_notifier(&priv->netdev_nb);
err_phylink:
	phylink_destroy(priv->phylink);
	return ret;
}

static void bcmbca_sysport_remove(struct platform_device *pdev)
{
	struct net_device *ndev = platform_get_drvdata(pdev);
	struct bcmbca_sysport *priv = netdev_priv(ndev);

#if IS_ENABLED(CONFIG_BCMBCA_SYSPORT_FLOW_OFFLOAD)
	spe_ft_remove(priv);
#endif
	unregister_netdev(ndev);
	if (priv->soc->tx_rings > 1)
		unregister_netdevice_notifier(&priv->netdev_nb);
	phylink_destroy(priv->phylink);
}

/* Stop RX/TX DMA before kexec or reboot: otherwise RDMA keeps writing
 * received frames into buffers the next kernel already owns.
 */
static void bcmbca_sysport_shutdown(struct platform_device *pdev)
{
	struct net_device *ndev = platform_get_drvdata(pdev);

	if (!ndev)
		return;
	rtnl_lock();
	netif_device_detach(ndev);
	if (netif_running(ndev))
		dev_close(ndev);
	rtnl_unlock();
}

static const struct bcmbca_sysport_soc bcm47622_soc = {
	.has_umac = true,
	.has_rsb32bx_cfg2 = true,
	.pm_en = true,
	.timer_tick = TIMER_TICK_VENDOR,
	.rdma_ddr_mask = RDMA_RING_CFG,
	.rdma_ddr_val = BIT(1),	/* RDMA_RING_CFG = 1 */
	.tx_rings = 1,
};

static const struct bcmbca_sysport_soc bcm63178_soc = {
	.timer_tick = 0x12c,
	.rdma_ddr_mask = RDMA_RING_CFG | RDMA_63178_RING_CFG_DDR,
	.rdma_ddr_val = RDMA_63178_RING_CFG_DDR | RDMA_63178_DISCARD_EN,
	.rx_fcs_len = ETH_FCS_LEN,
	.tx_rings = 5,		/* switch ports 0-4 */
	.rx_cindex_credit = true,
};

static const struct of_device_id bcmbca_sysport_of_match[] = {
	{ .compatible = "brcm,bcm63178-systemport-spe", .data = &bcm63178_soc },
	{ }
};
MODULE_DEVICE_TABLE(of, bcmbca_sysport_of_match);

static struct platform_driver bcmbca_sysport_driver = {
	.probe	= bcmbca_sysport_probe,
	.remove	= bcmbca_sysport_remove,
	.shutdown = bcmbca_sysport_shutdown,
	.driver	= {
#if IS_ENABLED(CONFIG_BCMBCA_SYSPORT_FLOW_OFFLOAD)
		.dev_groups	= sysport_spe_groups,
#endif
		.name		= "bcmbca-sysport-spe",
		.of_match_table	= bcmbca_sysport_of_match,
	},
};
module_platform_driver(bcmbca_sysport_driver);

MODULE_DESCRIPTION("Broadcom BCMBCA SYSTEMPORT Ethernet driver");
MODULE_LICENSE("GPL");
