#define pr_fmt(fmt) KBUILD_MODNAME ":%s: " fmt, __func__

#include <linux/iopoll.h>
#include <linux/netdevice.h>

#include <asm/unaligned.h>

#include "eth_mod.h"

// The hw indexes its table with the XOR of the protocol and every tuple byte
u8 eth_flow_idx(const struct eth_flow* flow) {
	u8 idx = flow->l4_proto;

	for (int i = 0; i < NIC_FLOW_TUPLE_LEN; i++)
		idx ^= flow->addr_ports[i];
	return idx;
}

bool eth_flow_same_key(const struct eth_flow* a, const struct eth_flow* b) {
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

// Called with flow_lock held
int eth_flow_write(struct net_device_priv* xndev, u8 idx, const struct eth_flow* flow) {
	u32 cmd = idx;

	if (!flow->valid)
		return eth_flow_cmd(xndev, cmd, NULL);

	cmd |= FLOW_CMD_VALID | (u32)flow->l4_proto << FLOW_CMD_PROTO_SHIFT |
	       (u32)xndev->rx_chans[flow->rxq] << FLOW_CMD_CHAN_SHIFT;
	if (flow->ip_v6)
		cmd |= FLOW_CMD_V6;
	return eth_flow_cmd(xndev, cmd, flow);
}

// Clears the hw table; ethtool -N rules stay in the mirror unless manual is set
void eth_flow_flush(struct net_device_priv* xndev, bool manual) {
	spin_lock_bh(&xndev->flow_lock);
	if (eth_flow_cmd(xndev, FLOW_CMD_FLUSH, NULL))
		netdev_warn(xndev->net_dev, "flow table flush timed out\n");
	for (int idx = 0; idx < NIC_FLOW_ENTRIES; idx++) {
		if (manual || !xndev->flows[idx].manual)
			memset(&xndev->flows[idx], 0, sizeof(xndev->flows[idx]));
	}
	spin_unlock_bh(&xndev->flow_lock);
}

// Writes the ethtool -N rules back after open, with the queue to channel map of the new rings
void eth_flow_restore(struct net_device_priv* xndev) {
	spin_lock_bh(&xndev->flow_lock);
	for (int idx = 0; idx < NIC_FLOW_ENTRIES; idx++) {
		if (xndev->flows[idx].manual && eth_flow_write(xndev, idx, &xndev->flows[idx]))
			netdev_warn(xndev->net_dev, "flow rule %d restore timed out\n", idx);
	}
	spin_unlock_bh(&xndev->flow_lock);
}

void eth_flow_init(struct net_device_priv* xndev) {
	spin_lock_init(&xndev->flow_lock);
	eth_flow_flush(xndev, true);
}
