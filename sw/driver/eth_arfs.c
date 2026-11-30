#define pr_fmt(fmt) KBUILD_MODNAME ":%s: " fmt, __func__

#include <linux/cpu_rmap.h>
#include <linux/iopoll.h>
#include <linux/netdevice.h>
#include <net/flow_dissector.h>

#include <asm/unaligned.h>

#include "eth_mod.h"

#if !IS_ENABLED(CONFIG_RFS_ACCEL)
#error "eth_xdma needs CONFIG_RFS_ACCEL"
#endif

// The hw indexes its table with the XOR of the protocol and every tuple byte
static u8 eth_flow_idx(const struct eth_flow* flow) {
	u8 idx = flow->l4_proto;

	for (int i = 0; i < NIC_FLOW_TUPLE_LEN; i++)
		idx ^= flow->addr_ports[i];
	return idx;
}

static bool eth_flow_same_key(const struct eth_flow* a, const struct eth_flow* b) {
	return a->l4_proto == b->l4_proto && a->ip_v6 == b->ip_v6 &&
	       !memcmp(a->addr_ports, b->addr_ports, NIC_FLOW_TUPLE_LEN);
}

// Called with flow_lock held; the hw takes one command at a time
static int eth_flow_cmd(struct net_device_priv* xndev, u32 cmd, const struct eth_flow* flow) {
	u32 busy;

	int rv = readl_poll_timeout_atomic(xndev->regs + NIC_REG_FLOW_CMD, busy, !busy, 1, 100);
	if (rv)
		return rv;

	for (int w = 0; flow && w < NIC_FLOW_TUPLE_LEN / sizeof(u32); w++) {
		u32 word = get_unaligned_be32(&flow->addr_ports[w * sizeof(u32)]);
		iowrite32(word, xndev->regs + NIC_REG_FLOW_TUPLE + w * sizeof(u32));
	}
	iowrite32(cmd, xndev->regs + NIC_REG_FLOW_CMD);
	return 0;
}

static int eth_flow_write(struct net_device_priv* xndev, u8 idx, const struct eth_flow* flow) {
	u32 cmd = idx;

	if (!flow->valid)
		return eth_flow_cmd(xndev, cmd, NULL);

	cmd |= FLOW_CMD_VALID | (u32)flow->l4_proto << FLOW_CMD_PROTO_SHIFT |
	       (u32)xndev->rx_chans[flow->rxq] << FLOW_CMD_CHAN_SHIFT;
	if (flow->ip_v6)
		cmd |= FLOW_CMD_V6;
	return eth_flow_cmd(xndev, cmd, flow);
}

// Queue numbers change across close and ethtool -L, so every filter goes
void eth_flow_flush(struct net_device_priv* xndev) {
	spin_lock_bh(&xndev->flow_lock);
	if (eth_flow_cmd(xndev, FLOW_CMD_FLUSH, NULL))
		netdev_warn(xndev->net_dev, "flow table flush timed out\n");
	memset(xndev->flows, 0, sizeof(xndev->flows));
	spin_unlock_bh(&xndev->flow_lock);
}

void eth_flow_init(struct net_device_priv* xndev) {
	spin_lock_init(&xndev->flow_lock);
	eth_flow_flush(xndev);
}

static bool eth_flow_from_skb(const struct sk_buff* skb, struct eth_flow* flow) {
	u8* pos = flow->addr_ports;
	struct flow_keys keys;

	if (!skb_flow_dissect_flow_keys(skb, &keys, 0) || keys.control.flags & FLOW_DIS_IS_FRAGMENT)
		return false;
	if (keys.basic.ip_proto != IPPROTO_TCP && keys.basic.ip_proto != IPPROTO_UDP)
		return false;

	if (keys.control.addr_type == FLOW_DISSECTOR_KEY_IPV4_ADDRS) {
		memcpy(pos, &keys.addrs.v4addrs, sizeof(keys.addrs.v4addrs));
		pos += sizeof(keys.addrs.v4addrs);
	} else if (keys.control.addr_type == FLOW_DISSECTOR_KEY_IPV6_ADDRS) {
		memcpy(pos, &keys.addrs.v6addrs, sizeof(keys.addrs.v6addrs));
		pos += sizeof(keys.addrs.v6addrs);
		flow->ip_v6 = true;
	} else {
		return false;
	}

	memcpy(pos, &keys.ports.src, sizeof(keys.ports.src));
	memcpy(pos + sizeof(keys.ports.src), &keys.ports.dst, sizeof(keys.ports.dst));
	flow->l4_proto = keys.basic.ip_proto;
	return true;
}

// Returns the slot as the filter id; a flow that shares a slot replaces the old one
int eth_rx_flow_steer(struct net_device* net_dev, const struct sk_buff* skb, u16 rxq, u32 flow_id) {
	struct eth_flow flow = {.valid = true, .rxq = rxq, .flow_id = flow_id};
	struct net_device_priv* xndev = netdev_priv(net_dev);
	int rv = 0;

	if (rxq >= xndev->num_rx_queues || !eth_flow_from_skb(skb, &flow))
		return -EPROTONOSUPPORT;

	u8 idx = eth_flow_idx(&flow);
	struct eth_flow* slot = &xndev->flows[idx];

	spin_lock_bh(&xndev->flow_lock);
	if (slot->valid && slot->rxq == rxq && eth_flow_same_key(slot, &flow)) {
		slot->flow_id = flow_id;
	} else {
		rv = eth_flow_write(xndev, idx, &flow);
		if (!rv)
			*slot = flow;
	}
	spin_unlock_bh(&xndev->flow_lock);

	return rv ? rv : idx;
}

void eth_flow_expire(struct net_device_priv* xndev) {
	spin_lock_bh(&xndev->flow_lock);
	for (int idx = 0; idx < NIC_FLOW_ENTRIES; idx++) {
		struct eth_flow* slot = &xndev->flows[idx];

		if (!slot->valid || !rps_may_expire_flow(xndev->net_dev, slot->rxq, slot->flow_id, idx))
			continue;
		slot->valid = false;
		if (eth_flow_write(xndev, idx, slot))
			netdev_warn(xndev->net_dev, "flow %d expire timed out\n", idx);
	}
	spin_unlock_bh(&xndev->flow_lock);
}

// Tells the stack which CPU each RX queue's IRQ runs on, so it can pick the queue for a flow
int eth_rx_rmap_init(struct net_device_priv* xndev) {
	struct net_device* net_dev = xndev->net_dev;

	net_dev->rx_cpu_rmap = alloc_irq_cpu_rmap(xndev->num_rx_queues);
	if (!net_dev->rx_cpu_rmap)
		return -ENOMEM;

	for (int q = 0; q < xndev->num_rx_queues; q++) {
		int rv = irq_cpu_rmap_add(net_dev->rx_cpu_rmap, xndev->rx_rings[q]->c2h_engine->msix_irq_line);
		if (rv) {
			eth_rx_rmap_free(xndev);
			return rv;
		}
	}
	return 0;
}

// Must run before the RX IRQs are freed, since it drops their affinity notifiers
void eth_rx_rmap_free(struct net_device_priv* xndev) {
	free_irq_cpu_rmap(xndev->net_dev->rx_cpu_rmap);
	xndev->net_dev->rx_cpu_rmap = NULL;
}
