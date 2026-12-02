#define pr_fmt(fmt) KBUILD_MODNAME ":%s: " fmt, __func__

#include <linux/ethtool.h>
#include <linux/netdevice.h>

#include <asm/unaligned.h>

#include "eth_mod.h"

void eth_rx_chans_write(struct net_device_priv* xndev, bool enable) {
	u32 ctrl = ioread32(xndev->regs + NIC_REG_RSS_CTRL) & ~RSS_CTRL_CHAN_MASK;
	u32 chan_mask = 0;

	for (int q = 0; enable && q < xndev->num_rx_queues; q++)
		chan_mask |= BIT(xndev->rx_chans[q]);
	iowrite32(ctrl | chan_mask << RSS_CTRL_CHAN_SHIFT, xndev->regs + NIC_REG_RSS_CTRL);
}

// The port's arbiter takes frames only from the H2C channels in this mask
void eth_tx_chans_write(struct net_device_priv* xndev, bool enable) {
	u32 chan_mask = 0;

	for (int q = 0; enable && q < xndev->num_tx_queues; q++)
		chan_mask |= BIT(xndev->tx_chans[q]);
	iowrite32(chan_mask, xndev->regs + NIC_REG_TX_CHAN);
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

	eth_rss_write(xndev);
	epdev->free_rx_chans |= released;

	if (xndev->num_rx_queues) {
		int set_rv = netif_set_real_num_rx_queues(xndev->net_dev, xndev->num_rx_queues);
		if (!rv)
			rv = set_rv;
	}
	return rv;
}

int eth_set_tx_queues(struct net_device_priv* xndev, int count) {
	struct eth_pci_dev* epdev = xndev->epdev;
	int rv = 0;

	while (xndev->num_tx_queues > count) {
		int q = --xndev->num_tx_queues;

		tx_ring_free(xndev->tx_rings[q]);
		xndev->tx_rings[q] = NULL;
		epdev->free_tx_chans |= BIT(xndev->tx_chans[q]);
	}

	while (xndev->num_tx_queues < count && epdev->free_tx_chans) {
		int q = xndev->num_tx_queues;

		xndev->tx_chans[q] = __ffs(epdev->free_tx_chans);
		rv = tx_ring_init(xndev, q);
		if (rv)
			break;
		epdev->free_tx_chans &= ~BIT(xndev->tx_chans[q]);
		xndev->num_tx_queues++;
	}
	if (!rv && xndev->num_tx_queues < count)
		rv = -ENOSPC;

	if (xndev->num_tx_queues) {
		int set_rv = netif_set_real_num_tx_queues(xndev->net_dev, xndev->num_tx_queues);
		if (!rv)
			rv = set_rv;
	}
	return rv;
}

static void eth_get_channels(struct net_device* net_dev, struct ethtool_channels* ch) {
	struct net_device_priv* xndev = netdev_priv(net_dev);
	struct eth_pci_dev* epdev = xndev->epdev;

	u32 free = min(hweight_long(epdev->free_rx_chans), hweight_long(epdev->free_tx_chans));
	ch->max_combined = xndev->num_rx_queues + free;
	ch->combined_count = xndev->num_rx_queues;
}

static int eth_set_channels(struct net_device* net_dev, struct ethtool_channels* ch) {
	struct net_device_priv* xndev = netdev_priv(net_dev);
	bool running = netif_running(net_dev);

	if (ch->combined_count == xndev->num_rx_queues && ch->combined_count == xndev->num_tx_queues)
		return 0;

	if (running)
		eth_close(net_dev);

	int rv = eth_set_rx_queues(xndev, ch->combined_count);
	if (!rv)
		rv = eth_set_tx_queues(xndev, ch->combined_count);
	if (running) {
		int open_rv = eth_open(net_dev);
		if (!rv)
			rv = open_rv;
	}
	return rv;
}

// Both specs start with the addrs and ports in the order the hw keys on, then tos or tclass
static size_t eth_spec_tuple_len(bool ip_v6) {
	return ip_v6 ? offsetof(struct ethtool_tcpip6_spec, tclass) : offsetof(struct ethtool_tcpip4_spec, tos);
}

// The hw matches exactly, so every addr and port must be given in full
static int eth_flow_from_spec(const struct ethtool_rx_flow_spec* fs, struct eth_flow* flow) {
	switch (fs->flow_type) {
	case TCP_V4_FLOW:
	case UDP_V4_FLOW:
		if (fs->m_u.tcp_ip4_spec.tos)
			return -EOPNOTSUPP;
		break;
	case TCP_V6_FLOW:
	case UDP_V6_FLOW:
		if (fs->m_u.tcp_ip6_spec.tclass)
			return -EOPNOTSUPP;
		flow->ip_v6 = true;
		break;
	default:
		return -EOPNOTSUPP;
	}

	size_t len = eth_spec_tuple_len(flow->ip_v6);
	if (memchr_inv(&fs->m_u, 0xff, len))
		return -EOPNOTSUPP;

	memcpy(flow->addr_ports, &fs->h_u, len);
	flow->l4_proto = fs->flow_type == TCP_V4_FLOW || fs->flow_type == TCP_V6_FLOW ? IPPROTO_TCP : IPPROTO_UDP;
	return 0;
}

static void eth_flow_to_spec(const struct eth_flow* flow, struct ethtool_rx_flow_spec* fs) {
	size_t len = eth_spec_tuple_len(flow->ip_v6);
	bool tcp = flow->l4_proto == IPPROTO_TCP;

	if (flow->ip_v6)
		fs->flow_type = tcp ? TCP_V6_FLOW : UDP_V6_FLOW;
	else
		fs->flow_type = tcp ? TCP_V4_FLOW : UDP_V4_FLOW;

	memset(&fs->h_u, 0, sizeof(fs->h_u));
	memset(&fs->m_u, 0, sizeof(fs->m_u));
	memcpy(&fs->h_u, flow->addr_ports, len);
	memset(&fs->m_u, 0xff, len);
	fs->ring_cookie = flow->rxq;
}

// The slot is the hash of the flow, so a rule only takes the location the hw would look in
static int eth_flow_rule_add(struct net_device_priv* xndev, struct ethtool_rx_flow_spec* fs) {
	struct eth_flow flow = {.valid = true, .manual = true};
	u64 ring = ethtool_get_flow_spec_ring(fs->ring_cookie);

	if (!(xndev->net_dev->features & NETIF_F_NTUPLE))
		return -EOPNOTSUPP;
	if (fs->ring_cookie == RX_CLS_FLOW_DISC || ethtool_get_flow_spec_ring_vf(fs->ring_cookie) ||
	    ring >= xndev->num_rx_queues)
		return -EINVAL;

	int rv = eth_flow_from_spec(fs, &flow);
	if (rv)
		return rv;

	flow.rxq = ring;
	u8 idx = eth_flow_idx(&flow);
	if (!(fs->location & RX_CLS_LOC_SPECIAL) && fs->location != idx)
		return -EINVAL;

	struct eth_flow* slot = &xndev->flows[idx];

	spin_lock_bh(&xndev->flow_lock);
	if (slot->manual && !eth_flow_same_key(slot, &flow))
		rv = -EBUSY;
	else
		rv = eth_flow_write(xndev, idx, &flow);
	if (!rv)
		*slot = flow;
	spin_unlock_bh(&xndev->flow_lock);

	fs->location = idx;
	return rv;
}

static int eth_flow_rule_del(struct net_device_priv* xndev, u32 loc) {
	int rv = -ENOENT;

	if (loc >= NIC_FLOW_ENTRIES)
		return -EINVAL;

	struct eth_flow* slot = &xndev->flows[loc];

	spin_lock_bh(&xndev->flow_lock);
	if (slot->manual) {
		slot->valid = false;
		rv = eth_flow_write(xndev, loc, slot);
		memset(slot, 0, sizeof(*slot));
	}
	spin_unlock_bh(&xndev->flow_lock);
	return rv;
}

static int eth_flow_rule_get(struct net_device_priv* xndev, struct ethtool_rx_flow_spec* fs) {
	int rv = -ENOENT;

	if (fs->location >= NIC_FLOW_ENTRIES)
		return -EINVAL;

	spin_lock_bh(&xndev->flow_lock);
	if (xndev->flows[fs->location].manual) {
		eth_flow_to_spec(&xndev->flows[fs->location], fs);
		rv = 0;
	}
	spin_unlock_bh(&xndev->flow_lock);
	return rv;
}

static int eth_flow_rule_list(struct net_device_priv* xndev, struct ethtool_rxnfc* info, u32* rule_locs) {
	u32 count = 0;
	int rv = 0;

	spin_lock_bh(&xndev->flow_lock);
	for (int idx = 0; idx < NIC_FLOW_ENTRIES; idx++) {
		if (!xndev->flows[idx].manual)
			continue;
		if (rule_locs && count == info->rule_cnt) {
			rv = -EMSGSIZE;
			break;
		}
		if (rule_locs)
			rule_locs[count] = idx;
		count++;
	}
	spin_unlock_bh(&xndev->flow_lock);

	info->rule_cnt = count;
	info->data = rule_locs ? NIC_FLOW_ENTRIES : NIC_FLOW_ENTRIES | RX_CLS_LOC_SPECIAL;
	return rv;
}

static int eth_get_rxnfc(struct net_device* net_dev, struct ethtool_rxnfc* info, u32* rule_locs) {
	struct net_device_priv* xndev = netdev_priv(net_dev);

	switch (info->cmd) {
	case ETHTOOL_GRXRINGS:
		info->data = xndev->num_rx_queues;
		return 0;
	case ETHTOOL_GRXCLSRLCNT:
		return eth_flow_rule_list(xndev, info, NULL);
	case ETHTOOL_GRXCLSRLALL:
		return eth_flow_rule_list(xndev, info, rule_locs);
	case ETHTOOL_GRXCLSRULE:
		return eth_flow_rule_get(xndev, &info->fs);
	default:
		return -EOPNOTSUPP;
	}
}

static int eth_set_rxnfc(struct net_device* net_dev, struct ethtool_rxnfc* info) {
	struct net_device_priv* xndev = netdev_priv(net_dev);

	switch (info->cmd) {
	case ETHTOOL_SRXCLSRLINS:
		return eth_flow_rule_add(xndev, &info->fs);
	case ETHTOOL_SRXCLSRLDEL:
		return eth_flow_rule_del(xndev, info->fs.location);
	default:
		return -EOPNOTSUPP;
	}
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

static void eth_get_pauseparam(struct net_device* net_dev, struct ethtool_pauseparam* pause) {
	struct net_device_priv* xndev = netdev_priv(net_dev);

	u32 ctrl = ioread32(xndev->regs + NIC_REG_PAUSE);
	pause->autoneg = AUTONEG_DISABLE;
	pause->rx_pause = !!(ctrl & NIC_PAUSE_RX);
	pause->tx_pause = !!(ctrl & NIC_PAUSE_TX);
}

static int eth_set_pauseparam(struct net_device* net_dev, struct ethtool_pauseparam* pause) {
	struct net_device_priv* xndev = netdev_priv(net_dev);
	u32 ctrl = 0;

	if (pause->autoneg)
		return -EOPNOTSUPP;

	if (pause->rx_pause)
		ctrl |= NIC_PAUSE_RX;
	if (pause->tx_pause)
		ctrl |= NIC_PAUSE_TX;
	iowrite32(ctrl, xndev->regs + NIC_REG_PAUSE);
	return 0;
}

// The tx count is PAUSE frames the rx side asked the transmitter to send
static void eth_get_pause_stats(struct net_device* net_dev, struct ethtool_pause_stats* stats) {
	struct net_device_priv* xndev = netdev_priv(net_dev);

	stats->tx_pause_frames = ioread32(xndev->regs + NIC_REG_TX_PAUSE);
	stats->rx_pause_frames = ioread32(xndev->regs + NIC_REG_RX_PAUSE);
}

const struct ethtool_ops eth_ethtool_ops = {
	.get_link = ethtool_op_get_link,
	.get_pauseparam = eth_get_pauseparam,
	.set_pauseparam = eth_set_pauseparam,
	.get_pause_stats = eth_get_pause_stats,
	.get_channels = eth_get_channels,
	.set_channels = eth_set_channels,
	.get_rxnfc = eth_get_rxnfc,
	.set_rxnfc = eth_set_rxnfc,
	.get_rxfh_indir_size = eth_get_rxfh_indir_size,
	.get_rxfh_key_size = eth_get_rxfh_key_size,
	.get_rxfh = eth_get_rxfh,
	.set_rxfh = eth_set_rxfh,
};
