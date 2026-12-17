/*
 *  Copyright (C) Bouffalo Lab 2016-2023
 *  SPDX-License-Identifier: GPL-2.0-only
 */
#include <linux/kernel.h>
#include <linux/version.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/workqueue.h>
#include <linux/skbuff.h>
#include <linux/timer.h>
#include <linux/of.h>
#include <linux/mod_devicetable.h>
#include <linux/platform_device.h>
#include <linux/debugfs.h>
//#include <linux/firmware/bflb-m0-fw.h>

#include "asm-generic/io.h"
#include "main.h"
#include "bl_xram_eth.h"
#include "xram_msg_handlers.h"
#include "ctl_port.h"

static void bl_reset_txrx(struct bl_eth_device *dev);
static int bl_eth_open(struct net_device *net)
{
    int retval = 0;
    struct bl_xram_netdev_priv *priv = netdev_priv(net);
    struct bl_eth_device *dev = priv->dev;
    (void)dev;
    printk("bl_eth_open\n");
    bl_reset_txrx(dev);
    netif_carrier_on(net);
    netif_wake_queue(net);
    return retval;
}

static int bl_eth_close(struct net_device *net)
{
    netif_carrier_off(net);
    netif_stop_queue(net);
    printk("bl_eth_close\n");
    return 0;
}

static int bl_queue_skb(struct sk_buff *skb, struct bl_eth_device *dev, size_t idx)
{
    struct bl_skb_info *info = (struct bl_skb_info *)skb->cb;
    struct rtnl_link_stats64 *stats;

    info->type = BL_SKB_ETH_FRAME;
    if (idx == BL_AP_IFACE_IDX) {
        info->iface = BL_SKB_AP;
        stats = &dev->stats[BL_AP_IFACE_IDX];
    } else {
        info->iface = BL_SKB_STA;
        stats = &dev->stats[BL_STA_IFACE_IDX];
    }
    skb_queue_tail(&dev->tx_sk_list, skb);
    stats->tx_packets++;
    stats->tx_bytes += skb->len;

    if (skb_queue_len(&dev->tx_sk_list) > BL_NDEV_FLOW_CTRL_STOP) {
        dev->status |= BL_TXQ_NDEV_FLOW_CTRL;
        netif_stop_queue(dev->net[idx]);
    }

    return 0;
}

static int bl_eth_xmit(struct sk_buff *skb, struct net_device *net)
{
    struct bl_xram_netdev_priv *priv = netdev_priv(net);
    struct bl_eth_device *dev = priv->dev;
    size_t idx = priv->idx;

    //printk("bl_eth_xmit\n");
    skb_tx_timestamp(skb);
    bl_queue_skb(skb, dev, idx);

    queue_work(dev->workqueue, &dev->main_work);

    return NETDEV_TX_OK;
}

static void bl_eth_tx_timeout(struct net_device *net
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 6, 0)
        , unsigned int txqueue
#endif
)
{
    struct bl_xram_netdev_priv *priv = netdev_priv(net);
    struct bl_eth_device *dev = priv->dev;

    dev->stats[priv->idx].tx_errors++;
}

static
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 11, 0)
struct rtnl_link_stats64 *
#else
void
#endif
bl_get_stats64(struct net_device *net, struct rtnl_link_stats64 *stats)
{
    struct bl_xram_netdev_priv *priv = netdev_priv(net);
    struct bl_eth_device *dev = priv->dev;

    memcpy(stats, &dev->stats[priv->idx], sizeof(*stats));
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 11, 0)
    return stats;
#endif
}

static const struct net_device_ops bl_eth_netdev_ops = {
    .ndo_open = bl_eth_open,
    .ndo_stop = bl_eth_close,
    .ndo_start_xmit = bl_eth_xmit,
    .ndo_tx_timeout = bl_eth_tx_timeout,
    .ndo_get_stats64 = bl_get_stats64,
};

static void bl_rx_data_process(struct bl_eth_device *dev)
{
    struct sk_buff *skb;

    while ((skb = skb_dequeue(&dev->rx_sk_list))) {
        bl_handle_rx_data(dev, skb);
    }
}

#define BL_GET_RING_HEAD(ring) readl((ring)->read)
#define BL_GET_RING_TAIL(ring) readl((ring)->write)
#define BL_GET_RING_BUF_SIZE(ring) ((ring)->buffer_size)
#define BL_SET_RING_HEAD(ring, pos) writel((pos), (ring)->read)
#define BL_SET_RING_TAIL(ring, pos) writel((pos), (ring)->write)

static inline ssize_t ring_used_size(struct xram_ring_info *ring)
{
    size_t head, tail, tlen;
    head = BL_GET_RING_HEAD(ring);
    tail = BL_GET_RING_TAIL(ring);
    tlen = BL_GET_RING_BUF_SIZE(ring);
    if (head >= tlen || tail >= tlen) {
        return -1;
    }
    return (tail - head + tlen) % tlen;
}

static inline ssize_t ring_free_size(struct xram_ring_info *ring)
{
    ssize_t used_size = ring_used_size(ring);
    if (used_size < 0) {
        return -1;
    }
    return BL_GET_RING_BUF_SIZE(ring) - used_size - 1;
}

// Write to ring buffer assuming there is enough free room
static void ring_write(struct bl_eth_device *dev, const u8 *buf, size_t len)
{
    struct xram_ring_info *ring = &dev->tx_ring;
    u32 buf_sz;
    size_t len1 = len, len2 = 0;
    u16 pos, new_pos;

    pos = BL_GET_RING_TAIL(ring);
    buf_sz = BL_GET_RING_BUF_SIZE(ring);
    new_pos = (pos + len) % buf_sz;
    if (new_pos < pos) {
        len1 = buf_sz - pos;
        len2 = len - len1;
    }
    memcpy_toio(ring->buffer + pos, buf, len1);
    memcpy_toio(ring->buffer, buf + len1, len2);
    BL_SET_RING_TAIL(ring, new_pos);
    BL_NOTIFY_NET_EVENT(dev, EVENT_WRITE);
}

// Read from ring buffer assuming there is enough used room
static void ring_read(struct bl_eth_device *dev, u8 *buf, size_t len)
{
    struct xram_ring_info *ring = &dev->rx_ring;
    u32 buf_sz;
    size_t len1 = len, len2 = 0;
    u16 pos, new_pos;

    pos = BL_GET_RING_HEAD(ring);
    buf_sz = BL_GET_RING_BUF_SIZE(ring);
    new_pos = (pos + len) % buf_sz;
    if (new_pos < pos) {
        len1 = buf_sz - pos;
        len2 = len - len1;
    }
    memcpy_fromio(buf, ring->buffer + pos, len1);
    memcpy_fromio(buf + len1, ring->buffer, len2);
    BL_SET_RING_HEAD(ring, new_pos);
    BL_NOTIFY_NET_EVENT(dev, EVENT_READ);
}

static void bl_reset_txrx(struct bl_eth_device *dev)
{
    struct bl_xram_txrx_desc *desc[2] = {&dev->tx_desc, &dev->rx_desc};
    size_t i;

    BL_SET_RING_HEAD(&dev->tx_ring, 0);
    BL_SET_RING_TAIL(&dev->tx_ring, 0);

    for (i = 0; i < 2; ++i) {
        struct bl_xram_txrx_desc *d = desc[i];
        if (d->cur_skb) {
            dev_kfree_skb_any(d->cur_skb);
            d->cur_skb = NULL;
        }

        d->processed = 0;
        d->left = 0;
        d->have_hdr = false;
    }

    dev->reset = true;
}

static void bl_submit_get_mac_cmd(struct bl_eth_device *dev)
{
    rnm_base_msg_t msg;

    if (dev->mac_set) {
        return;
    }
    bl_build_simple_cmd_msg(&msg, BF1B_CMD_GET_MAC_ADDR);
    bl_push_host2device_msg((uint8_t *)&msg, sizeof(msg));
}

static void xram_net_info_cvt(struct bl_eth_device *dev, const xram_net_data_hdr_t *hdr, struct bl_skb_info *info)
{
    size_t f_idx = BL_XRAM_DBG_STATS_RX;
    if (XRAM_NET_DATA_TYPE_MAJOR(hdr) == XRAM_NET_MSG_TYPE_COMMAND) {
        info->type = BL_SKB_CMD;
        dev->dbg_stats.xram_cmd_pkts[f_idx]++;
        dev->dbg_stats.xram_cmd_bytes[f_idx] += hdr->len;
    } else {
        info->type = BL_SKB_ETH_FRAME;
        if (hdr->flag & XRAM_NET_DATA_FLAG_AP_FRAME) {
            info->iface = BL_SKB_AP;
            dev->dbg_stats.xram_eth_pkts[f_idx][BL_XRAM_DBG_STATS_AP]++;
            dev->dbg_stats.xram_eth_bytes[f_idx][BL_XRAM_DBG_STATS_AP] += hdr->len;
        } else {
            //printk("sta skb\n"); 
	    info->iface = BL_SKB_STA;
            dev->dbg_stats.xram_eth_pkts[f_idx][BL_XRAM_DBG_STATS_STA]++;
            dev->dbg_stats.xram_eth_bytes[f_idx][BL_XRAM_DBG_STATS_STA] += hdr->len;
        }
    }
}

static void bl_psram_advance_e2l_cons(struct bl_eth_device *dev)
{
    u32 prod, cons;

    if (!dev->psram_meta)
        return;
    /*
     * Always advance after a PSRAM frame was taken from the XRAM ring.
     * Do NOT skip when prod==cons: that race (desc visible before prod++)
     * caused a permanent +1 slot offset desync under RTSP load.
     * Only snap back if cons somehow ran ahead of prod.
     */
    prod = readl(&dev->psram_meta->e2l_prod.v);
    cons = readl(&dev->psram_meta->e2l_cons.v);
    if ((s32)(prod - cons) < 0) {
        pr_warn_ratelimited("e2l_cons snap-back prod=%u cons=%u\n", prod, cons);
        writel(prod, &dev->psram_meta->e2l_cons.v);
        return;
    }
    writel(cons + 1, &dev->psram_meta->e2l_cons.v);
}

/* After OTA halt / boot race the 4KB XRAM ring can be mid-frame; drop junk and
 * snap e2l_cons=prod so E907 can TX again (otherwise cons stuck → slots full). */
static void bl_xram_rx_resync(struct bl_eth_device *dev)
{
    struct xram_ring_info *ring = &dev->rx_ring;
    u8 dump[64];
    ssize_t n;

    while ((n = ring_used_size(ring)) > 0) {
        if (n > (ssize_t)sizeof(dump))
            n = sizeof(dump);
        ring_read(dev, dump, (size_t)n);
    }
    if (dev->psram_meta) {
        u32 prod = readl(&dev->psram_meta->e2l_prod.v);

        writel(prod, &dev->psram_meta->e2l_cons.v);
    }
    dev->rx_desc.cur_skb = NULL;
    dev->rx_desc.processed = 0;
    dev->rx_desc.left = 0;
    dev->rx_desc.have_hdr = false;
}

static int bl_psram_alloc_l2e_slot(struct bl_eth_device *dev, u32 *offset_out)
{
    u32 prod, cons, offset;
    int retry;

    if (!dev->psram_meta || !dev->psram_pool)
        return -ENODEV;

    for (retry = 0; retry < 5; retry++) {
        int hs;
        prod = readl(&dev->psram_meta->l2e_prod.v);
        cons = readl(&dev->psram_meta->l2e_cons.v);
        hs = bl_net_psram_has_slot(prod, cons, BL_NET_PSRAM_SLOTS);
        if (hs < 0) {
            writel(prod, &dev->psram_meta->l2e_cons.v);
            continue;
        }
        if (hs > 0) {
            offset = bl_net_psram_slot_offset(BL_NET_PSRAM_L2E_OFF, prod);
            *offset_out = offset;
            return 0;
        }
        msleep(1);
    }
    return -EBUSY;
}

static void bl_psram_commit_l2e_slot(struct bl_eth_device *dev)
{
    u32 prod = readl(&dev->psram_meta->l2e_prod.v);
    writel(prod + 1, &dev->psram_meta->l2e_prod.v);
}

static void bl_read_progress(struct bl_eth_device *dev)
{
    struct bl_xram_txrx_desc *xfer = &dev->rx_desc;
    struct sk_buff *skb;
    ssize_t len;
    struct xram_ring_info *ring = &dev->rx_ring;

    if (!dev->reset) {
        return;
    }

    while (1) {
        len = ring_used_size(ring);
        if (len < 0) {
            BUG();
            break;
        }
        if (len == 0) {
            break;
        }

        if (xfer->cur_skb) {
            u8 *buf = xfer->cur_skb->data + xfer->processed;
            if (len >= xfer->left) {
                ring_read(dev, buf, xfer->left);
                skb_queue_tail(&dev->rx_sk_list, xfer->cur_skb);
                xfer->cur_skb = NULL;
                xfer->processed = 0;
                xfer->left = 0;
            } else {
                ring_read(dev, buf, len);
                xfer->processed += len;
                xfer->left -= len;
            }
        } else {
            xram_net_data_hdr_t hdr;
            struct bl_skb_info *info;
            u32 offset = 0;

            if (xfer->have_hdr) {
                memcpy(&hdr, xfer->pending_hdr, sizeof(hdr));
            } else {
                if (!(len >= XRAM_NET_DATA_HDR_LEN)) {
                    break;
                }
                ring_read(dev, (u8 *)&hdr, XRAM_NET_DATA_HDR_LEN);
                if (memcmp(&hdr.header, XRAM_NET_HEADER, 4)) {
                    pr_err_ratelimited("xram header magic wrong — flush+resync\n");
                    bl_xram_rx_resync(dev);
                    break;
                }
            }

            if (XRAM_NET_DATA_IS_PSRAM(hdr.flag)) {
                if (ring_used_size(ring) < (ssize_t)BL_NET_PSRAM_DESC_LEN) {
                    memcpy(xfer->pending_hdr, &hdr, sizeof(hdr));
                    xfer->have_hdr = true;
                    break;
                }
                xfer->have_hdr = false;
                if (!dev->psram_pool || hdr.len == 0 || hdr.len > BL_NET_PSRAM_SLOT_SIZE) {
                    pr_err("psram rx bad len %u\n", hdr.len);
                    break;
                }
                ring_read(dev, (u8 *)&offset, BL_NET_PSRAM_DESC_LEN);
                if (offset < BL_NET_PSRAM_E2L_OFF ||
                    offset + hdr.len > BL_NET_PSRAM_SIZE) {
                    pr_err("psram rx bad offset %u len %u\n", offset, hdr.len);
                    break;
                }
                skb = dev_alloc_skb(hdr.len);
                if (!skb) {
                    /* Header+offset already consumed — drop payload and advance cons */
                    bl_psram_advance_e2l_cons(dev);
                    continue;
                }
                skb_put(skb, hdr.len);
                memcpy_fromio(skb->data, dev->psram_pool + offset, hdr.len);
                bl_psram_advance_e2l_cons(dev);
                info = (struct bl_skb_info *)skb->cb;
                xram_net_info_cvt(dev, &hdr, info);
                skb_queue_tail(&dev->rx_sk_list, skb);
                continue;
            }

            xfer->have_hdr = false;
            skb = dev_alloc_skb(hdr.len);
            if (!skb) {
                break;
            }
            skb_put(skb, hdr.len);
            info = (struct bl_skb_info *)skb->cb;
            xram_net_info_cvt(dev, &hdr, info);
            xfer->cur_skb = skb;
            xfer->processed = 0;
            xfer->left = hdr.len;
        }
    }
}

static void bl_write_progress(struct bl_eth_device *dev)
{
    struct bl_xram_txrx_desc *xfer = &dev->tx_desc;
    struct sk_buff *skb;
    ssize_t len;
    struct xram_ring_info *ring = &dev->tx_ring;

    if (!dev->reset) {
	printk("!dev->reset\n");
        return;
    }

    //printk("xfer->cur_skb:%px empty:%d\n", xfer->cur_skb, skb_queue_empty(&dev->tx_sk_list));
    while (xfer->cur_skb || !skb_queue_empty(&dev->tx_sk_list)) {
        len = ring_free_size(ring);
	//printk("len:%ld\n", len);
        if (len < 0) {
            BUG();
            break;
        }
        if (len == 0) {
            break;
        }

        if (xfer->cur_skb) {
            const u8 *buf = xfer->cur_skb->data + xfer->processed;
            if (len >= xfer->left) {
                ring_write(dev, buf, xfer->left);
                dev_kfree_skb_any(xfer->cur_skb);
                xfer->cur_skb = NULL;
                xfer->processed = 0;
                xfer->left = 0;
            } else {
                ring_write(dev, buf, len);
                xfer->processed += len;
                xfer->left -= len;
            }
        } else {
            struct bl_skb_info *info;
            u32 need;

            skb = skb_dequeue(&dev->tx_sk_list);
            if (!skb) {
                break;
            }
            info = (struct bl_skb_info *)skb->cb;

            /* ETH frames: payload -> PSRAM, XRAM gets hdr + 4-byte offset */
            if (info->type == BL_SKB_ETH_FRAME && dev->psram_pool) {
                xram_net_data_hdr_t hdr;
                u32 offset = 0;
                u8 desc[XRAM_NET_DATA_HDR_LEN + BL_NET_PSRAM_DESC_LEN];

                if (skb->len == 0 || skb->len > BL_NET_PSRAM_SLOT_SIZE) {
                    dev_kfree_skb_any(skb);
                    continue;
                }
                if (bl_psram_alloc_l2e_slot(dev, &offset)) {
                    pr_info_ratelimited("D0 tx PSRAM slots full, drop %u\n", skb->len);
                    dev_kfree_skb_any(skb);
                    continue;
                }
                need = XRAM_NET_DATA_HDR_LEN + BL_NET_PSRAM_DESC_LEN;
#ifdef BUSY_DROP_PKT
                {
                    int retry_cnt = 0;
                    int buffer_ok = 0;

                    while (retry_cnt < 5) {
                        len = ring_free_size(ring);
                        if (len >= (ssize_t)need) {
                            buffer_ok = 1;
                            break;
                        }
                        retry_cnt++;
                        msleep(1);
                    }
                    if (!buffer_ok) {
                        printk("D0 tx desc need:%u remain:%ld\n", need, len);
                        dev_kfree_skb_any(skb);
                        continue;
                    }
                }
#else
                if (ring_free_size(ring) < (ssize_t)need) {
                    skb_queue_head(&dev->tx_sk_list, skb);
                    break;
                }
#endif
                memcpy_toio(dev->psram_pool + offset, skb->data, skb->len);
                /* Commit prod before XRAM notify (same race fix as E907 e2l path). */
                bl_psram_commit_l2e_slot(dev);
                memset(&hdr, 0, sizeof(hdr));
                memcpy(&hdr.header, XRAM_NET_HEADER, 4);
                hdr.len = skb->len;
                hdr.type = XRAM_NET_DATA_TYPE_MAKE(XRAM_NET_MSG_TYPE_FRAME, XRAM_NET_DEV_TYPE_WIFI);
                if (info->iface == BL_SKB_AP)
                    hdr.flag = XRAM_NET_DATA_FLAG_AP_FRAME;
                hdr.flag |= XRAM_NET_DATA_FLAG_PSRAM;
                memcpy(desc, &hdr, sizeof(hdr));
                memcpy(desc + sizeof(hdr), &offset, BL_NET_PSRAM_DESC_LEN);
                ring_write(dev, desc, need);
                {
                    size_t f_idx = BL_XRAM_DBG_STATS_TX;
                    size_t iface = (info->iface == BL_SKB_AP) ?
                                   BL_XRAM_DBG_STATS_AP : BL_XRAM_DBG_STATS_STA;
                    dev->dbg_stats.xram_eth_pkts[f_idx][iface]++;
                    dev->dbg_stats.xram_eth_bytes[f_idx][iface] += skb->len;
                }
                dev_kfree_skb_any(skb);
                continue;
            }

            if (bl_append_xram_hdr(dev, skb)) {
                dev_kfree_skb_any(skb);
                continue;
            }

#ifdef BUSY_DROP_PKT
            {
                int retry_cnt = 0;
                int buffer_ok = 0;

                while (retry_cnt < 5) {
                    len = ring_free_size(ring);
                    if (len < (skb->len)) {
                        retry_cnt++;
                        msleep(1);
                        continue;
                    }
                    buffer_ok = 1;
                    break;
                }
                if (!buffer_ok) {
                    printk("D0 tx req: %d remain:%ld\n", skb->len, len);
                    dev_kfree_skb_any(skb);
                    continue;
                }
            }
#endif
            xfer->cur_skb = skb;
            xfer->processed = 0;
            xfer->left = skb->len;
        }
    }

    if (unlikely(dev->status & BL_TXQ_NDEV_FLOW_CTRL) && skb_queue_len(&dev->tx_sk_list) < BL_NDEV_FLOW_CTRL_RESTART) {
        dev->status &= ~BL_TXQ_NDEV_FLOW_CTRL;
        netif_wake_queue(dev->net[0]);
        netif_wake_queue(dev->net[1]);
    }
}

static void bl_process_net_ring_events(struct bl_eth_device *dev, u8 events)
{
    if (events & EVENT_RESET_BIT) {
        bl_reset_txrx(dev);
        BL_NOTIFY_NET_EVENT(dev, EVENT_RESET);
        bl_submit_get_mac_cmd(dev);
    }

    bl_read_progress(dev);
    bl_write_progress(dev);
}

static void bl_main_wq_handler(struct work_struct *work)
{
    struct bl_eth_device *dev = container_of(work, struct bl_eth_device, main_work);
    int budget = 16;

    while (budget-- > 0) {
        u8 events;
        spin_lock_irq(&dev->net_ring_events_lock);
        events = dev->net_ring_events;
        dev->net_ring_events = 0;
        spin_unlock_irq(&dev->net_ring_events_lock);

        if (events == 0) {
            break;
        }

        bl_process_net_ring_events(dev, events);
    }

    bl_read_progress(dev);
    bl_write_progress(dev);

    bl_rx_data_process(dev);
}

static u32 bl_eth_ethtool_op_get_link(struct net_device *net)
{
    struct bl_xram_netdev_priv *priv = netdev_priv(net);
    struct bl_eth_device *dev = priv->dev;
    return netif_carrier_ok(dev->net[priv->idx]);
}

static const struct ethtool_ops ops = {
    .get_link = bl_eth_ethtool_op_get_link
};

static void free_netdevs(struct bl_eth_device *dev)
{
    int i;
    for (i = 0; i < 2; ++i) {
        if (dev->net[i]) {
            netif_carrier_off(dev->net[i]);
            netif_tx_stop_all_queues(dev->net[i]);
            unregister_netdev(dev->net[i]);
            free_netdev(dev->net[i]);
            dev->net[i] = NULL;
        }
    }
}

static struct net_device *init_netdev(struct bl_eth_device *dev, size_t idx)
{
    int ret;
    struct net_device *netdev = NULL;

    struct bl_xram_netdev_priv *priv;
    netdev = alloc_etherdev(sizeof(struct bl_xram_netdev_priv));
    if (!netdev) {
        goto err_alloc;
    }

    netdev->dev_addr[0] = 0x18;
    netdev->dev_addr[1] = 0xb9;
    netdev->dev_addr[2] = 0x05;
    netdev->dev_addr[3] = 0x88;
    netdev->dev_addr[4] = 0x88;
    netdev->dev_addr[5] = 0x88;
    //netdev->flags |= IFF_NOARP;
    //netdev->features |= NETIF_F_HW_CSUM;
    
    netdev->netdev_ops = &bl_eth_netdev_ops;
    netdev->watchdog_timeo = BL_ETH_TX_TIMEOUT;
    strcpy(netdev->name, "bleth%d");
    netdev->needed_headroom = BL_NEEDED_HEADROOM_LEN;
    netdev->ethtool_ops = &ops;

    priv = netdev_priv(netdev);
    priv->idx = idx;
    priv->dev = dev;

    if ((ret = register_netdev(netdev))) {
        goto err_register;
    }

    netif_carrier_off(netdev);
    netif_tx_stop_all_queues(netdev);

    printk("init_netdev %s\n", netdev->name);

    return netdev;

err_register:
    free_netdev(netdev);
    netdev = NULL;
err_alloc:
    return NULL;
}

static int init_netdevs(struct bl_eth_device *dev)
{
    int i;

    for (i = 0; i < 2; ++i) {
        struct net_device *netdev = init_netdev(dev, i);
        if (netdev) {
            dev->net[i] = netdev;
        } else {
            free_netdevs(dev);
            return -1;
        }
    }

    return 0;
}


#define IPC_ISR_MAX 32
typedef void (*irq_callback_t)(uint32_t, void *);
irq_callback_t ipc_isr_callbacks[IPC_ISR_MAX] = {0};
int ipc_isr_callback_num = 0;


int register_ipc_isr(irq_callback_t func)
{
    printk("ipc_isr_callback_num:%d\n", ipc_isr_callback_num);
    if(ipc_isr_callback_num >= IPC_ISR_MAX)
        return -1;
    ipc_isr_callbacks[ipc_isr_callback_num] = func;
    ipc_isr_callback_num++;
    return 0;
}

EXPORT_SYMBOL(register_ipc_isr);

int unregister_ipc_isr(irq_callback_t func)
{
    int i;
    for(i = 0; i < ipc_isr_callback_num; i++)
    {
            if(ipc_isr_callbacks[i] == func)
            {
                    break;
            }
    }
    ipc_isr_callback_num--;
    for(; i < ipc_isr_callback_num; i++)
    {
            ipc_isr_callbacks[i] = ipc_isr_callbacks[i+1];
    }
    return 0;
}
EXPORT_SYMBOL(unregister_ipc_isr);

static void xram_irq_handler(uint32_t val, void *para)
{
    u8 events;
    struct bl_eth_device *dev = para;
    events = BL_D0_NET_EVENT(val);
    if(!events)
	    return;
    //printk("ipc_irq_handler val:%x events:%x\n", val, events);

    spin_lock(&dev->net_ring_events_lock);
    dev->net_ring_events |= events;
    spin_unlock(&dev->net_ring_events_lock);

    queue_work(dev->workqueue, &dev->main_work);
}

static irqreturn_t ipc_irq_handler(int irq, void *dev_id)
{
    int i;
    u32 val;
    struct bl_eth_device *dev = dev_id;
    val = readl(&dev->ipc2_regs->cpu0_ipc_irsrr);
    for(i = 0; i < ipc_isr_callback_num; i++)
            ipc_isr_callbacks[i](val, dev);
    writel(val, &dev->ipc2_regs->cpu0_ipc_icr);
    return IRQ_HANDLED;
}

static void bl_ipc_deinit(struct bl_eth_device *dev)
{
    BL_MASK_IRQ(dev, BL_XRAM_RING_EVENT_MASK);

    if (dev->ipc0_regs) {
        iounmap(dev->ipc0_regs);
        dev->ipc0_regs = NULL;
    }
    if (dev->ipc2_regs) {
        iounmap(dev->ipc2_regs);
        dev->ipc2_regs = NULL;
    }
    if (dev->xram) {
        iounmap(dev->xram);
        dev->xram = NULL;
    }
    if (dev->psram_pool) {
        iounmap(dev->psram_pool);
        dev->psram_pool = NULL;
        dev->psram_meta = NULL;
    }
    if (dev->irq_requested) {
        free_irq(dev->irq, dev);
        dev->irq_requested = false;
    }
}

static int bl_ipc_init(struct bl_eth_device *dev)
{
    int ret;

    dev->net_ring_events = 0;
    spin_lock_init(&dev->net_ring_events_lock);
    if ((dev->ipc0_regs = ioremap(BL_IPC0_REG_ADDR, BL_IPC_REG_LEN)) == NULL) {
        goto err;
    }
    if ((dev->ipc2_regs = ioremap(BL_IPC2_REG_ADDR, BL_IPC_REG_LEN)) == NULL) {
        goto err;
    }
    if ((dev->xram = ioremap(BL_XRAM_ADDR, BL_XRAM_LEN)) == NULL) {
        goto err;
    }
    if ((dev->psram_pool = ioremap(BL_NET_PSRAM_BASE, BL_NET_PSRAM_SIZE)) == NULL) {
        pr_err("failed to map net PSRAM pool @0x%08x\n", BL_NET_PSRAM_BASE);
        goto err;
    }
    dev->psram_meta = (struct bl_net_psram_meta __iomem *)dev->psram_pool;
    /* E907 owns meta init. Never reset counters from Linux — that desyncs
     * with in-flight XRAM descriptors and makes cons run ahead of prod. */
    if (readl(&dev->psram_meta->magic.v) != BL_NET_PSRAM_MAGIC) {
        pr_warn("net PSRAM magic mismatch (got 0x%x), waiting for E907 init\n",
                readl(&dev->psram_meta->magic.v));
    }
    pr_info("net PSRAM payload pool @0x%08x size=%uKB slots/dir=%u prod=%u cons=%u\n",
            BL_NET_PSRAM_BASE, BL_NET_PSRAM_SIZE / 1024, BL_NET_PSRAM_SLOTS,
            readl(&dev->psram_meta->e2l_prod.v),
            readl(&dev->psram_meta->e2l_cons.v));

    dev->tx_ring.read = (u32 *)(dev->xram + BL_NET_RING_TX_READ_OFFSET);
    dev->tx_ring.write = (u32 *)(dev->xram + BL_NET_RING_TX_WRITE_OFFSET);
    dev->tx_ring.buffer = dev->xram + BL_NET_RING_TX_OFFSET;
    dev->tx_ring.buffer_size = BL_NET_RING_TX_BUF_SIZE;

    dev->rx_ring.read = (u32 *)(dev->xram + BL_NET_RING_RX_READ_OFFSET);
    dev->rx_ring.write = (u32 *)(dev->xram + BL_NET_RING_RX_WRITE_OFFSET);
    dev->rx_ring.buffer = dev->xram + BL_NET_RING_RX_OFFSET;
    dev->rx_ring.buffer_size = BL_NET_RING_RX_BUF_SIZE;

    printk("bl_ipc_init dev->irq:%d\n", dev->irq);
    bl_reset_txrx(dev);


    register_ipc_isr(xram_irq_handler);
    if ((ret = request_irq(dev->irq, ipc_irq_handler, IRQF_SHARED, BL_DRV_NAME, dev))) {
	printk("xram_net req irq err:%d\n", ret);
        goto err;
    } else {
        BL_UNMASK_IRQ(dev, -1u);
        dev->irq_requested = true;
    }


    return 0;

err:
    bl_ipc_deinit(dev);
    return -ENOMEM;
}


static int stats_info(struct seq_file *s, void *data)
{
    struct bl_eth_device *dev = s->private;
    struct xram_ring_info *ring = &dev->tx_ring;
    struct bl_xram_dbg_stats *stats = &dev->dbg_stats;
    int i;

    for (i = 0; i < 2; ++i) {
        const char *dir = i == BL_XRAM_DBG_STATS_TX ? "TX" : "RX";
        seq_printf(s, "%s cmds %llu, %llu bytes\n", dir,
                stats->xram_cmd_pkts[i],
                stats->xram_cmd_bytes[i]);

        seq_printf(s, "%s STA frames %llu, %llu bytes\n"
                "%s AP frames %llu, %llu bytes\n",
                dir,
                stats->xram_eth_pkts[i][BL_XRAM_DBG_STATS_STA],
                stats->xram_eth_bytes[i][BL_XRAM_DBG_STATS_STA],
                dir,
                stats->xram_eth_pkts[i][BL_XRAM_DBG_STATS_AP],
                stats->xram_eth_bytes[i][BL_XRAM_DBG_STATS_AP]);
        seq_printf(s, "\n");
    }

    seq_printf(s, "\n");

    seq_printf(s, "TX ring read ptr %u, write ptr %u, used %zd, free %zd\n",
            BL_GET_RING_HEAD(ring),
            BL_GET_RING_TAIL(ring),
            ring_used_size(ring),
            ring_free_size(ring));
    ring = &dev->rx_ring;
    seq_printf(s, "RX ring read ptr %u, write ptr %u, used %zd, free %zd\n",
            BL_GET_RING_HEAD(ring),
            BL_GET_RING_TAIL(ring),
            ring_used_size(ring),
            ring_free_size(ring));
    return 0;
}

static int stats_info_open(struct inode *inode, struct file *file)
{
    return single_open(file, stats_info, inode->i_private);
}

static struct file_operations stats_info_fops = {
    .owner = THIS_MODULE,
    .open = stats_info_open,
    .read = seq_read,
    .llseek = seq_lseek,
    .release = single_release,
};

static void bl_debugfs_init(struct bl_eth_device *dev)
{
    dev->debugfs_root = debugfs_create_dir(BL_DRV_NAME, NULL);
    if (!dev->debugfs_root)
        return;

    debugfs_create_file("stats_info", 0100, dev->debugfs_root, dev, &stats_info_fops);
}

static int bl_xram_eth_init(struct platform_device *pdev)
{
    int retval = -EINVAL;
    struct bl_eth_device *dev = NULL;

    //if (bflb_run_m0_fw(&pdev->dev, "bl808-m0-fh.bin", 0x53F00000)) {
    //    return -EINVAL;
    //}
    if (platform_get_irq(pdev, 0) < 0) {
        return -EINVAL;
    }
    if ((dev = kcalloc(1, sizeof(*dev), GFP_KERNEL)) == NULL) {
        return -ENOMEM;
    }

    dev->irq = platform_get_irq(pdev, 0);

    dev->workqueue = alloc_workqueue("BL_WORK_QUEUE", WQ_HIGHPRI | WQ_MEM_RECLAIM | WQ_UNBOUND, 1);
    if (!dev->workqueue) {
        retval = -ENOMEM;
        goto err_create_wkq;
    }
    INIT_WORK(&dev->main_work, bl_main_wq_handler);

    skb_queue_head_init(&dev->tx_sk_list);
    skb_queue_head_init(&dev->rx_sk_list);

    if ((retval = init_netdevs(dev))) {
        goto err_init_netdevs;
    }
    mutex_lock(&gl_dev.mutex);
    gl_dev.eth_dev = dev;
    mutex_unlock(&gl_dev.mutex);

    bl_debugfs_init(dev);

    if ((retval = bl_ipc_init(dev))) {
        goto err_ipc;
    }

    pr_info("BL eth attached\n");

    return 0;

err_ipc:
    free_netdevs(dev);
err_init_netdevs:
    destroy_workqueue(dev->workqueue);
err_create_wkq:
    kfree(dev);
    mutex_lock(&gl_dev.mutex);
    gl_dev.eth_dev = NULL;
    mutex_unlock(&gl_dev.mutex);

    return retval;
}

static int bl_xram_eth_deinit(struct platform_device *pdev)
{
    struct bl_eth_device *dev;

    mutex_lock(&gl_dev.mutex);
    dev = gl_dev.eth_dev;
    BL_MASK_IRQ(dev, BL_XRAM_RING_EVENT_MASK);

    //disable_irq(dev->irq);

    flush_workqueue(dev->workqueue);
    destroy_workqueue(dev->workqueue);

    free_netdevs(dev);

    if (dev->debugfs_root)
        debugfs_remove_recursive(dev->debugfs_root);

    bl_reset_txrx(dev);

    bl_ipc_deinit(dev);

    skb_queue_purge(&dev->tx_sk_list);
    skb_queue_purge(&dev->rx_sk_list);

    kfree(dev);
    gl_dev.eth_dev = NULL;
    mutex_unlock(&gl_dev.mutex);

    pr_info("BL eth disconnected\n");

    return 0;
}

#ifdef CONFIG_OF
static const struct of_device_id bflb_ipc_match[] = {
    { .compatible = "bflb-ipc,ipc0", }, //bflb-ipc,ipc0
    {},
};
MODULE_DEVICE_TABLE(of, bflb_ipc_match);
#endif

static struct platform_driver bflb_ipc_platform_driver = {
    .probe  = bl_xram_eth_init,
    .remove = bl_xram_eth_deinit,
    .driver = {
        .name = BL_DRV_NAME,
        .of_match_table = of_match_ptr(bflb_ipc_match),
    },
};

int bl_register_eth_drv(void)
{
    return platform_driver_register(&bflb_ipc_platform_driver);
}

void bl_unregister_eth_drv(void)
{
    platform_driver_unregister(&bflb_ipc_platform_driver);
}
