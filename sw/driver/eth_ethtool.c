#define pr_fmt(fmt) KBUILD_MODNAME ":%s: " fmt, __func__

#include <linux/ethtool.h>
#include <linux/netdevice.h>

#include <asm/unaligned.h>

#include "eth_mod.h"

// The mask is only set while the rings run, so a stopped port never starts a frame
void eth_rx_chans_write(struct net_device_priv* xndev, bool enable) {
	u32 ctrl = ioread32(xndev->regs + NIC_REG_RSS_CTRL) & ~RSS_CTRL_CHAN_MASK;
	u32 chan_mask = 0;

	for (int q = 0; enable && q < xndev->num_rx_queues; q++)
		chan_mask |= BIT(xndev->rx_chans[q]);
	iowrite32(ctrl | chan_mask << RSS_CTRL_CHAN_SHIFT, xndev->regs + NIC_REG_RSS_CTRL);
}

// The hw sends each frame to the C2H channel its RETA entry names, if this port owns it
static void eth_rss_write(struct net_device_priv* xndev) {
	if (!xndev->num_rx_queues)
		return;

	for (int w = 0; w < NIC_RETA_SIZE / NIC_RETA_PER_WORD; w++) {
		u32 word = 0;

		for (int i = 0; i < NIC_RETA_PER_WORD; i++) {
			u32 chan = xndev->rx_chans[xndev->reta[w * NIC_RETA_PER_WORD + i]];
			word |= chan << (i * NIC_RETA_ENTRY_BITS);
		}
		iowrite32(word, xndev->regs + NIC_REG_RETA + w * sizeof(u32));
	}

	for (int w = 0; w < NIC_RSS_KEY_LEN / sizeof(u32); w++) {
		u32 word = get_unaligned_be32(&xndev->rss_key[w * sizeof(u32)]);
		iowrite32(word, xndev->regs + NIC_REG_RSS_KEY + w * sizeof(u32));
	}
}

void eth_rss_init(struct net_device_priv* xndev) {
	eth_rx_chans_write(xndev, false);
	for (int w = 0; w < NIC_RSS_KEY_LEN / sizeof(u32); w++) {
		u32 word = ioread32(xndev->regs + NIC_REG_RSS_KEY + w * sizeof(u32));
		put_unaligned_be32(word, &xndev->rss_key[w * sizeof(u32)]);
	}
}

int eth_set_rx_queues(struct net_device_priv* xndev, int count) {
	struct eth_pci_dev* epdev = xndev->epdev;
	unsigned long released = 0;
	int rv = 0;

	while (xndev->num_rx_queues > count) {
		int q = --xndev->num_rx_queues;

		rx_ring_free(xndev->rx_rings[q]);
		xndev->rx_rings[q] = NULL;
		released |= BIT(xndev->rx_chans[q]);
	}

	while (xndev->num_rx_queues < count && epdev->free_rx_chans) {
		int q = xndev->num_rx_queues;

		xndev->rx_chans[q] = __ffs(epdev->free_rx_chans);
		rv = rx_ring_init(xndev, q);
		if (rv)
			break;
		epdev->free_rx_chans &= ~BIT(xndev->rx_chans[q]);
		xndev->num_rx_queues++;
	}
	if (!rv && xndev->num_rx_queues < count)
		rv = -ENOSPC;

	if (xndev->num_rx_queues && !netif_is_rxfh_configured(xndev->net_dev)) {
		for (int i = 0; i < NIC_RETA_SIZE; i++)
			xndev->reta[i] = ethtool_rxfh_indir_default(i, xndev->num_rx_queues);
	}

	// The mask is clear while the port is down, so released channels carry no frames from it
	eth_rss_write(xndev);
	epdev->free_rx_chans |= released;

	if (xndev->num_rx_queues) {
		int set_rv = netif_set_real_num_rx_queues(xndev->net_dev, xndev->num_rx_queues);
		if (!rv)
			rv = set_rv;
	}
	return rv;
}

static void eth_get_channels(struct net_device* net_dev, struct ethtool_channels* ch) {
	struct net_device_priv* xndev = netdev_priv(net_dev);

	ch->max_rx = xndev->num_rx_queues + hweight_long(xndev->epdev->free_rx_chans);
	ch->max_tx = 1;
	ch->rx_count = xndev->num_rx_queues;
	ch->tx_count = 1;
}

// RX buffers and IRQs belong to the rings, so a running interface is reopened
static int eth_set_channels(struct net_device* net_dev, struct ethtool_channels* ch) {
	struct net_device_priv* xndev = netdev_priv(net_dev);
	bool running = netif_running(net_dev);

	if (ch->rx_count == xndev->num_rx_queues)
		return 0;

	if (running)
		eth_close(net_dev);

	int rv = eth_set_rx_queues(xndev, ch->rx_count);
	if (running) {
		int open_rv = eth_open(net_dev);
		if (!rv)
			rv = open_rv;
	}
	return rv;
}

static int eth_get_rxnfc(struct net_device* net_dev, struct ethtool_rxnfc* info, u32* rule_locs) {
	struct net_device_priv* xndev = netdev_priv(net_dev);

	if (info->cmd != ETHTOOL_GRXRINGS)
		return -EOPNOTSUPP;

	info->data = xndev->num_rx_queues;
	return 0;
}

static u32 eth_get_rxfh_indir_size(struct net_device* net_dev) {
	return NIC_RETA_SIZE;
}

static u32 eth_get_rxfh_key_size(struct net_device* net_dev) {
	return NIC_RSS_KEY_LEN;
}

static int eth_get_rxfh(struct net_device* net_dev, struct ethtool_rxfh_param* rxfh) {
	struct net_device_priv* xndev = netdev_priv(net_dev);

	rxfh->hfunc = ETH_RSS_HASH_TOP;
	if (rxfh->indir)
		memcpy(rxfh->indir, xndev->reta, sizeof(xndev->reta));
	if (rxfh->key)
		memcpy(rxfh->key, xndev->rss_key, sizeof(xndev->rss_key));
	return 0;
}

static int eth_set_rxfh(struct net_device* net_dev, struct ethtool_rxfh_param* rxfh, struct netlink_ext_ack* extack) {
	struct net_device_priv* xndev = netdev_priv(net_dev);

	if (rxfh->hfunc != ETH_RSS_HASH_NO_CHANGE && rxfh->hfunc != ETH_RSS_HASH_TOP)
		return -EOPNOTSUPP;

	if (rxfh->indir)
		memcpy(xndev->reta, rxfh->indir, sizeof(xndev->reta));
	if (rxfh->key)
		memcpy(xndev->rss_key, rxfh->key, sizeof(xndev->rss_key));
	eth_rss_write(xndev);
	return 0;
}

const struct ethtool_ops eth_ethtool_ops = {
	.get_link = ethtool_op_get_link,
	.get_channels = eth_get_channels,
	.set_channels = eth_set_channels,
	.get_rxnfc = eth_get_rxnfc,
	.get_rxfh_indir_size = eth_get_rxfh_indir_size,
	.get_rxfh_key_size = eth_get_rxfh_key_size,
	.get_rxfh = eth_get_rxfh,
	.set_rxfh = eth_set_rxfh,
};
