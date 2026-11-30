#define pr_fmt(fmt) KBUILD_MODNAME ":%s: " fmt, __func__

#include <linux/cpu_rmap.h>
#include <linux/netdevice.h>
#include <net/flow_dissector.h>

#include "eth_mod.h"

#if !IS_ENABLED(CONFIG_RFS_ACCEL)
#error "eth_xdma needs CONFIG_RFS_ACCEL"
#endif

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

// Returns the slot as the filter id; replaces another aRFS flow in the slot, never an ethtool -N rule
int eth_rx_flow_steer(struct net_device* net_dev, const struct sk_buff* skb, u16 rxq, u32 flow_id) {
	struct eth_flow flow = {.valid = true, .rxq = rxq, .flow_id = flow_id};
	struct net_device_priv* xndev = netdev_priv(net_dev);
	int rv = 0;

	if (rxq >= xndev->num_rx_queues || !eth_flow_from_skb(skb, &flow))
		return -EPROTONOSUPPORT;

	u8 idx = eth_flow_idx(&flow);
	struct eth_flow* slot = &xndev->flows[idx];

	spin_lock_bh(&xndev->flow_lock);
	if (slot->manual) {
		rv = -EBUSY;
	} else if (slot->valid && slot->rxq == rxq && eth_flow_same_key(slot, &flow)) {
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

		if (!slot->valid || slot->manual ||
		    !rps_may_expire_flow(xndev->net_dev, slot->rxq, slot->flow_id, idx))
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
