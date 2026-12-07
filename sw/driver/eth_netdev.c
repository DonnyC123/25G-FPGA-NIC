#define pr_fmt(fmt) KBUILD_MODNAME ":%s: " fmt, __func__

#include <linux/crc32.h>
#include <linux/if_ether.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/iopoll.h>
#include <linux/ipv6.h>

#include <asm/unaligned.h>

#include <net/checksum.h>
#include <net/ip.h>
#include <net/tcp.h>

#include "eth_mod.h"

static enum pkt_hash_types eth_rx_hash_type(u8 hash_type) {
	switch (hash_type) {
	case ETH_RX_HASH_L4:
		return PKT_HASH_TYPE_L4;
	case ETH_RX_HASH_L3:
		return PKT_HASH_TYPE_L3;
	default:
		return PKT_HASH_TYPE_NONE;
	}
}

static int rx_clean_skb(struct xdma_rx_ring* rx_ring, int budget) {
	struct net_device* net_dev = rx_ring->net_dev;
	u32* ci = &rx_ring->driver_ci;
	int packets_processed;
	u32 dropped = 0;
	u32 packets = 0;
	u32 errors = 0;
	u64 bytes = 0;

	for (packets_processed = 0; packets_processed < budget; packets_processed++) {
		struct xdma_result* res = &rx_ring->hw_res_ring_virt[*ci];
		struct xdma_rx_buffer_info* bi = &rx_ring->sw_ring[*ci];

		u32 status = le32_to_cpu(READ_ONCE(res->status));
		if (!status)
			break;

		dma_rmb();
		res->status = 0;

		u32 dma_len = le32_to_cpu(res->length);
		struct page* page = bi->page;
		bi->page = NULL;
		bi->dma = 0;

		*ci = (*ci + 1) % rx_ring->count;

		bool eop = status & RX_STATUS_EOP;
		if (unlikely(!eop || rx_ring->discard)) {
			rx_ring->discard = !eop;
			errors++;
			page_pool_recycle_direct(rx_ring->page_pool, page);
			continue;
		}

		if (unlikely(dma_len < sizeof(struct eth_rx_meta) + ETH_HLEN + ETH_FCS_LEN ||
			     dma_len > rx_ring->buffer_len)) {
			errors++;
			page_pool_recycle_direct(rx_ring->page_pool, page);
			continue;
		}

		dma_sync_single_for_cpu(rx_ring->dev, page_pool_get_dma_addr(page) + RX_HEADROOM, dma_len,
					DMA_FROM_DEVICE);

		void* page_buf = page_address(page);
		struct eth_rx_meta* meta = page_buf + RX_HEADROOM;

		struct sk_buff* skb = napi_build_skb(page_buf, PAGE_SIZE << rx_ring->page_order);
		if (unlikely(!skb)) {
			dropped++;
			page_pool_recycle_direct(rx_ring->page_pool, page);
			continue;
		}

		// The hw checks the FCS and keeps it on the frame
		u32 frame_len = dma_len - sizeof(*meta) - ETH_FCS_LEN;
		skb_reserve(skb, RX_HEADROOM + sizeof(*meta));
		skb_put(skb, frame_len);
		skb_mark_for_recycle(skb);
		skb->protocol = eth_type_trans(skb, net_dev);

		if (net_dev->features & NETIF_F_RXHASH)
			skb_set_hash(skb, le32_to_cpu(meta->hash), eth_rx_hash_type(meta->hash_type));

		if (net_dev->features & NETIF_F_RXCSUM) {
			skb->ip_summed = CHECKSUM_COMPLETE;
			skb->csum = csum_unfold(meta->csum);
		}

		if (meta->flags & ETH_RX_META_VLAN)
			__vlan_hwaccel_put_tag(skb, htons(ETH_P_8021Q), le16_to_cpu(meta->vlan_tci));

		packets++;
		bytes += frame_len;

		skb_record_rx_queue(skb, rx_ring->queue);
		napi_gro_receive(&rx_ring->napi, skb);
	}

	u64_stats_update_begin(&rx_ring->stats->syncp);
	rx_ring->stats->packets += packets;
	rx_ring->stats->bytes += bytes;
	rx_ring->stats->errors += errors;
	rx_ring->stats->dropped += dropped;
	u64_stats_update_end(&rx_ring->stats->syncp);

	return packets_processed;
}

static u32 tx_free_slots(const struct xdma_tx_ring* tx_ring) {
	return (smp_load_acquire(&tx_ring->driver_ci) - READ_ONCE(tx_ring->driver_pi) - 1) & TX_RING_MASK;
}

static void tx_unmap_desc(struct xdma_tx_ring* tx_ring, struct xdma_tx_buffer_info* bi) {
	if (bi->is_page)
		dma_unmap_page(tx_ring->dev, bi->dma, bi->dma_len, DMA_TO_DEVICE);
	else if (!bi->is_meta)
		dma_unmap_single(tx_ring->dev, bi->dma, bi->dma_len, DMA_TO_DEVICE);

	memset(bi, 0, sizeof(*bi));
}

// Folded ones-sum as the big-endian number the hw adds to
static u16 tso_be_sum(__wsum sum) {
	return be16_to_cpu((__force __be16)(u16)~csum_fold(sum));
}

static void tx_fill_tso_meta(struct eth_tx_meta* meta, const struct sk_buff* skb) {
	const struct tcphdr* th = tcp_hdr(skb);

	meta->flags |= ETH_TX_META_TSO;
	meta->mss = cpu_to_le16(skb_shinfo(skb)->gso_size);
	meta->hdr_len = skb_tcp_all_headers(skb);
	meta->l3_pos = skb_network_offset(skb);
	meta->tcp_seq = cpu_to_le32(ntohl(th->seq));
	meta->tcp_flags = tcp_flag_byte(th);

	// The hw writes each segment's payload_len; IPv6 has no id or header checksum
	if (skb_shinfo(skb)->gso_type & SKB_GSO_TCPV6) {
		__wsum addr_sum = csum_partial(&ipv6_hdr(skb)->saddr, 2 * sizeof(struct in6_addr), 0);
		__wsum pseudo = csum_add(addr_sum, (__force __wsum)htonl(IPPROTO_TCP));

		meta->flags |= ETH_TX_META_IPV6;
		meta->tcp_csum_seed = cpu_to_le16(tso_be_sum(pseudo));
		return;
	}

	const struct iphdr* iph = ip_hdr(skb);

	// The hw adds each segment's tot_len and id, so leave them and the check out
	__wsum ip_sum = csum_partial(iph, ip_hdrlen(skb), 0);
	ip_sum = csum_sub(ip_sum, csum_partial(&iph->tot_len, sizeof(iph->tot_len) + sizeof(iph->id), 0));
	ip_sum = csum_sub(ip_sum, csum_partial(&iph->check, sizeof(iph->check), 0));

	meta->ip_id = cpu_to_le16(ntohs(iph->id));
	meta->ip_csum_base = cpu_to_le16(tso_be_sum(ip_sum));
	meta->tcp_csum_seed = cpu_to_le16(tso_be_sum(csum_tcpudp_nofold(iph->saddr, iph->daddr, 0, IPPROTO_TCP, 0)));
}

static void tx_fill_meta(struct xdma_tx_ring* tx_ring, u32 idx, const struct sk_buff* skb) {
	struct eth_tx_meta* meta = &tx_ring->meta_virt[idx];

	memset(meta, 0, sizeof(*meta));
	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		meta->flags = ETH_TX_META_CSUM;
		meta->csum_start = cpu_to_le16(skb_checksum_start_offset(skb));
		meta->csum_offset = cpu_to_le16(skb->csum_offset);
	}
	meta->frame_len = cpu_to_le16(skb->len);
	if (skb_vlan_tag_present(skb)) {
		meta->flags |= ETH_TX_META_VLAN;
		meta->vlan_tci = cpu_to_le16(skb_vlan_tag_get(skb));
	}
	if (skb_is_gso(skb))
		tx_fill_tso_meta(meta, skb);

	tx_ring->sw_ring[idx].is_meta = true;
	tx_xdma_desc_set(tx_ring->hw_desc_ring_virt + idx, tx_ring->meta_phys + (dma_addr_t)idx * sizeof(*meta),
			 sizeof(*meta), false);
}

static void tx_fill_desc(struct xdma_tx_ring* tx_ring, u32 idx, dma_addr_t dma, u32 len, bool is_page, bool eop) {
	struct xdma_tx_buffer_info* bi = &tx_ring->sw_ring[idx];

	bi->dma = dma;
	bi->dma_len = len;
	bi->is_page = is_page;

	tx_xdma_desc_set(tx_ring->hw_desc_ring_virt + idx, dma, len, eop);
}

// Maps the metadata, the head and each fragment to its own descriptor. Returns
// the number of descriptors used, or a negative errno with nothing left mapped.
static int tx_map_skb(struct xdma_tx_ring* tx_ring, struct sk_buff* skb) {
	u32 nr_frags = skb_shinfo(skb)->nr_frags;
	u32 headlen = skb_headlen(skb);
	u32 idx = tx_ring->driver_pi;
	dma_addr_t dma;
	int used = 0;

	tx_fill_meta(tx_ring, idx, skb);
	idx = (idx + 1) & TX_RING_MASK;
	used++;

	if (headlen) {
		dma = dma_map_single(tx_ring->dev, skb->data, headlen, DMA_TO_DEVICE);
		if (unlikely(dma_mapping_error(tx_ring->dev, dma)))
			return -ENOMEM;

		tx_fill_desc(tx_ring, idx, dma, headlen, false, !nr_frags);
		idx = (idx + 1) & TX_RING_MASK;
		used++;
	}

	for (u32 i = 0; i < nr_frags; i++) {
		const skb_frag_t* frag = &skb_shinfo(skb)->frags[i];
		u32 frag_len = skb_frag_size(frag);

		dma = skb_frag_dma_map(tx_ring->dev, frag, 0, frag_len, DMA_TO_DEVICE);
		if (unlikely(dma_mapping_error(tx_ring->dev, dma)))
			goto err_unmap;

		tx_fill_desc(tx_ring, idx, dma, frag_len, true, i == nr_frags - 1);
		idx = (idx + 1) & TX_RING_MASK;
		used++;
	}

	idx = (idx - 1) & TX_RING_MASK;
	tx_ring->sw_ring[idx].skb = skb;

	return used;

err_unmap:
	while (used--) {
		idx = (idx - 1) & TX_RING_MASK;
		tx_unmap_desc(tx_ring, &tx_ring->sw_ring[idx]);
	}
	return -ENOMEM;
}

static u32 tx_new_completions(const struct xdma_tx_ring* tx_ring) {
	u32 count = le32_to_cpu(READ_ONCE(tx_ring->hw_wb_compl_virt->completed_desc_count));

	return (count - tx_ring->last_hw_completed) & XDMA_WB_COUNT_MASK;
}

static int tx_clean_skb(struct xdma_tx_ring* tx_ring, int budget) {
	u32 newly_completed = tx_new_completions(tx_ring);
	u32 ci = tx_ring->driver_ci;
	int packets_processed = 0;
	u32 descs_processed = 0;

	while (descs_processed < newly_completed && packets_processed < budget) {
		struct xdma_tx_buffer_info* bi = &tx_ring->sw_ring[ci];
		struct sk_buff* skb = bi->skb;

		tx_unmap_desc(tx_ring, bi);

		if (skb) {
			dev_kfree_skb_any(skb);
			packets_processed++;
		}

		ci = (ci + 1) & TX_RING_MASK;
		descs_processed++;
	}
	tx_ring->last_hw_completed = (tx_ring->last_hw_completed + descs_processed) & XDMA_WB_COUNT_MASK;

	// Slots are released only after their buffers are unmapped and freed
	smp_store_release(&tx_ring->driver_ci, ci);
	return packets_processed;
}

static int rx_refill_skb(struct xdma_rx_ring* rx_ring) {
	struct engine_sgdma_regs* sgdma = rx_ring->c2h_engine->sgdma_regs;
	u32* ci = &rx_ring->driver_ci;
	u32* pi = &rx_ring->driver_pi;
	int packets_processed = 0;
	int rv = 0;
	u32 w;

	while (((*pi + 1) % rx_ring->count) != *ci) {
		struct page* page = page_pool_dev_alloc_pages(rx_ring->page_pool);
		if (unlikely(!page)) {
			pr_err_ratelimited("Failed to allocate page (idx=%u)\n", *pi);
			rv = -ENOMEM;
			break;
		}

		struct xdma_rx_buffer_info* bi = &rx_ring->sw_ring[*pi];
		bi->page = page;
		bi->dma = page_pool_get_dma_addr(page) + RX_HEADROOM;
		rx_xdma_desc_set(rx_ring, *pi, bi->dma, rx_ring->buffer_len);

		*pi = (*pi + 1) % rx_ring->count;
		packets_processed++;
	}

	dma_wmb();
	w = cpu_to_le32(packets_processed);
	dbg_tfr("iowrite32(0x%08x to 0x%p) (credits)\n", w, (void*)&sgdma->credits);
	write_register(w, &sgdma->credits, (unsigned long)&sgdma->credits - (unsigned long)sgdma);

	return rv;
}

int rx_napi_poll(struct napi_struct* napi, int weight) {
	struct xdma_rx_ring* rx_ring = container_of(napi, struct xdma_rx_ring, napi);
	struct engine_regs* regs = rx_ring->c2h_engine->regs;
	int packets_processed;
	int rv_refill;

	packets_processed = rx_clean_skb(rx_ring, weight);
	rv_refill = rx_refill_skb(rx_ring);

	// Stay scheduled so the refill is retried; only a full budget does that.
	if (rv_refill)
		return weight;

	if (packets_processed < weight && napi_complete_done(napi, packets_processed)) {
		write_register(XDMA_CTRL_IE_DESC_COMPLETED, &regs->interrupt_enable_mask_w1s,
			       (unsigned long)&regs->interrupt_enable_mask_w1s - (unsigned long)regs);

		// A frame that landed while masked raised no new interrupt
		if (READ_ONCE(rx_ring->hw_res_ring_virt[rx_ring->driver_ci].status))
			napi_schedule(napi);
	}

	return packets_processed;
}

int tx_napi_poll(struct napi_struct* napi, int weight) {
	struct xdma_tx_ring* tx_ring = container_of(napi, struct xdma_tx_ring, napi);
	struct engine_regs* regs = tx_ring->h2c_engine->regs;
	int packets_processed;

	packets_processed = tx_clean_skb(tx_ring, weight);

	if (packets_processed && tx_free_slots(tx_ring) >= TX_DESC_NEEDED) {
		struct netdev_queue* txq = netdev_get_tx_queue(tx_ring->net_dev, tx_ring->queue);

		// Pairs with the barrier in tx_maybe_stop: publish driver_ci before checking the stop
		smp_mb();
		if (netif_tx_queue_stopped(txq))
			netif_tx_wake_queue(txq);
	}

	if (packets_processed < weight && napi_complete_done(napi, packets_processed)) {
		write_register(XDMA_CTRL_IE_DESC_COMPLETED, &regs->interrupt_enable_mask_w1s,
			       (unsigned long)&regs->interrupt_enable_mask_w1s - (unsigned long)regs);

		// The writeback may land after the interrupt that announced it
		if (tx_new_completions(tx_ring))
			napi_schedule(napi);
	}

	return packets_processed;
}

static void tx_kick(struct xdma_tx_ring* tx_ring) {
	if (!tx_ring->pending_desc)
		return;

	struct xdma_desc* last = tx_ring->hw_desc_ring_virt + ((tx_ring->driver_pi - 1) & TX_RING_MASK);
	last->control |= cpu_to_le32(XDMA_DESC_COMPLETED);

	// Ensure the descriptors are visible to the device before granting credit
	dma_wmb();

	struct engine_sgdma_regs* sgdma = tx_ring->h2c_engine->sgdma_regs;
	write_register(cpu_to_le32(tx_ring->pending_desc), &sgdma->credits,
		       (unsigned long)&sgdma->credits - (unsigned long)sgdma);
	tx_ring->pending_desc = 0;
}

static int tx_maybe_stop(struct xdma_tx_ring* tx_ring, struct netdev_queue* txq, u32 needed) {
	if (likely(tx_free_slots(tx_ring) >= needed))
		return 0;

	netif_tx_stop_queue(txq);

	// Pairs with the barrier in tx_napi_poll: re-read driver_ci after stopping
	smp_mb();

	if (likely(tx_free_slots(tx_ring) < needed))
		return -EBUSY;

	netif_tx_start_queue(txq);
	return 0;
}

static void tx_count_drop(struct xdma_tx_ring* tx_ring) {
	u64_stats_update_begin(&tx_ring->stats->syncp);
	tx_ring->stats->dropped++;
	u64_stats_update_end(&tx_ring->stats->syncp);
}

static netdev_tx_t eth_xmit_frame(struct sk_buff* skb, struct net_device* net_dev) {
	struct netdev_queue* txq = netdev_get_tx_queue(net_dev, skb_get_queue_mapping(skb));
	struct net_device_priv* xndev = netdev_priv(net_dev);
	int nr_desc;
	int len;

	struct xdma_tx_ring* tx_ring = xndev->tx_rings[skb_get_queue_mapping(skb)];
	if (skb->len < ETH_ZLEN) {
		if (skb_padto(skb, ETH_ZLEN)) {
			tx_count_drop(tx_ring);
			return NETDEV_TX_OK;
		}
	}

	if (unlikely(tx_maybe_stop(tx_ring, txq, skb_shinfo(skb)->nr_frags + 2))) {
		tx_kick(tx_ring);
		return NETDEV_TX_BUSY;
	}

	len = skb->len;
	// Read before mapping: once the device has the skb, NAPI may free it
	u32 segs = skb_is_gso(skb) ? skb_shinfo(skb)->gso_segs : 1;

	nr_desc = tx_map_skb(tx_ring, skb);
	if (unlikely(nr_desc < 0)) {
		tx_kick(tx_ring);
		tx_count_drop(tx_ring);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	WRITE_ONCE(tx_ring->driver_pi, (tx_ring->driver_pi + nr_desc) & TX_RING_MASK);
	tx_ring->pending_desc += nr_desc;
	tx_maybe_stop(tx_ring, txq, TX_DESC_NEEDED);

	if (!netdev_xmit_more() || netif_tx_queue_stopped(txq))
		tx_kick(tx_ring);

	u64_stats_update_begin(&tx_ring->stats->syncp);
	tx_ring->stats->packets += segs;
	tx_ring->stats->bytes += len;
	u64_stats_update_end(&tx_ring->stats->syncp);

	return NETDEV_TX_OK;
}

// Queue pair q runs on one CPU picked by its C2H channel, which is unique across ports
static void eth_irq_spread(struct net_device_priv* xndev) {
	int node = dev_to_node(&xndev->pdev->dev);

	for (int q = 0; q < xndev->num_rx_queues; q++) {
		const struct cpumask* mask = cpumask_of(cpumask_local_spread(xndev->rx_chans[q], node));

		irq_set_affinity_and_hint(xndev->rx_rings[q]->c2h_engine->msix_irq_line, mask);
		if (q >= xndev->num_tx_queues)
			continue;
		irq_set_affinity_and_hint(xndev->tx_rings[q]->h2c_engine->msix_irq_line, mask);
		netif_set_xps_queue(xndev->net_dev, mask, q);
	}
}

// Resets the port's TX and RX datapath; the rss, flow table and drop counters are kept
void eth_datapath_reset(struct net_device_priv* xndev, bool assert) {
	iowrite32(assert ? NIC_RESET_TX | NIC_RESET_RX : 0, xndev->regs + NIC_REG_RESET);
	ioread32(xndev->regs + NIC_REG_RESET);
}

static void eth_rx_datapath_reset(struct net_device_priv* xndev, bool assert) {
	iowrite32(assert ? NIC_RESET_RX : 0, xndev->regs + NIC_REG_RESET);
	ioread32(xndev->regs + NIC_REG_RESET);
}

// Stopping the H2C engine mid-frame leaves it busy, so let the granted descriptors finish first
static void tx_ring_drain(struct xdma_tx_ring* tx_ring) {
	u32 posted = ((tx_ring->driver_pi - tx_ring->driver_ci) & TX_RING_MASK) - tx_ring->pending_desc;

	for (int timeout = SGDMA_TIMEOUT; timeout && tx_new_completions(tx_ring) != posted; timeout--)
		mdelay(1);

	struct xdma_engine* engine = tx_ring->h2c_engine;
	u32 credits = read_register(&engine->sgdma_regs->credits);
	u32 done = tx_new_completions(tx_ring);
	if (done == posted && !credits)
		return;

	struct net_device_priv* xndev = netdev_priv(tx_ring->net_dev);
	struct xdma_dev* xdev = xndev->xdev;

	netdev_warn(tx_ring->net_dev, "tx %u drain at %u of %u, credits %u, status 0x%08x\n", tx_ring->queue, done,
		    posted, credits, read_register(&engine->regs->status));
	for (int c = 0; c < xdev->h2c_channel_max; c++)
		netdev_warn(tx_ring->net_dev, "h2c %d status 0x%08x completed %u\n", c,
			    read_register(&xdev->engine_h2c[c].regs->status),
			    read_register(&xdev->engine_h2c[c].regs->completed_desc_count));
}

static int tx_ring_down(struct xdma_tx_ring* tx_ring) {
	tx_ring_drain(tx_ring);
	int rv = stop_tx_sgdma(tx_ring);
	irq_update_affinity_hint(tx_ring->h2c_engine->msix_irq_line, NULL);
	free_irq(tx_ring->h2c_engine->msix_irq_line, tx_ring);
	if (rv)
		return rv;

	for (u32 ci = tx_ring->driver_ci; ci != tx_ring->driver_pi; ci = (ci + 1) & TX_RING_MASK) {
		struct xdma_tx_buffer_info* bi = &tx_ring->sw_ring[ci];
		struct sk_buff* skb = bi->skb;

		tx_unmap_desc(tx_ring, bi);
		if (skb)
			dev_kfree_skb_any(skb);
	}
	memset(tx_ring->hw_desc_ring_virt, 0, sizeof(*tx_ring->hw_desc_ring_virt) * TX_RING_SIZE);
	memset(tx_ring->sw_ring, 0, sizeof(*tx_ring->sw_ring) * TX_RING_SIZE);
	tx_ring->driver_pi = 0;
	tx_ring->driver_ci = 0;
	tx_ring->last_hw_completed = 0;
	tx_ring->pending_desc = 0;
	return 0;
}

// An engine that never stopped may still fetch the ring, so its memory and channel are never reused
static void tx_ring_quarantine(struct net_device_priv* xndev, int q) {
	struct xdma_tx_ring* tx_ring = xndev->tx_rings[q];

	netdev_err(xndev->net_dev, "tx %d quarantined on h2c %u\n", q, xndev->tx_chans[q]);
	netif_napi_del(&tx_ring->napi);
	xndev->tx_rings[q] = NULL;
}

static void eth_tx_ring_release(struct net_device_priv* xndev, int q) {
	if (!xndev->tx_rings[q])
		return;
	tx_ring_free(xndev->tx_rings[q]);
	xndev->tx_rings[q] = NULL;
	xndev->epdev->free_tx_chans |= BIT(xndev->tx_chans[q]);
}

static void eth_tx_rings_down(struct net_device_priv* xndev, int count) {
	struct eth_pci_dev* epdev = xndev->epdev;
	int n = xndev->num_tx_queues;

	for (int q = 0; q < count; q++)
		if (tx_ring_down(xndev->tx_rings[q]))
			tx_ring_quarantine(xndev, q);

	for (int q = 0; q < n; q++) {
		if (xndev->tx_rings[q])
			continue;
		while (!epdev->free_tx_chans && n - 1 > q)
			eth_tx_ring_release(xndev, --n);
		if (epdev->free_tx_chans) {
			xndev->tx_chans[q] = __ffs(epdev->free_tx_chans);
			if (!tx_ring_init(xndev, q)) {
				epdev->free_tx_chans &= ~BIT(xndev->tx_chans[q]);
				continue;
			}
		}
		while (n - 1 > q)
			eth_tx_ring_release(xndev, --n);
		n = q;
	}

	if (n == xndev->num_tx_queues)
		return;
	xndev->num_tx_queues = n;
	if (n)
		netif_set_real_num_tx_queues(xndev->net_dev, n);
}

static int eth_up(struct net_device_priv* xndev) {
	int rx = 0;
	int tx = 0;
	int rv;

	if (!xndev->num_tx_queues)
		return -ENOSPC;

	for (; rx < xndev->num_rx_queues; rx++) {
		rv = configure_rx(xndev->rx_rings[rx]);
		if (rv) {
			pr_err("Failed to configure rx ring %d", rx);
			goto err;
		}
	}

	for (; tx < xndev->num_tx_queues; tx++) {
		rv = configure_tx(xndev->tx_rings[tx]);
		if (rv) {
			pr_err("Failed to configure tx ring %d", tx);
			goto err;
		}
	}

	if (eth_rx_rmap_init(xndev))
		netdev_warn(xndev->net_dev, "no rx cpu rmap, aRFS is off\n");
	eth_irq_spread(xndev);
	eth_flow_restore(xndev);

	// H2C has no data yet, so TX leaves reset on a frame boundary
	eth_tx_chans_write(xndev, true);
	eth_datapath_reset(xndev, false);
	eth_rx_chans_write(xndev, true);
	netif_tx_start_all_queues(xndev->net_dev);
	return 0;

err:
	for (int q = 0; q < tx; q++)
		napi_disable(&xndev->tx_rings[q]->napi);
	eth_tx_rings_down(xndev, tx);
	while (rx--)
		rx_ring_down(xndev->rx_rings[rx]);
	return rv;
}

static void eth_link_update(struct net_device_priv* xndev) {
	bool locked = ioread32(xndev->regs + NIC_REG_STATUS) & NIC_STATUS_RX_LOCKED;
	struct net_device* net_dev = xndev->net_dev;

	if (locked == netif_carrier_ok(net_dev))
		return;

	netdev_info(net_dev, "link %s\n", locked ? "up" : "down");
	if (locked)
		netif_carrier_on(net_dev);
	else
		netif_carrier_off(net_dev);
}

// Too few frames to fill the ring never trip the watchdog, so a wedged TX path would stay dead
static bool tx_ring_stalled(struct xdma_tx_ring* tx_ring) {
	u32 pi = READ_ONCE(tx_ring->driver_pi);
	u32 ci = READ_ONCE(tx_ring->driver_ci);

	if (pi == ci || ci != tx_ring->stall_ci || tx_new_completions(tx_ring)) {
		tx_ring->stall_ci = ci;
		tx_ring->stall_ticks = 0;
		return false;
	}
	return ++tx_ring->stall_ticks >= TX_STALL_TICKS;
}

static void eth_link_timer(struct timer_list* t) {
	struct net_device_priv* xndev = from_timer(xndev, t, link_timer);
	struct net_device* net_dev = xndev->net_dev;

	eth_link_update(xndev);
	for (int q = 0; netif_carrier_ok(net_dev) && q < xndev->num_tx_queues; q++) {
		if (!tx_ring_stalled(xndev->tx_rings[q]))
			continue;
		netdev_warn(net_dev, "tx %u stalled with %u descriptors outstanding, resetting\n", q,
			    (xndev->tx_rings[q]->driver_pi - xndev->tx_rings[q]->driver_ci) & TX_RING_MASK);
		xndev->tx_rings[q]->stall_ticks = 0;
		schedule_work(&xndev->reset_task);
		break;
	}
	if (xndev->net_dev->features & NETIF_F_NTUPLE)
		eth_flow_expire(xndev);
	mod_timer(&xndev->link_timer, jiffies + LINK_POLL_PERIOD);
}

int eth_open(struct net_device* net_dev) {
	struct net_device_priv* xndev = netdev_priv(net_dev);
	if (!xndev) {
		pr_info("net_dev 0x%p no valid net_device_priv.\n", net_dev);
		return -EINVAL;
	}

	netif_carrier_off(net_dev);
	int rv = eth_up(xndev);
	if (rv) {
		netdev_err(net_dev, "Cannot open interface, aborting\n");
		return rv;
	}

	timer_setup(&xndev->link_timer, eth_link_timer, 0);
	eth_link_update(xndev);
	mod_timer(&xndev->link_timer, jiffies + LINK_POLL_PERIOD);
	return 0;
}

// A clear mask stalls the next frame at the xbar, so wait out the one in flight before stopping C2H
static void eth_rx_quiesce(struct net_device_priv* xndev) {
	u32 busy;

	eth_rx_chans_write(xndev, false);
	if (readl_poll_timeout(xndev->regs + NIC_REG_RX_BUSY, busy, !busy, 1, 1000))
		netdev_warn(xndev->net_dev, "rx still busy after quiesce\n");
}

int eth_close(struct net_device* net_dev) {
	struct net_device_priv* xndev = netdev_priv(net_dev);
	if (!xndev)
		return -EINVAL;

	timer_delete_sync(&xndev->link_timer);
	netif_carrier_off(net_dev);
	// TX NAPI wakes stopped queues as it cleans, which would restart xmit mid-teardown
	for (int q = 0; q < xndev->num_tx_queues; q++)
		napi_disable(&xndev->tx_rings[q]->napi);
	netif_tx_disable(net_dev);

	eth_rx_quiesce(xndev);
	// TX in reset sinks H2C data, so even a wedged TX drains
	eth_datapath_reset(xndev, true);

	eth_tx_rings_down(xndev, xndev->num_tx_queues);
	// The xbar gives a channel claimed by both ports to the lower one, so release ours
	eth_tx_chans_write(xndev, false);

	eth_rx_rmap_free(xndev);
	eth_flow_flush(xndev, false);
	for (int q = 0; q < xndev->num_rx_queues; q++)
		rx_ring_down(xndev->rx_rings[q]);

	return 0;
}

void eth_reset_task(struct work_struct* work) {
	struct net_device_priv* xndev = container_of(work, struct net_device_priv, reset_task);
	struct net_device* net_dev = xndev->net_dev;

	rtnl_lock();
	if (netif_running(net_dev)) {
		eth_close(net_dev);
		if (eth_open(net_dev))
			netdev_err(net_dev, "reset failed to reopen\n");
	}
	rtnl_unlock();
}

static void eth_tx_queue_remove(struct net_device_priv* xndev) {
	struct netdev_queue* txq = netdev_get_tx_queue(xndev->net_dev, xndev->num_tx_queues - 1);
	struct xdma_tx_ring* tx_ring = xndev->tx_rings[xndev->num_tx_queues - 1];
	int q = xndev->num_tx_queues - 1;

	napi_disable(&tx_ring->napi);
	__netif_tx_lock_bh(txq);
	netif_tx_stop_queue(txq);
	__netif_tx_unlock_bh(txq);
	netif_set_real_num_tx_queues(xndev->net_dev, q);
	netif_tx_start_queue(txq);

	int rv = tx_ring_down(tx_ring);
	// Let the stopped engine's last words leave the H2C stream before the arbiter drops the channel
	usleep_range(100, 200);
	xndev->num_tx_queues = q;
	eth_tx_chans_write(xndev, true);

	if (rv)
		tx_ring_quarantine(xndev, q);
	else
		eth_tx_ring_release(xndev, q);
}

static int eth_tx_queue_add(struct net_device_priv* xndev) {
	struct eth_pci_dev* epdev = xndev->epdev;
	int q = xndev->num_tx_queues;

	if (!epdev->free_tx_chans)
		return -ENOSPC;

	xndev->tx_chans[q] = __ffs(epdev->free_tx_chans);
	int rv = tx_ring_init(xndev, q);
	if (rv)
		return rv;

	rv = configure_tx(xndev->tx_rings[q]);
	if (rv) {
		tx_ring_free(xndev->tx_rings[q]);
		xndev->tx_rings[q] = NULL;
		return rv;
	}

	epdev->free_tx_chans &= ~BIT(xndev->tx_chans[q]);
	xndev->num_tx_queues++;
	eth_tx_chans_write(xndev, true);
	rv = netif_set_real_num_tx_queues(xndev->net_dev, xndev->num_tx_queues);
	netif_tx_start_queue(netdev_get_tx_queue(xndev->net_dev, q));
	return rv;
}

// RX is rebuilt whole under its own reset, which flushes any frame the xbar holds for a removed channel
static int eth_rx_queues_restart(struct net_device_priv* xndev, int count) {
	eth_rx_quiesce(xndev);
	eth_rx_datapath_reset(xndev, true);

	eth_rx_rmap_free(xndev);
	eth_flow_flush(xndev, false);
	for (int q = 0; q < xndev->num_rx_queues; q++)
		rx_ring_down(xndev->rx_rings[q]);

	int rv = eth_set_rx_queues(xndev, count);

	int rx = 0;
	for (; rx < xndev->num_rx_queues; rx++) {
		int up_rv = configure_rx(xndev->rx_rings[rx]);
		if (up_rv) {
			netdev_err(xndev->net_dev, "failed to configure rx ring %d\n", rx);
			while (rx--)
				rx_ring_down(xndev->rx_rings[rx]);
			return up_rv;
		}
	}

	if (eth_rx_rmap_init(xndev))
		netdev_warn(xndev->net_dev, "no rx cpu rmap, aRFS is off\n");
	eth_flow_restore(xndev);
	eth_rx_datapath_reset(xndev, false);
	eth_rx_chans_write(xndev, true);
	return rv;
}

// Changes the queue count with the port up, so the link and the surviving H2C engines are left alone
int eth_set_queues_live(struct net_device_priv* xndev, int count) {
	int rv = 0;

	timer_delete_sync(&xndev->link_timer);
	while (xndev->num_tx_queues > count)
		eth_tx_queue_remove(xndev);

	if (count != xndev->num_rx_queues)
		rv = eth_rx_queues_restart(xndev, count);

	while (!rv && xndev->num_tx_queues < count)
		rv = eth_tx_queue_add(xndev);

	eth_irq_spread(xndev);
	mod_timer(&xndev->link_timer, jiffies + LINK_POLL_PERIOD);
	return rv;
}

static void eth_tx_timeout(struct net_device* net_dev, unsigned int txqueue) {
	struct net_device_priv* xndev = netdev_priv(net_dev);

	netdev_warn(net_dev, "tx queue %u timed out, resetting\n", txqueue);
	schedule_work(&xndev->reset_task);
}

// The hw drop counters count since the bitstream was loaded
static void eth_get_stats64(struct net_device* net_dev, struct rtnl_link_stats64* stats) {
	struct net_device_priv* xndev = netdev_priv(net_dev);

	netdev_stats_to_stats64(stats, &net_dev->stats);
	for (int q = 0; q < ETH_MAX_RX_QUEUES; q++) {
		const struct eth_rx_stats* rs = &xndev->rx_stats[q];
		unsigned int start;
		u64 dropped;
		u64 packets;
		u64 errors;
		u64 bytes;

		do {
			start = u64_stats_fetch_begin(&rs->syncp);
			packets = rs->packets;
			bytes = rs->bytes;
			errors = rs->errors;
			dropped = rs->dropped;
		} while (u64_stats_fetch_retry(&rs->syncp, start));

		stats->rx_packets += packets;
		stats->rx_bytes += bytes;
		stats->rx_errors += errors;
		stats->rx_length_errors += errors;
		stats->rx_dropped += dropped;
	}

	for (int q = 0; q < ETH_MAX_TX_QUEUES; q++) {
		const struct eth_tx_stats* ts = &xndev->tx_stats[q];
		unsigned int start;
		u64 dropped;
		u64 packets;
		u64 bytes;

		do {
			start = u64_stats_fetch_begin(&ts->syncp);
			packets = ts->packets;
			bytes = ts->bytes;
			dropped = ts->dropped;
		} while (u64_stats_fetch_retry(&ts->syncp, start));

		stats->tx_packets += packets;
		stats->tx_bytes += bytes;
		stats->tx_dropped += dropped;
	}

	stats->rx_missed_errors = ioread32(xndev->regs + NIC_REG_RX_OVERFLOW);
	stats->rx_crc_errors = ioread32(xndev->regs + NIC_REG_RX_CRC);
	stats->rx_frame_errors = ioread32(xndev->regs + NIC_REG_RX_PCS);
	u32 undersize = ioread32(xndev->regs + NIC_REG_RX_UNDERSIZE);
	stats->rx_length_errors += undersize;
	stats->rx_errors += stats->rx_crc_errors + stats->rx_frame_errors + undersize;
	stats->rx_otherhost_dropped = ioread32(xndev->regs + NIC_REG_RX_FILTER);
}

// The hw segments IPv4/IPv6 TCP only, within these mss and header limits
static netdev_features_t eth_features_check(struct sk_buff* skb, struct net_device* net_dev,
					    netdev_features_t features) {
	features = vlan_features_check(skb, features);
	if (!skb_is_gso(skb))
		return features;

	__be16 proto = vlan_get_protocol(skb);
	if ((proto != htons(ETH_P_IP) && proto != htons(ETH_P_IPV6)) || skb_shinfo(skb)->gso_size < TSO_MIN_MSS ||
	    skb_tcp_all_headers(skb) > TSO_MAX_HDR_LEN)
		features &= ~NETIF_F_GSO_MASK;

	return features;
}

// RX buffers and their pools are sized from the MTU, so a running interface is reopened around the resize
static int eth_change_mtu(struct net_device* net_dev, int new_mtu) {
	struct net_device_priv* xndev = netdev_priv(net_dev);
	bool running = netif_running(net_dev);
	int rv = 0;

	if (running)
		eth_close(net_dev);
	WRITE_ONCE(net_dev->mtu, new_mtu);

	for (int q = 0; !rv && q < xndev->num_rx_queues; q++)
		rv = rx_ring_size_buffers(xndev->rx_rings[q]);
	if (running) {
		int open_rv = eth_open(net_dev);
		if (!rv)
			rv = open_rv;
	}
	return rv;
}

void eth_vlan_write(struct net_device_priv* xndev, netdev_features_t features) {
	iowrite32(features & NETIF_F_HW_VLAN_CTAG_RX ? NIC_VLAN_STRIP : 0, xndev->regs + NIC_REG_VLAN);
}

static int eth_set_features(struct net_device* net_dev, netdev_features_t features) {
	if ((net_dev->features & ~features) & NETIF_F_NTUPLE)
		eth_flow_flush(netdev_priv(net_dev), true);
	eth_vlan_write(netdev_priv(net_dev), features);
	return 0;
}

void eth_mac_write(struct net_device_priv* xndev) {
	const u8* addr = xndev->net_dev->dev_addr;

	iowrite32(get_unaligned_le32(addr), xndev->regs + NIC_REG_MAC_LO);
	iowrite32(get_unaligned_le16(addr + 4), xndev->regs + NIC_REG_MAC_HI);
}

static int eth_set_mac_address(struct net_device* net_dev, void* p) {
	int rv = eth_mac_addr(net_dev, p);
	if (rv)
		return rv;

	eth_mac_write(netdev_priv(net_dev));
	return 0;
}

// The hw drops frames for other hosts unless promisc; multicast hashes into 64 buckets
static void eth_set_rx_mode(struct net_device* net_dev) {
	struct net_device_priv* xndev = netdev_priv(net_dev);
	struct netdev_hw_addr* ha;
	u32 filter = 0;
	u64 hash = 0;

	if (net_dev->flags & IFF_PROMISC)
		filter |= NIC_FILTER_PROMISC;
	if (net_dev->flags & IFF_ALLMULTI)
		filter |= NIC_FILTER_ALLMULTI;
	netdev_for_each_mc_addr(ha, net_dev) {
		hash |= BIT_ULL(ether_crc_le(ETH_ALEN, ha->addr) >> NIC_MC_HASH_SHIFT);
	}

	iowrite32(lower_32_bits(hash), xndev->regs + NIC_REG_MC_HASH_LO);
	iowrite32(upper_32_bits(hash), xndev->regs + NIC_REG_MC_HASH_HI);
	iowrite32(filter, xndev->regs + NIC_REG_FILTER);
}

const struct net_device_ops netdev_ops = {
	.ndo_open = eth_open,
	.ndo_stop = eth_close,
	.ndo_start_xmit = eth_xmit_frame,
	.ndo_tx_timeout = eth_tx_timeout,
	.ndo_change_mtu = eth_change_mtu,
	.ndo_features_check = eth_features_check,
	.ndo_get_stats64 = eth_get_stats64,
	.ndo_set_features = eth_set_features,
	.ndo_rx_flow_steer = eth_rx_flow_steer,
	.ndo_set_mac_address = eth_set_mac_address,
	.ndo_set_rx_mode = eth_set_rx_mode,
	.ndo_validate_addr = eth_validate_addr,
};
