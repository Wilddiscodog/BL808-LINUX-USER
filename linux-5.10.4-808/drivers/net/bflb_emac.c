// SPDX-License-Identifier: GPL-2.0
/*
 * BL808 EMAC (OpenCores ethmac + RMII) for a strapped RTL8201F.
 *
 * MDIO is not used. GPIO33 and GPIO38 are the only MDIO pads and both are
 * occupied, so the link is fixed at 100 Mbps full duplex. The PHY must be
 * strapped for RMII and must drive 50 MHz into GPIO24. E907 must not enable
 * the same EMAC interrupt (m0ic line 24).
 *
 * Packet buffers live in MCU OCRAM (DTS memory-region). TX and RX completion
 * both run under NAPI (ethoc-style), with INT_MASK polarity matching the BL808
 * RM (1 = masked). BD_IRQ is coalesced to cut m0ic hardirq rate.
 */

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of_address.h>
#include <linux/of_net.h>
#include <linux/platform_device.h>
#include <linux/skbuff.h>

#define EMAC_MODE		0x00
#define EMAC_INT_SOURCE		0x04
#define EMAC_INT_MASK		0x08
#define EMAC_IPGT		0x0c
#define EMAC_PACKETLEN		0x18
#define EMAC_COLLCONFIG		0x1c
#define EMAC_TX_BD_NUM		0x20
#define EMAC_MAC_ADDR0		0x40
#define EMAC_MAC_ADDR1		0x44
#define EMAC_BD_BASE		0x400

#define EMAC_RXEN		BIT(0)
#define EMAC_TXEN		BIT(1)
#define EMAC_BRO		BIT(3)
#define EMAC_PRO		BIT(5)
#define EMAC_IFG		BIT(6)
#define EMAC_FULLD		BIT(10)
#define EMAC_CRCEN		BIT(13)
#define EMAC_PAD		BIT(15)
#define EMAC_RECSMALL		BIT(16)
#define EMAC_RMII_EN		BIT(17)

#define EMAC_INT_TXB		BIT(0)
#define EMAC_INT_TXE		BIT(1)
#define EMAC_INT_RXB		BIT(2)
#define EMAC_INT_RXE		BIT(3)
#define EMAC_INT_BUSY		BIT(4)
#define EMAC_INT_TXC		BIT(5)
#define EMAC_INT_RXC		BIT(6)
#define EMAC_INT_ALL		(EMAC_INT_TXB | EMAC_INT_TXE | EMAC_INT_RXB | \
				 EMAC_INT_RXE | EMAC_INT_BUSY | EMAC_INT_TXC | \
				 EMAC_INT_RXC)
/* BL808 INT_MASK: bit 1 = masked. Keep control-frame IRQs masked always. */
#define EMAC_INT_MASK_IDLE	(EMAC_INT_TXC | EMAC_INT_RXC)
#define EMAC_INT_MASK_TX	(EMAC_INT_TXB | EMAC_INT_TXE)
#define EMAC_INT_MASK_RX	(EMAC_INT_RXB | EMAC_INT_RXE | EMAC_INT_BUSY)
#define EMAC_INT_MASK_NAPI	(EMAC_INT_MASK_TX | EMAC_INT_MASK_RX)

#define EMAC_BD_TX_EOF		BIT(10)
#define EMAC_BD_TX_CRC		BIT(11)
#define EMAC_BD_TX_PAD		BIT(12)
#define EMAC_BD_WRAP		BIT(13)
#define EMAC_BD_IRQ		BIT(14)
#define EMAC_BD_TX_RD		BIT(15)
#define EMAC_BD_RX_E		BIT(15)
/* OpenCores RX status: only these are fatal (ethoc drops on them). */
#define EMAC_BD_RX_LC		BIT(0)
#define EMAC_BD_RX_CRC		BIT(1)
#define EMAC_BD_RX_SF		BIT(2)
#define EMAC_BD_RX_TL		BIT(3)
#define EMAC_BD_RX_DN		BIT(4)
#define EMAC_BD_RX_RE		BIT(5)
#define EMAC_BD_RX_OR		BIT(6)
#define EMAC_BD_RX_MISS		BIT(7) /* not fatal — count only, still deliver */
#define EMAC_BD_RX_DROP		(EMAC_BD_RX_LC | EMAC_BD_RX_CRC | EMAC_BD_RX_SF | \
				 EMAC_BD_RX_TL | EMAC_BD_RX_RE | EMAC_BD_RX_OR)
#define EMAC_BD_TX_ERR		(BIT(0) | BIT(1) | BIT(2) | BIT(3) | BIT(4))
#define EMAC_BD_TX_BASE		(EMAC_BD_TX_RD | EMAC_BD_TX_PAD | \
				 EMAC_BD_TX_CRC | EMAC_BD_TX_EOF)

/*
 * OCRAM pool is 48KB @ 0x22024000 (DTS memory-region). 16+16×1536 = 48KB.
 * Final: v3 (TX NAPI + RX Miss not fatal + IFG + OCRAM ioremap).
 */
#define EMAC_TX_BD		16
#define EMAC_RX_BD		16
#define EMAC_PKT		1536
#define EMAC_POOL_SIZE		(EMAC_TX_BD * EMAC_PKT + EMAC_RX_BD * EMAC_PKT)
#define EMAC_NAPI_WEIGHT	64
/* 1 = IRQ every BD. Coalescing (e.g. 4) regressed RX under m0ic. */
#define EMAC_IRQ_COAL		1
#define EMAC_RST_ASSERT_MS	20
#define EMAC_RST_RELEASE_MS	150

#define GLB_PHYS		0x20000000UL
#define GLB_SIZE		0x1000
#define GLB_ETH_CFG0		0x390
#define GLB_CGEN_CFG2		0x588
#define GLB_GPIO_CFG0		0x8c4
#define GLB_EMAC_CLK_BITS	(BIT(19) | BIT(23))
#define GLB_ETH_SEL_REF_O	BIT(5)
#define GLB_ETH_INV_TX		BIT(7)
#define GLB_ETH_INV_RX		BIT(10)

#define GPIO_IE			BIT(0)
#define GPIO_SMT			BIT(1)
#define GPIO_DRV_MASK		(0x3 << 2)
#define GPIO_DRV_1		(1 << 2)
#define GPIO_PU			BIT(4)
#define GPIO_PD			BIT(5)
#define GPIO_OE			BIT(6)
#define GPIO_FUNC_SHIFT		8
#define GPIO_FUNC_MASK		(0x1f << GPIO_FUNC_SHIFT)
#define GPIO_FUNC_EMAC		8
#define EMAC_PIN_FIRST		24
#define EMAC_PIN_LAST		31

struct bflb_emac {
	struct net_device *ndev;
	struct device *dev;
	struct napi_struct napi;
	void __iomem *base;
	void __iomem *glb;
	struct gpio_desc *rst;
	int irq;
	bool opened;
	void __iomem *pool_cpu;
	dma_addr_t pool_dma;
	size_t pool_size;
	void __iomem *tx_cpu;
	dma_addr_t tx_dma;
	void __iomem *rx_cpu;
	dma_addr_t rx_dma;
	u16 tx_prod;
	u16 tx_cons;
	u16 rx_slot;
};

static void __iomem *bflb_emac_bd(struct bflb_emac *priv, int index)
{
	return priv->base + EMAC_BD_BASE + index * 8;
}

static u32 bflb_emac_bd_irq_bit(unsigned int index, unsigned int last)
{
	if (EMAC_IRQ_COAL <= 1)
		return EMAC_BD_IRQ;
	if (index == last || ((index + 1) % EMAC_IRQ_COAL) == 0)
		return EMAC_BD_IRQ;
	return 0;
}

static void bflb_emac_write_mac(struct bflb_emac *priv)
{
	const u8 *m = priv->ndev->dev_addr;

	writel((m[2] << 24) | (m[3] << 16) | (m[4] << 8) | m[5],
	       priv->base + EMAC_MAC_ADDR0);
	writel((m[0] << 8) | m[1], priv->base + EMAC_MAC_ADDR1);
}

static u32 bflb_emac_mode(struct net_device *ndev)
{
	u32 mode = EMAC_RMII_EN | EMAC_RECSMALL | EMAC_PAD | EMAC_CRCEN |
		   EMAC_BRO | EMAC_IFG | EMAC_FULLD;

	if ((ndev->flags & (IFF_PROMISC | IFF_ALLMULTI)) || netdev_mc_count(ndev))
		mode |= EMAC_PRO;
	return mode;
}

static void bflb_emac_pins(struct bflb_emac *priv)
{
	int pin;

	for (pin = EMAC_PIN_FIRST; pin <= EMAC_PIN_LAST; pin++) {
		void __iomem *cfg = priv->glb + GLB_GPIO_CFG0 + pin * 4;
		u32 val = readl(cfg);

		val |= GPIO_IE | GPIO_SMT | GPIO_PU;
		val &= ~(GPIO_PD | GPIO_OE | GPIO_DRV_MASK | GPIO_FUNC_MASK);
		val |= GPIO_DRV_1 | (GPIO_FUNC_EMAC << GPIO_FUNC_SHIFT);
		writel(val, cfg);
	}
}

static void bflb_emac_clock(struct bflb_emac *priv)
{
	u32 val;

	val = readl(priv->glb + GLB_CGEN_CFG2);
	val |= GLB_EMAC_CLK_BITS;
	writel(val, priv->glb + GLB_CGEN_CFG2);

	/* PHY sources 50 MHz. Datasheet timing for "clock from ETH PHY". */
	val = readl(priv->glb + GLB_ETH_CFG0);
	val &= ~(GLB_ETH_SEL_REF_O | GLB_ETH_INV_TX);
	val |= GLB_ETH_INV_RX;
	writel(val, priv->glb + GLB_ETH_CFG0);
}

static void bflb_emac_mask_napi(struct bflb_emac *priv)
{
	writel(EMAC_INT_MASK_IDLE | EMAC_INT_MASK_NAPI,
	       priv->base + EMAC_INT_MASK);
}

static void bflb_emac_unmask_napi(struct bflb_emac *priv)
{
	writel(EMAC_INT_MASK_IDLE, priv->base + EMAC_INT_MASK);
}

static void bflb_emac_init_bds(struct bflb_emac *priv)
{
	int i;

	priv->tx_prod = 0;
	priv->tx_cons = 0;
	priv->rx_slot = 0;

	for (i = 0; i < EMAC_TX_BD; i++) {
		void __iomem *bd = bflb_emac_bd(priv, i);
		u32 stat = (i == EMAC_TX_BD - 1) ? EMAC_BD_WRAP : 0;

		writel((u32)(priv->tx_dma + i * EMAC_PKT), bd + 4);
		writel(stat, bd);
	}

	for (i = 0; i < EMAC_RX_BD; i++) {
		void __iomem *bd = bflb_emac_bd(priv, EMAC_TX_BD + i);
		u32 stat = (EMAC_PKT << 16) | EMAC_BD_RX_E |
			   bflb_emac_bd_irq_bit(i, EMAC_RX_BD - 1);

		if (i == EMAC_RX_BD - 1)
			stat |= EMAC_BD_WRAP;
		writel((u32)(priv->rx_dma + i * EMAC_PKT), bd + 4);
		writel(stat, bd);
	}

	writel(EMAC_TX_BD, priv->base + EMAC_TX_BD_NUM);
}

static void bflb_emac_hw_setup(struct bflb_emac *priv)
{
	u32 mode = bflb_emac_mode(priv->ndev);

	writel(0, priv->base + EMAC_MODE);
	writel(EMAC_INT_ALL, priv->base + EMAC_INT_MASK);
	writel(EMAC_INT_ALL, priv->base + EMAC_INT_SOURCE);

	writel(mode, priv->base + EMAC_MODE);
	writel(0x18, priv->base + EMAC_IPGT);
	writel((64 << 16) | EMAC_PKT, priv->base + EMAC_PACKETLEN);
	writel((0xf << 16) | 0x3f, priv->base + EMAC_COLLCONFIG);
	bflb_emac_write_mac(priv);
	bflb_emac_init_bds(priv);
	wmb();
}

static void bflb_emac_hw_enable(struct bflb_emac *priv)
{
	u32 mode = bflb_emac_mode(priv->ndev);

	writel(mode | EMAC_RXEN | EMAC_TXEN, priv->base + EMAC_MODE);
	bflb_emac_unmask_napi(priv);
}

static void bflb_emac_hw_disable(struct bflb_emac *priv)
{
	u32 mode = readl(priv->base + EMAC_MODE);

	mode &= ~(EMAC_RXEN | EMAC_TXEN);
	writel(mode, priv->base + EMAC_MODE);
	writel(EMAC_INT_ALL, priv->base + EMAC_INT_MASK);
	writel(EMAC_INT_ALL, priv->base + EMAC_INT_SOURCE);
}

static int bflb_emac_tx_reclaim(struct bflb_emac *priv, int limit)
{
	struct net_device *ndev = priv->ndev;
	int work = 0;

	while (work < limit && priv->tx_cons != priv->tx_prod) {
		u16 slot = priv->tx_cons % EMAC_TX_BD;
		void __iomem *bd = bflb_emac_bd(priv, slot);
		u32 stat = readl(bd);

		if (stat & EMAC_BD_TX_RD) {
			/* ethoc race: ack then re-check */
			writel(EMAC_INT_MASK_TX, priv->base + EMAC_INT_SOURCE);
			stat = readl(bd);
			if (stat & EMAC_BD_TX_RD)
				break;
		}

		if (stat & EMAC_BD_TX_ERR) {
			ndev->stats.tx_errors++;
			if (stat & BIT(1))
				ndev->stats.tx_fifo_errors++;
			if (stat & BIT(2))
				ndev->stats.collisions++;
		} else {
			ndev->stats.tx_packets++;
			ndev->stats.tx_bytes += stat >> 16;
		}

		priv->tx_cons++;
		work++;
	}

	if (work && netif_queue_stopped(ndev) &&
	    (u16)(priv->tx_prod - priv->tx_cons) < (EMAC_TX_BD / 2))
		netif_wake_queue(ndev);

	return work;
}

static int bflb_emac_rx(struct bflb_emac *priv, int budget)
{
	struct net_device *ndev = priv->ndev;
	int work = 0;

	while (work < budget) {
		int index = EMAC_TX_BD + priv->rx_slot;
		void __iomem *bd = bflb_emac_bd(priv, index);
		void __iomem *buf = priv->rx_cpu + priv->rx_slot * EMAC_PKT;
		u32 stat = readl(bd);
		u32 len, recycle;

		if (stat & EMAC_BD_RX_E) {
			writel(EMAC_INT_MASK_RX, priv->base + EMAC_INT_SOURCE);
			stat = readl(bd);
			if (stat & EMAC_BD_RX_E)
				break;
		}

		len = stat >> 16;
		if (len >= ETH_FCS_LEN)
			len -= ETH_FCS_LEN;

		if (stat & EMAC_BD_RX_MISS)
			ndev->stats.rx_missed_errors++;
		if (stat & EMAC_BD_RX_DN)
			ndev->stats.rx_frame_errors++;

		if ((stat & EMAC_BD_RX_DROP) || len < ETH_HLEN || len > EMAC_PKT) {
			ndev->stats.rx_errors++;
			if (stat & EMAC_BD_RX_CRC)
				ndev->stats.rx_crc_errors++;
			if (stat & EMAC_BD_RX_OR)
				ndev->stats.rx_over_errors++;
			if (stat & (EMAC_BD_RX_SF | EMAC_BD_RX_TL))
				ndev->stats.rx_length_errors++;
		} else {
			struct sk_buff *skb = napi_alloc_skb(&priv->napi,
							    len + NET_IP_ALIGN);

			if (!skb) {
				ndev->stats.rx_dropped++;
			} else {
				skb_reserve(skb, NET_IP_ALIGN);
				memcpy_fromio(skb_put(skb, len), buf, len);
				skb->protocol = eth_type_trans(skb, ndev);
				napi_gro_receive(&priv->napi, skb);
				ndev->stats.rx_packets++;
				ndev->stats.rx_bytes += len;
			}
		}

		recycle = (EMAC_PKT << 16) | EMAC_BD_RX_E |
			  bflb_emac_bd_irq_bit(priv->rx_slot, EMAC_RX_BD - 1);
		if (priv->rx_slot == EMAC_RX_BD - 1)
			recycle |= EMAC_BD_WRAP;
		writel(recycle, bd);
		priv->rx_slot = (priv->rx_slot + 1) % EMAC_RX_BD;
		work++;
	}

	return work;
}

static bool bflb_emac_pending(struct bflb_emac *priv)
{
	void __iomem *rxbd = bflb_emac_bd(priv, EMAC_TX_BD + priv->rx_slot);
	u16 pending_tx = priv->tx_prod - priv->tx_cons;

	if (!(readl(rxbd) & EMAC_BD_RX_E))
		return true;
	if (pending_tx) {
		u16 slot = priv->tx_cons % EMAC_TX_BD;

		if (!(readl(bflb_emac_bd(priv, slot)) & EMAC_BD_TX_RD))
			return true;
	}
	return false;
}

static int bflb_emac_poll(struct napi_struct *napi, int budget)
{
	struct bflb_emac *priv = container_of(napi, struct bflb_emac, napi);
	int rx_done, tx_done;

	rx_done = bflb_emac_rx(priv, budget);
	tx_done = bflb_emac_tx_reclaim(priv, budget);

	if (rx_done < budget && tx_done < budget &&
	    napi_complete_done(napi, rx_done)) {
		bflb_emac_unmask_napi(priv);
		/* Level m0ic: work that arrived while masked must reschedule. */
		if (bflb_emac_pending(priv) && napi_schedule_prep(napi)) {
			bflb_emac_mask_napi(priv);
			__napi_schedule(napi);
		}
	}

	return rx_done;
}

static irqreturn_t bflb_emac_irq(int irq, void *data)
{
	struct bflb_emac *priv = data;
	u32 mask = readl(priv->base + EMAC_INT_MASK);
	u32 src = readl(priv->base + EMAC_INT_SOURCE);

	/* Drop masked bits; still W1C anything pending so the level line falls. */
	writel(src, priv->base + EMAC_INT_SOURCE);
	src &= ~mask;

	if (!src)
		return IRQ_NONE;

	if (src & EMAC_INT_BUSY)
		priv->ndev->stats.rx_fifo_errors++;

	if (src & EMAC_INT_MASK_NAPI) {
		if (napi_schedule_prep(&priv->napi)) {
			bflb_emac_mask_napi(priv);
			__napi_schedule(&priv->napi);
		}
	}

	return IRQ_HANDLED;
}

static void bflb_emac_phy_reset(struct bflb_emac *priv)
{
	gpiod_set_value_cansleep(priv->rst, 1);
	msleep(EMAC_RST_ASSERT_MS);
	gpiod_set_value_cansleep(priv->rst, 0);
	msleep(EMAC_RST_RELEASE_MS);
}

static int bflb_emac_open(struct net_device *ndev)
{
	struct bflb_emac *priv = netdev_priv(ndev);
	int ret;

	bflb_emac_phy_reset(priv);
	bflb_emac_hw_setup(priv);
	/* Quiesce before unmask: m0ic is level-triggered. */
	writel(EMAC_INT_ALL, priv->base + EMAC_INT_SOURCE);
	ret = request_irq(priv->irq, bflb_emac_irq, 0, ndev->name, priv);
	if (ret)
		return ret;

	priv->opened = true;
	napi_enable(&priv->napi);
	bflb_emac_hw_enable(priv);
	netif_carrier_on(ndev);
	netif_start_queue(ndev);
	return 0;
}

static int bflb_emac_stop(struct net_device *ndev)
{
	struct bflb_emac *priv = netdev_priv(ndev);

	netif_stop_queue(ndev);
	netif_carrier_off(ndev);
	napi_disable(&priv->napi);
	bflb_emac_hw_disable(priv);
	free_irq(priv->irq, priv);
	priv->opened = false;
	return 0;
}

static netdev_tx_t bflb_emac_start_xmit(struct sk_buff *skb,
					struct net_device *ndev)
{
	struct bflb_emac *priv = netdev_priv(ndev);
	u16 pending = priv->tx_prod - priv->tx_cons;
	u16 slot;
	void __iomem *bd;
	void __iomem *buf;
	u32 stat;

	if (skb->len > EMAC_PKT || skb->len < ETH_HLEN) {
		ndev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	if (pending >= EMAC_TX_BD) {
		netif_stop_queue(ndev);
		return NETDEV_TX_BUSY;
	}

	if (skb_linearize(skb)) {
		ndev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	slot = priv->tx_prod % EMAC_TX_BD;
	bd = bflb_emac_bd(priv, slot);
	buf = priv->tx_cpu + slot * EMAC_PKT;

	if (readl(bd) & EMAC_BD_TX_RD) {
		netif_stop_queue(ndev);
		return NETDEV_TX_BUSY;
	}

	memcpy_toio(buf, skb->data, skb->len);
	wmb();

	stat = EMAC_BD_TX_BASE | (skb->len << 16) |
	       bflb_emac_bd_irq_bit(slot, EMAC_TX_BD - 1);
	if (slot == EMAC_TX_BD - 1)
		stat |= EMAC_BD_WRAP;
	writel(stat, bd);

	priv->tx_prod++;
	dev_consume_skb_any(skb);

	if ((u16)(priv->tx_prod - priv->tx_cons) >= EMAC_TX_BD)
		netif_stop_queue(ndev);

	return NETDEV_TX_OK;
}

static void bflb_emac_set_rx_mode(struct net_device *ndev)
{
	struct bflb_emac *priv = netdev_priv(ndev);
	u32 mode;

	if (!priv->opened)
		return;

	mode = readl(priv->base + EMAC_MODE);
	mode &= ~(EMAC_PRO | EMAC_RXEN | EMAC_TXEN);
	mode |= bflb_emac_mode(ndev);
	if (netif_running(ndev))
		mode |= EMAC_RXEN | EMAC_TXEN;
	writel(mode, priv->base + EMAC_MODE);
}

static int bflb_emac_set_mac(struct net_device *ndev, void *p)
{
	struct bflb_emac *priv = netdev_priv(ndev);
	struct sockaddr *addr = p;

	if (!is_valid_ether_addr(addr->sa_data))
		return -EADDRNOTAVAIL;

	memcpy(ndev->dev_addr, addr->sa_data, ETH_ALEN);
	if (priv->opened)
		bflb_emac_write_mac(priv);
	return 0;
}

static int bflb_emac_get_link_ksettings(struct net_device *ndev,
					struct ethtool_link_ksettings *cmd)
{
	ethtool_link_ksettings_zero_link_mode(cmd, supported);
	ethtool_link_ksettings_add_link_mode(cmd, supported, 100baseT_Full);
	ethtool_link_ksettings_add_link_mode(cmd, supported, TP);
	ethtool_link_ksettings_add_link_mode(cmd, advertising, 100baseT_Full);
	ethtool_link_ksettings_add_link_mode(cmd, advertising, TP);
	cmd->base.speed = SPEED_100;
	cmd->base.duplex = DUPLEX_FULL;
	cmd->base.port = PORT_MII;
	cmd->base.autoneg = AUTONEG_DISABLE;
	return 0;
}

static const struct ethtool_ops bflb_emac_ethtool = {
	.get_link = ethtool_op_get_link,
	.get_link_ksettings = bflb_emac_get_link_ksettings,
};

static const struct net_device_ops bflb_emac_ops = {
	.ndo_open = bflb_emac_open,
	.ndo_stop = bflb_emac_stop,
	.ndo_start_xmit = bflb_emac_start_xmit,
	.ndo_set_rx_mode = bflb_emac_set_rx_mode,
	.ndo_set_mac_address = bflb_emac_set_mac,
	.ndo_validate_addr = eth_validate_addr,
};

static int bflb_emac_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct net_device *ndev;
	struct bflb_emac *priv;
	const void *mac;
	int ret;

	ndev = alloc_etherdev(sizeof(*priv));
	if (!ndev)
		return -ENOMEM;

	SET_NETDEV_DEV(ndev, dev);
	priv = netdev_priv(ndev);
	priv->ndev = ndev;
	priv->dev = dev;
	platform_set_drvdata(pdev, ndev);

	priv->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->base)) {
		ret = PTR_ERR(priv->base);
		goto err_free;
	}

	priv->glb = devm_ioremap(dev, GLB_PHYS, GLB_SIZE);
	if (!priv->glb) {
		ret = -ENOMEM;
		goto err_free;
	}

	priv->irq = platform_get_irq(pdev, 0);
	if (priv->irq < 0) {
		ret = priv->irq;
		goto err_free;
	}

	priv->rst = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(priv->rst)) {
		ret = PTR_ERR(priv->rst);
		if (ret != -EPROBE_DEFER)
			dev_err(dev, "PHY reset GPIO missing: %d\n", ret);
		goto err_free;
	}

	{
		struct device_node *mem_np;
		struct resource mem_res;

		mem_np = of_parse_phandle(dev->of_node, "memory-region", 0);
		if (!mem_np) {
			dev_err(dev, "missing memory-region (OCRAM pool)\n");
			ret = -ENODEV;
			goto err_free;
		}
		ret = of_address_to_resource(mem_np, 0, &mem_res);
		of_node_put(mem_np);
		if (ret) {
			dev_err(dev, "memory-region resource: %d\n", ret);
			goto err_free;
		}
		priv->pool_size = resource_size(&mem_res);
		if (priv->pool_size < EMAC_POOL_SIZE) {
			dev_err(dev, "OCRAM pool %zu < need %u\n",
				priv->pool_size, EMAC_POOL_SIZE);
			ret = -EINVAL;
			goto err_free;
		}
		priv->pool_dma = mem_res.start;
		/* Strict SO uncached: WC caused high RX error rates on C906. */
		priv->pool_cpu = devm_ioremap(dev, mem_res.start, priv->pool_size);
		if (!priv->pool_cpu) {
			ret = -ENOMEM;
			goto err_free;
		}
		priv->tx_cpu = priv->pool_cpu;
		priv->tx_dma = priv->pool_dma;
		priv->rx_cpu = priv->pool_cpu + EMAC_TX_BD * EMAC_PKT;
		priv->rx_dma = priv->pool_dma + EMAC_TX_BD * EMAC_PKT;
	}

	bflb_emac_clock(priv);
	bflb_emac_pins(priv);
	bflb_emac_hw_disable(priv);

	mac = of_get_mac_address(dev->of_node);
	if (!IS_ERR_OR_NULL(mac))
		memcpy(ndev->dev_addr, mac, ETH_ALEN);
	else
		eth_hw_addr_random(ndev);

	ndev->netdev_ops = &bflb_emac_ops;
	ndev->ethtool_ops = &bflb_emac_ethtool;
	ndev->irq = priv->irq;
	ndev->watchdog_timeo = HZ;
	netif_napi_add(ndev, &priv->napi, bflb_emac_poll, EMAC_NAPI_WEIGHT);

	ret = register_netdev(ndev);
	if (ret)
		goto err_napi;

	dev_info(dev,
		 "RMII RTL8201F opt v3 (napi-tx+rxfix+coal%d), OCRAM %#llx/%zu, %pM\n",
		 EMAC_IRQ_COAL, (unsigned long long)priv->pool_dma,
		 priv->pool_size, ndev->dev_addr);
	return 0;

err_napi:
	netif_napi_del(&priv->napi);
err_free:
	free_netdev(ndev);
	return ret;
}

static int bflb_emac_remove(struct platform_device *pdev)
{
	struct net_device *ndev = platform_get_drvdata(pdev);
	struct bflb_emac *priv = netdev_priv(ndev);

	unregister_netdev(ndev);
	netif_napi_del(&priv->napi);
	bflb_emac_hw_disable(priv);
	free_netdev(ndev);
	return 0;
}

static const struct of_device_id bflb_emac_of_match[] = {
	{ .compatible = "bflb,bl808-emac" },
	{ }
};
MODULE_DEVICE_TABLE(of, bflb_emac_of_match);

static struct platform_driver bflb_emac_driver = {
	.probe = bflb_emac_probe,
	.remove = bflb_emac_remove,
	.driver = {
		.name = "bflb-emac",
		.of_match_table = bflb_emac_of_match,
	},
};
module_platform_driver(bflb_emac_driver);

MODULE_DESCRIPTION("BL808 EMAC RMII driver (no MDIO)");
MODULE_LICENSE("GPL");
