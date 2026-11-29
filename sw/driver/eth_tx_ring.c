#define pr_fmt(fmt) KBUILD_MODNAME ":%s: " fmt, __func__

#include "eth_mod.h"

static u32 tx_next_adj(const struct xdma_tx_ring* tx_ring, u32 next_idx) {
	dma_addr_t next_phys = tx_ring->hw_desc_ring_phys + (dma_addr_t)next_idx * sizeof(*tx_ring->hw_desc_ring_virt);
	u32 remaining = tx_ring->count - next_idx;
	if (remaining <= 1)
		return 0;

	u32 block_idx = ((PCI_DMA_L(next_phys) & (XDMA_PAGE_SIZE - 1)) >> 5) % XDMA_MAX_ADJ_BLOCK_SIZE;
	return min_t(u32, XDMA_MAX_ADJ_BLOCK_SIZE - block_idx - 1, remaining - 1);
}

static int wr_sgdma_desc_regs_tx(struct xdma_tx_ring* tx_ring) {
	struct xdma_engine* engine = tx_ring->h2c_engine;
	if (!engine) {
		pr_err("tx dma engine NULL\n");
		return -EINVAL;
	}

	// Wire descriptors as a circular ring (no magic yet; credit mode gates fetch)
	for (u32 i = 0; i < tx_ring->count; i++) {
		u32 next_idx = (i + 1) % tx_ring->count;
		dma_addr_t next_phys =
			tx_ring->hw_desc_ring_phys + (dma_addr_t)next_idx * sizeof(*tx_ring->hw_desc_ring_virt);

		tx_ring->hw_desc_ring_virt[i].next_lo = cpu_to_le32(PCI_DMA_L(next_phys));
		tx_ring->hw_desc_ring_virt[i].next_hi = cpu_to_le32(PCI_DMA_H(next_phys));
		tx_ring->hw_desc_ring_virt[i].control = cpu_to_le32(tx_next_adj(tx_ring, next_idx) << XDMA_DESC_ADJ_SHIFT);
	}
	tx_ring->last_hw_completed = 0;
	tx_ring->pending_desc = 0;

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
	w = tx_next_adj(tx_ring, 0);
	dbg_tfr("iowrite32(0x%08x to 0x%p) (first_desc_adjacent)\n", w, (void*)&sgdma->first_desc_adjacent);
	write_register(w, &sgdma->first_desc_adjacent,
		       (unsigned long)&sgdma->first_desc_adjacent - (unsigned long)sgdma);

	w = read_register(&engine->regs->status);
	dbg_tfr("ioread32(0x%p) = 0x%08x (dummy read flushes writes).\n", &engine->regs->status, w);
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

	netif_stop_queue(tx_ring->net_dev);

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

int tx_ring_init(struct net_device_priv* xndev) {
	struct xdma_engine* h2c_engine = &xndev->xdev->engine_h2c[xndev->port];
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

	xndev->tx_ring = tx_ring;
	tx_ring->h2c_engine = h2c_engine;

	tx_ring->dev = &xdev->pdev->dev;
	tx_ring->net_dev = xndev->net_dev;

	tx_ring->count = h2c_engine->desc_max;

	tx_ring->driver_pi = 0;
	tx_ring->driver_ci = 0;

	spin_lock_init(&tx_ring->lock);

	hw_desc_ring_size = sizeof(*tx_ring->hw_desc_ring_virt) * tx_ring->count;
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

	sw_ring_size = sizeof(*tx_ring->sw_ring) * tx_ring->count;
	tx_ring->sw_ring = kzalloc(sw_ring_size, GFP_KERNEL);
	if (!tx_ring->sw_ring) {
		pr_err("Failed to allocate TX SW ring (size=%zu)\n", sw_ring_size);
		goto err_sw_ring;
	}

	meta_size = sizeof(*tx_ring->meta_virt) * tx_ring->count;
	tx_ring->meta_virt = dma_alloc_coherent(tx_ring->dev, meta_size, &tx_ring->meta_phys, GFP_KERNEL);
	if (!tx_ring->meta_virt) {
		pr_err("Failed to allocate TX metadata (size=%zu)\n", meta_size);
		goto err_meta;
	}

	netif_napi_add(tx_ring->net_dev, &tx_ring->napi, tx_napi_poll);
	return 0;

err_meta:
	kfree(tx_ring->sw_ring);
err_sw_ring:
	dma_free_coherent(tx_ring->dev, hw_wb_compl_size, tx_ring->hw_wb_compl_virt, tx_ring->hw_wb_compl_phys);
err_wb_compl:
	dma_free_coherent(tx_ring->dev, hw_desc_ring_size, tx_ring->hw_desc_ring_virt, tx_ring->hw_desc_ring_phys);
err_hw_desc_ring:
	kfree(tx_ring);
	xndev->tx_ring = NULL;
	return -ENOMEM;
}

void tx_ring_free(struct net_device_priv* xndev) {
	struct xdma_tx_ring* tx_ring = xndev->tx_ring;
	if (!tx_ring)
		return;

	struct xdma_engine* h2c_engine = tx_ring->h2c_engine;

	netif_napi_del(&tx_ring->napi);

	dma_free_coherent(tx_ring->dev, sizeof(*tx_ring->meta_virt) * tx_ring->count, tx_ring->meta_virt,
			  tx_ring->meta_phys);

	kfree(tx_ring->sw_ring);

	size_t hw_desc_ring_size = sizeof(*tx_ring->hw_desc_ring_virt) * h2c_engine->desc_max;
	dma_free_coherent(tx_ring->dev, hw_desc_ring_size, tx_ring->hw_desc_ring_virt, tx_ring->hw_desc_ring_phys);

	size_t hw_wb_compl_size = sizeof(*tx_ring->hw_wb_compl_virt);
	dma_free_coherent(tx_ring->dev, hw_wb_compl_size, tx_ring->hw_wb_compl_virt, tx_ring->hw_wb_compl_phys);

	kfree(tx_ring);
	xndev->tx_ring = NULL;
}

static irqreturn_t tx_irq_handler(int irq, void* dev_id) {
	struct net_device_priv* xndev = dev_id;

	struct xdma_tx_ring* tx_ring = xndev->tx_ring;
	if (unlikely(!tx_ring))
		return IRQ_NONE;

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

int configure_tx(struct net_device_priv* xndev) {
	struct xdma_tx_ring* tx_ring = xndev->tx_ring;
	if (!tx_ring) {
		pr_info("xndev 0x%p no valid tx_ring.\n", xndev);
		return -EINVAL;
	}

	struct xdma_engine* h2c_engine = tx_ring->h2c_engine;
	if (!h2c_engine) {
		pr_info("tx_ring 0x%p no valid h2c_engine.\n", tx_ring);
		return -EINVAL;
	}

	int rv = wr_sgdma_desc_regs_tx(tx_ring);
	if (rv)
		goto err_wr_desc_regs;

	napi_enable(&tx_ring->napi);

	rv = request_irq(h2c_engine->msix_irq_line, tx_irq_handler, 0, xndev->net_dev->name, xndev);
	if (rv) {
		pr_info("failed to request irq.\n");
		goto err_request_irq;
	}

	if ((rv = start_tx_sgdma(tx_ring)))
		goto err_start_sgdma;

	return 0;

err_start_sgdma:
	free_irq(h2c_engine->msix_irq_line, xndev);
err_request_irq:
	napi_disable(&tx_ring->napi);
err_wr_desc_regs:
	return rv;
}
