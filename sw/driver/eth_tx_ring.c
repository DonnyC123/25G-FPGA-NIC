#define pr_fmt(fmt) KBUILD_MODNAME ":%s: " fmt, __func__

#include "eth_mod.h"

static int wr_sgdma_desc_regs_tx(struct xdma_tx_ring* tx_ring) {
	struct xdma_engine* engine = tx_ring->h2c_engine;
	if (!engine) {
		pr_err("tx dma engine NULL\n");
		return -EINVAL;
	}

	// Wire descriptors as a circular ring (no magic yet; credit mode gates fetch)
	for (u32 i = 0; i < TX_RING_SIZE; i++) {
		u32 next_idx = (i + 1) & TX_RING_MASK;
		dma_addr_t next_phys =
			tx_ring->hw_desc_ring_phys + (dma_addr_t)next_idx * sizeof(*tx_ring->hw_desc_ring_virt);

		tx_ring->hw_desc_ring_virt[i].next_lo = cpu_to_le32(PCI_DMA_L(next_phys));
		tx_ring->hw_desc_ring_virt[i].next_hi = cpu_to_le32(PCI_DMA_H(next_phys));
		u32 adj = eth_desc_next_adj(tx_ring->hw_desc_ring_phys, TX_RING_SIZE, next_idx);
		tx_ring->hw_desc_ring_virt[i].control = cpu_to_le32(adj << XDMA_DESC_ADJ_SHIFT);
	}
	tx_ring->last_hw_completed = 0;
	tx_ring->pending_desc = 0;
	tx_ring->credits_granted = 0;

	// The hw count resets to 0 when Run rises, so the writeback must match
	tx_ring->hw_wb_compl_virt->completed_desc_count = 0;

	u32 w = cpu_to_le32(PCI_DMA_L(tx_ring->hw_wb_compl_phys));
	write_register(w, &engine->regs->poll_mode_wb_lo,
		       (unsigned long)&engine->regs->poll_mode_wb_lo - (unsigned long)engine->regs);

	w = cpu_to_le32(PCI_DMA_H(tx_ring->hw_wb_compl_phys));
	write_register(w, &engine->regs->poll_mode_wb_hi,
		       (unsigned long)&engine->regs->poll_mode_wb_hi - (unsigned long)engine->regs);

	struct engine_sgdma_regs* sgdma = engine->sgdma_regs;

	// Point engine at the start of the ring (engine is not started yet)
	w = cpu_to_le32(PCI_DMA_L(tx_ring->hw_desc_ring_phys));
	dbg_tfr("iowrite32(0x%08x to 0x%p) (first_desc_lo)\n", w, (void*)&sgdma->first_desc_lo);
	write_register(w, &sgdma->first_desc_lo, (unsigned long)&sgdma->first_desc_lo - (unsigned long)sgdma);

	w = cpu_to_le32(PCI_DMA_H(tx_ring->hw_desc_ring_phys));
	dbg_tfr("iowrite32(0x%08x to 0x%p) (first_desc_hi)\n", w, (void*)&sgdma->first_desc_hi);
	write_register(w, &sgdma->first_desc_hi, (unsigned long)&sgdma->first_desc_hi - (unsigned long)sgdma);

	// Let the engine fetch a block of adjacent descriptors per read
	w = eth_desc_next_adj(tx_ring->hw_desc_ring_phys, TX_RING_SIZE, 0);
	dbg_tfr("iowrite32(0x%08x to 0x%p) (first_desc_adjacent)\n", w, (void*)&sgdma->first_desc_adjacent);
	write_register(w, &sgdma->first_desc_adjacent,
		       (unsigned long)&sgdma->first_desc_adjacent - (unsigned long)sgdma);

	// Error bits are sticky and keep the engine from running again until read-cleared
	w = read_register(&engine->regs->status_rc);
	if (w & ~(XDMA_STAT_BUSY | XDMA_STAT_DESC_COMPLETED))
		netdev_warn(tx_ring->net_dev, "tx %u engine status was 0x%08x\n", tx_ring->queue, w);

	// Credits survive Run falling and would send the engine into the empty ring, so toggle credit mode to drop them
	struct xdma_dev* xdev = engine->xdev;
	struct sgdma_common_regs* common =
		(struct sgdma_common_regs*)(xdev->bar[xdev->config_bar_idx] + 0x6 * TARGET_SPACING);
	u32 credit_bit = BIT(engine->channel);

	w = read_register(&sgdma->credits);
	if (w)
		netdev_warn(tx_ring->net_dev, "tx %u engine had %u credits left\n", tx_ring->queue, w);
	write_register(credit_bit, &common->credit_mode_enable_w1c, 0);
	write_register(credit_bit, &common->credit_mode_enable_w1s, 0);
	read_register(&common->credit_mode_enable);

	w = read_register(&sgdma->credits);
	if (w)
		netdev_warn(tx_ring->net_dev, "tx %u engine still has %u credits after clear\n", tx_ring->queue, w);
	return 0;
}

void tx_xdma_desc_set(struct xdma_desc* hw_desc_ring_virt, dma_addr_t dma, int len, bool eop) {
	// Magic required by hardware; EOP asserts tlast; COMPLETED is set per batch in tx_kick
	u32 adj = le32_to_cpu(hw_desc_ring_virt->control) & XDMA_DESC_ADJ_MASK;
	hw_desc_ring_virt->control = cpu_to_le32(DESC_MAGIC | adj | (eop ? XDMA_DESC_EOP : 0));
	hw_desc_ring_virt->bytes = cpu_to_le32(len);

	hw_desc_ring_virt->src_addr_lo = cpu_to_le32(PCI_DMA_L(dma));
	hw_desc_ring_virt->src_addr_hi = cpu_to_le32(PCI_DMA_H(dma));

	// FIFO beginning on card
	hw_desc_ring_virt->dst_addr_lo = cpu_to_le32(PCI_DMA_L(0));
	hw_desc_ring_virt->dst_addr_hi = cpu_to_le32(PCI_DMA_H(0));

	// next_lo/next_hi pre-wired as a ring during init; do not touch here
}

static int start_tx_sgdma(struct xdma_tx_ring* tx_ring) {
	struct xdma_engine* engine = tx_ring->h2c_engine;
	if (!engine) {
		pr_err("dma engine NULL\n");
		return -EINVAL;
	}

	struct engine_regs* regs = engine->regs;

	write_register(XDMA_CTRL_IE_DESC_COMPLETED, &regs->interrupt_enable_mask_w1s,
		       (unsigned long)&regs->interrupt_enable_mask_w1s - (unsigned long)regs);

	write_register(XDMA_CTRL_RUN_AND_IE | XDMA_CTRL_POLL_MODE_WB, &regs->control_w1s,
		       (unsigned long)&regs->control_w1s - (unsigned long)regs);

	// Flush posted writes
	read_register(&regs->status);

	return 0;
}

int stop_tx_sgdma(struct xdma_tx_ring* tx_ring) {
	struct xdma_engine* engine = tx_ring->h2c_engine;
	if (!engine) {
		pr_err("dma engine NULL\n");
		return -EINVAL;
	}

	struct engine_regs* regs = engine->regs;

	write_register(XDMA_CTRL_IE_DESC_COMPLETED, &regs->interrupt_enable_mask_w1c,
		       (unsigned long)&regs->interrupt_enable_mask_w1c - (unsigned long)regs);

	write_register(XDMA_CTRL_RUN_STOP, &regs->control_w1c, (unsigned long)&regs->control_w1c - (unsigned long)regs);

	u32 w = read_register(&regs->status);
	int timeout = SGDMA_TIMEOUT;
	while ((w & XDMA_STAT_BUSY) && timeout--) {
		mdelay(1);
		w = read_register(&regs->status);
	}

	if (w & XDMA_STAT_BUSY) {
		pr_err("failed to stop H2C engine. status=0x%08x\n", w);
		return -EIO;
	}
	return 0;
}

int tx_ring_init(struct net_device_priv* xndev, u16 queue) {
	struct xdma_engine* h2c_engine = &xndev->xdev->engine_h2c[xndev->tx_chans[queue]];
	struct xdma_dev* xdev = xndev->xdev;
	size_t hw_desc_ring_size;
	size_t hw_wb_compl_size;
	size_t sw_ring_size;
	size_t meta_size;

	struct xdma_tx_ring* tx_ring = kzalloc(sizeof(*tx_ring), GFP_KERNEL);
	if (!tx_ring) {
		pr_err("Failed to allocate tx_ring struct\n");
		return -ENOMEM;
	}

	tx_ring->h2c_engine = h2c_engine;
	tx_ring->queue = queue;
	tx_ring->stats = &xndev->tx_stats[queue];

	tx_ring->dev = &xdev->pdev->dev;
	tx_ring->net_dev = xndev->net_dev;

	tx_ring->driver_pi = 0;
	tx_ring->driver_ci = 0;

	hw_desc_ring_size = sizeof(*tx_ring->hw_desc_ring_virt) * TX_RING_SIZE;
	tx_ring->hw_desc_ring_virt =
		dma_alloc_coherent(tx_ring->dev, hw_desc_ring_size, &tx_ring->hw_desc_ring_phys, GFP_KERNEL);
	if (!tx_ring->hw_desc_ring_virt) {
		pr_err("Failed to allocate TX HW descriptor ring (size=%zu)\n", hw_desc_ring_size);
		goto err_hw_desc_ring;
	}

	hw_wb_compl_size = sizeof(*tx_ring->hw_wb_compl_virt);
	tx_ring->hw_wb_compl_virt =
		dma_alloc_coherent(tx_ring->dev, hw_wb_compl_size, &tx_ring->hw_wb_compl_phys, GFP_KERNEL);
	if (!tx_ring->hw_wb_compl_virt) {
		pr_err("Failed to allocate WB addr for tx (size=%zu)\n", hw_wb_compl_size);
		goto err_wb_compl;
	}

	sw_ring_size = sizeof(*tx_ring->sw_ring) * TX_RING_SIZE;
	tx_ring->sw_ring = kzalloc(sw_ring_size, GFP_KERNEL);
	if (!tx_ring->sw_ring) {
		pr_err("Failed to allocate TX SW ring (size=%zu)\n", sw_ring_size);
		goto err_sw_ring;
	}

	meta_size = sizeof(*tx_ring->meta_virt) * TX_RING_SIZE;
	tx_ring->meta_virt = dma_alloc_coherent(tx_ring->dev, meta_size, &tx_ring->meta_phys, GFP_KERNEL);
	if (!tx_ring->meta_virt) {
		pr_err("Failed to allocate TX metadata (size=%zu)\n", meta_size);
		goto err_meta;
	}

	netif_napi_add(tx_ring->net_dev, &tx_ring->napi, tx_napi_poll);

	xndev->tx_rings[queue] = tx_ring;
	return 0;

err_meta:
	kfree(tx_ring->sw_ring);
err_sw_ring:
	dma_free_coherent(tx_ring->dev, hw_wb_compl_size, tx_ring->hw_wb_compl_virt, tx_ring->hw_wb_compl_phys);
err_wb_compl:
	dma_free_coherent(tx_ring->dev, hw_desc_ring_size, tx_ring->hw_desc_ring_virt, tx_ring->hw_desc_ring_phys);
err_hw_desc_ring:
	kfree(tx_ring);
	return -ENOMEM;
}

void tx_ring_free(struct xdma_tx_ring* tx_ring) {
	if (!tx_ring)
		return;

	netif_napi_del(&tx_ring->napi);

	dma_free_coherent(tx_ring->dev, sizeof(*tx_ring->meta_virt) * TX_RING_SIZE, tx_ring->meta_virt,
			  tx_ring->meta_phys);

	kfree(tx_ring->sw_ring);

	size_t hw_desc_ring_size = sizeof(*tx_ring->hw_desc_ring_virt) * TX_RING_SIZE;
	dma_free_coherent(tx_ring->dev, hw_desc_ring_size, tx_ring->hw_desc_ring_virt, tx_ring->hw_desc_ring_phys);

	size_t hw_wb_compl_size = sizeof(*tx_ring->hw_wb_compl_virt);
	dma_free_coherent(tx_ring->dev, hw_wb_compl_size, tx_ring->hw_wb_compl_virt, tx_ring->hw_wb_compl_phys);

	kfree(tx_ring);
}

static irqreturn_t tx_irq_handler(int irq, void* dev_id) {
	struct xdma_tx_ring* tx_ring = dev_id;

	struct xdma_engine* engine = tx_ring->h2c_engine;
	if (unlikely(!engine))
		return IRQ_NONE;

	struct engine_regs* regs = engine->regs;

	write_register(XDMA_CTRL_IE_DESC_COMPLETED, &regs->interrupt_enable_mask_w1c,
		       (unsigned long)&regs->interrupt_enable_mask_w1c - (unsigned long)regs);

	// W1C status.descriptor_completed to re-arm the MSI-X edge.
	write_register(XDMA_CTRL_IE_DESC_COMPLETED, &regs->status, (unsigned long)&regs->status - (unsigned long)regs);
	// Flush the clear so a completion after NAPI's ring check is not wiped.
	read_register(&regs->status);

	napi_schedule(&tx_ring->napi);
	return IRQ_HANDLED;
}

int configure_tx(struct xdma_tx_ring* tx_ring) {
	struct xdma_engine* h2c_engine = tx_ring->h2c_engine;
	if (!h2c_engine) {
		pr_info("tx_ring 0x%p no valid h2c_engine.\n", tx_ring);
		return -EINVAL;
	}

	int rv = wr_sgdma_desc_regs_tx(tx_ring);
	if (rv)
		goto err_wr_desc_regs;

	napi_enable(&tx_ring->napi);

	snprintf(tx_ring->irq_name, sizeof(tx_ring->irq_name), "%s-tx-%u", tx_ring->net_dev->name, tx_ring->queue);
	rv = request_irq(h2c_engine->msix_irq_line, tx_irq_handler, 0, tx_ring->irq_name, tx_ring);
	if (rv) {
		pr_info("failed to request irq.\n");
		goto err_request_irq;
	}

	if ((rv = start_tx_sgdma(tx_ring)))
		goto err_start_sgdma;

	return 0;

err_start_sgdma:
	free_irq(h2c_engine->msix_irq_line, tx_ring);
err_request_irq:
	napi_disable(&tx_ring->napi);
err_wr_desc_regs:
	return rv;
}
