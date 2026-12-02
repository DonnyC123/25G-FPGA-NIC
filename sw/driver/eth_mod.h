
#ifndef __ETH_MODULE_H__
#define __ETH_MODULE_H__

#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include <net/page_pool/helpers.h>

#include "libxdma.h"
#include "xdma_thread.h"

#ifdef __LIBXDMA_DEBUG__
#define write_register(v, mem, off) __write_register(__func__, v, mem, off)
#else
#define write_register(v, mem, off) iowrite32(v, mem)
#endif

#define XDMA_CTRL_RUN_AND_IE                                                                         \
	(XDMA_CTRL_RUN_STOP | XDMA_CTRL_IE_DESC_STOPPED | XDMA_CTRL_IE_DESC_COMPLETED |              \
	 XDMA_CTRL_IE_DESC_ALIGN_MISMATCH | XDMA_CTRL_IE_MAGIC_STOPPED | XDMA_CTRL_IE_IDLE_STOPPED | \
	 XDMA_CTRL_IE_READ_ERROR | XDMA_CTRL_IE_DESC_ERROR)

#define XDMA_DESC_ADJ_SHIFT 8
#define XDMA_DESC_ADJ_MASK  (0x3FUL << XDMA_DESC_ADJ_SHIFT)

static inline u32 eth_desc_next_adj(dma_addr_t ring_phys, u32 count, u32 next_idx) {
	dma_addr_t next_phys = ring_phys + (dma_addr_t)next_idx * sizeof(struct xdma_desc);
	u32 remaining = count - next_idx;
	if (remaining <= 1)
		return 0;

	u32 block_idx = ((PCI_DMA_L(next_phys) & (XDMA_PAGE_SIZE - 1)) >> 5) % XDMA_MAX_ADJ_BLOCK_SIZE;
	return min_t(u32, XDMA_MAX_ADJ_BLOCK_SIZE - block_idx - 1, remaining - 1);
}

#define ETH_MAX_PORTS	   2
#define ETH_MAX_RX_QUEUES  4
#define ETH_MAX_TX_QUEUES  4
#define ETH_MAX_MTU_HW	   9000
#define WATCHDOG_PERIOD	   (5 * HZ)
#define RX_BUFFER_LEN	   2048
#define RX_HEADROOM	   NET_SKB_PAD
#define TX_DESC_NEEDED	   (MAX_SKB_FRAGS + 2)
#define TX_RING_SIZE	   1024
#define TX_RING_MASK	   (TX_RING_SIZE - 1)
#define SGDMA_TIMEOUT	   50
#define XDMA_CREDIT_MAX	   1023
#define XDMA_WB_COUNT_MASK 0xFFFFFF
#define TX_FEATURES	   (NETIF_F_HW_CSUM | NETIF_F_SG | NETIF_F_TSO | NETIF_F_TSO6)
#define TSO_MIN_MSS	   64
#define TSO_MAX_HDR_LEN	   128
#define ETH_TX_META_CSUM   BIT(0)
#define ETH_TX_META_TSO	   BIT(1)
#define ETH_TX_META_IPV6   BIT(2)
#define ETH_TX_META_VLAN   BIT(3)
#define VLAN_FEATURES	   (NETIF_F_HW_VLAN_CTAG_RX | NETIF_F_HW_VLAN_CTAG_TX)

// Per-port nic_regs block in the user BAR; matches hw/common/pkg/nic_regs_pkg.sv
#define NIC_REGS_PORT_STRIDE 0x400
#define NIC_REG_RESET	     0x004
#define NIC_RESET_TX	     BIT(0)
#define NIC_RESET_RX	     BIT(1)
#define NIC_REG_TX_CHAN	     0x008
#define NIC_REG_RX_BUSY	     0x00C
#define NIC_REG_RSS_CTRL     0x010
#define NIC_REG_RSS_KEY	     0x014
#define NIC_REG_RETA	     0x03C
#define NIC_REG_MAC_LO	     0x04C
#define NIC_REG_MAC_HI	     0x050
#define NIC_REG_MC_HASH_LO   0x054
#define NIC_REG_MC_HASH_HI   0x058
#define NIC_REG_FILTER	     0x05C
#define NIC_FILTER_PROMISC   BIT(0)
#define NIC_FILTER_ALLMULTI  BIT(1)
#define NIC_MC_HASH_SHIFT    26
#define NIC_REG_PAUSE	     0x060
#define NIC_PAUSE_RX	     BIT(0)
#define NIC_PAUSE_TX	     BIT(1)
#define NIC_REG_VLAN	     0x064
#define NIC_VLAN_STRIP	     BIT(0)
#define NIC_REG_STATUS	     0x080
#define NIC_REG_RX_OVERFLOW  0x084
#define NIC_REG_RX_CRC	     0x088
#define NIC_REG_RX_PCS	     0x08C
#define NIC_REG_RX_UNDERSIZE 0x090
#define NIC_REG_RX_FILTER    0x094
#define NIC_REG_RX_PAUSE     0x098
#define NIC_REG_TX_PAUSE     0x09C
#define NIC_REG_FLOW_TUPLE   0x0A0
#define NIC_REG_FLOW_CMD     0x0C4
#define FLOW_CMD_CHAN_SHIFT  8
#define FLOW_CMD_PROTO_SHIFT 16
#define FLOW_CMD_V6	     BIT(29)
#define FLOW_CMD_FLUSH	     BIT(30)
#define FLOW_CMD_VALID	     BIT(31)
#define NIC_FLOW_ENTRIES     256
#define NIC_FLOW_TUPLE_LEN   36
#define NIC_STATUS_RX_LOCKED BIT(0)
#define RSS_CTRL_CHAN_SHIFT  8
#define RSS_CTRL_CHAN_MASK   (0xFU << RSS_CTRL_CHAN_SHIFT)
#define NIC_RETA_SIZE	     64
#define NIC_RETA_ENTRY_BITS  2
#define NIC_RETA_PER_WORD    (32 / NIC_RETA_ENTRY_BITS)
#define NIC_RSS_KEY_LEN	     40
#define LINK_POLL_PERIOD     HZ
#define TX_STALL_TICKS	     2

#define ETH_RX_HASH_NONE 0
#define ETH_RX_HASH_L3	 1
#define ETH_RX_HASH_L4	 2
#define ETH_RX_META_VLAN BIT(0)

struct eth_rx_meta {
	__le32 hash;
	__sum16 csum;
	u8 hash_type;
	u8 rx_queue;
	__le16 vlan_tci;
	u8 flags;
	u8 rsvd[21];
};

static_assert(sizeof(struct eth_rx_meta) == 32);

// Sent as the first descriptor of every TX frame; layout matches hw/common/pkg/tx_meta_pkg.sv.
struct eth_tx_meta {
	u8 flags;
	u8 rsvd0;
	__le16 csum_start;
	__le16 csum_offset;
	__le16 frame_len;
	// TSO only
	__le16 mss;
	u8 hdr_len;
	u8 l3_pos;
	__le16 ip_id;
	__le16 ip_csum_base;
	__le32 tcp_seq;
	u8 tcp_flags;
	u8 rsvd1;
	// Pseudo-header sum without the length
	__le16 tcp_csum_seed;
	__le16 vlan_tci;
	u8 rsvd[6];
} __packed;

static_assert(sizeof(struct eth_tx_meta) == 32);

struct xdma_rx_buffer_info {
	// The page_pool page posted to the device.
	struct page* page;
	// The DMA (bus) address the device writes the frame to.
	dma_addr_t dma;
};

struct xdma_tx_buffer_info {
	// Set on the last descriptor of a frame only.
	struct sk_buff* skb;
	// The DMA (bus) address of this descriptor's fragment.
	dma_addr_t dma;
	// Length of the DMA mapped fragment.
	u32 dma_len;
	// Mapped with skb_frag_dma_map rather than dma_map_single.
	bool is_page;
	// Points at the ring's coherent metadata array; nothing to unmap.
	bool is_meta;
};

// One per RX queue so the queues' NAPI contexts never share a counter
struct eth_rx_stats {
	u64 packets;
	u64 bytes;
	u64 errors;
	u64 dropped;
	struct u64_stats_sync syncp;
};

struct eth_tx_stats {
	u64 packets;
	u64 bytes;
	u64 dropped;
	struct u64_stats_sync syncp;
};

struct xdma_rx_ring {
	struct napi_struct napi;

	struct device* dev;
	struct net_device* net_dev;
	// Pointer to the virtual address of the hardware descriptor ring.
	struct xdma_desc* hw_desc_ring_virt;
	struct xdma_result* hw_res_ring_virt;

	// The physical (bus) address of the hardware ring (given to XDMA).
	dma_addr_t hw_desc_ring_phys;
	dma_addr_t hw_res_ring_phys;

	// Pointer to our parallel software descriptor ring.
	struct xdma_rx_buffer_info* sw_ring;

	// Recycles DMA mapped RX pages. Exists while the interface is up.
	struct page_pool* page_pool;

	// Total number of descriptors in the ring (e.g., 256).
	u32 count;

	// Size of these buffer length
	u32 buffer_len;

	// Order of each page_pool page; sized from the MTU at open
	u32 page_order;

	// Driver's "Clean" Index: Next desc to check for a completed packet.
	u32 driver_ci;
	// Driver's "Producer" Index: Next slot to post a new, empty buffer.
	u32 driver_pi;
	// Frames fit one buffer, so drop results through the next EOP after a !EOP one
	bool discard;

	// Handle to the XDMA engine for this ring.
	struct xdma_engine* c2h_engine;

	// RX queue index within the netdev
	u16 queue;
	char irq_name[IFNAMSIZ + 8];

	// Lives in the netdev so it outlives the ring across ethtool -L
	struct eth_rx_stats* stats;
};

struct xdma_tx_ring {
	struct device* dev;
	struct net_device* net_dev;

	// Used to handle interrupts from driver after sending packets
	struct napi_struct napi;

	// HW descriptor ring for H2C
	struct xdma_desc* hw_desc_ring_virt;
	dma_addr_t hw_desc_ring_phys;

	// Where the hw writes the completed descriptor count
	struct xdma_poll_wb* hw_wb_compl_virt;
	dma_addr_t hw_wb_compl_phys;

	// Pointer to our parallel software descriptor ring.
	struct xdma_tx_buffer_info* sw_ring;

	// One metadata slot per descriptor, indexed like the descriptor ring.
	struct eth_tx_meta* meta_virt;
	dma_addr_t meta_phys;

	// producer/consumer indices; xmit only writes driver_pi, NAPI only writes driver_ci
	// Index to place transfer packet from CPU
	u32 driver_pi;
	// Index of packet owned by device for transfer
	u32 driver_ci;

	// Keept track of previous descriptor completed count by hardware
	u32 last_hw_completed;

	// Descriptors filled but not yet granted to the engine as credits
	u32 pending_desc;

	// The link timer's last look at driver_ci, to catch a TX path that stops taking frames
	u32 stall_ci;
	u32 stall_ticks;

	// Handle to the XDMA engine for this ring.
	struct xdma_engine* h2c_engine;

	// TX queue index within the netdev
	u16 queue;
	char irq_name[IFNAMSIZ + 8];

	// Lives in the netdev so it outlives the ring across ethtool -L
	struct eth_tx_stats* stats;
};

struct eth_pci_dev;

// One hw flow table slot, keyed by the frame's addrs and ports as the hw parses them
struct eth_flow {
	u8 addr_ports[NIC_FLOW_TUPLE_LEN];
	u8 l4_proto;
	bool ip_v6;
	bool valid;
	// Added with ethtool -N: aRFS and expiry leave it alone, and it survives close
	bool manual;
	u16 rxq;
	u32 flow_id;
};

struct net_device_priv {
	unsigned long magic;
	struct pci_dev* pdev;
	struct xdma_dev* xdev;
	struct net_device* net_dev;
	struct eth_pci_dev* epdev;

	struct xdma_rx_ring* rx_rings[ETH_MAX_RX_QUEUES];
	struct xdma_tx_ring* tx_rings[ETH_MAX_TX_QUEUES];

	// SFP port
	int port;

	// RX queue q uses C2H channel rx_chans[q]
	u8 rx_chans[ETH_MAX_RX_QUEUES];
	int num_rx_queues;
	struct eth_rx_stats rx_stats[ETH_MAX_RX_QUEUES];

	// TX queue q uses H2C channel tx_chans[q] and pairs with RX queue q
	u8 tx_chans[ETH_MAX_TX_QUEUES];
	int num_tx_queues;
	struct eth_tx_stats tx_stats[ETH_MAX_TX_QUEUES];

	// RETA entries are RX queue indices; the hw copy holds their C2H channels
	u32 reta[NIC_RETA_SIZE];
	u8 rss_key[NIC_RSS_KEY_LEN];

	// This port's nic_regs block
	void __iomem* regs;

	// Polls rx_locked to drive the carrier while the interface is up
	struct timer_list link_timer;

	struct work_struct reset_task;

	// Mirrors the hw flow table; aRFS fills it from softirq
	spinlock_t flow_lock;
	struct eth_flow flows[NIC_FLOW_ENTRIES];
};

struct eth_pci_dev {
	struct xdma_dev* xdev;
	int num_ports;
	struct net_device* net_devs[ETH_MAX_PORTS];

	// C2H channels no port owns; changed under rtnl_lock after probe
	unsigned long free_rx_chans;
	unsigned long free_tx_chans;
};

// eth_netdev.c — NAPI poll callbacks (needed by ring files for netif_napi_add)
int rx_napi_poll(struct napi_struct* napi, int weight);
int tx_napi_poll(struct napi_struct* napi, int weight);

// eth_rx_ring.c
int rx_ring_init(struct net_device_priv* xndev, u16 queue);
void rx_ring_free(struct xdma_rx_ring* rx_ring);
int rx_ring_size_buffers(struct xdma_rx_ring* rx_ring);
int stop_rx_sgdma(struct xdma_rx_ring* rx_ring);
void free_rx_pages(struct xdma_rx_ring* rx_ring);
void rx_xdma_desc_set(struct xdma_rx_ring* rx_ring, u32 idx, dma_addr_t dma, int len);
int configure_rx(struct xdma_rx_ring* rx_ring);
void rx_ring_down(struct xdma_rx_ring* rx_ring);

// eth_tx_ring.c
int tx_ring_init(struct net_device_priv* xndev, u16 queue);
void tx_ring_free(struct xdma_tx_ring* tx_ring);
int stop_tx_sgdma(struct xdma_tx_ring* tx_ring);
void tx_xdma_desc_set(struct xdma_desc* hw_desc_ring_virt, dma_addr_t dma, int len, bool eop);
int configure_tx(struct xdma_tx_ring* tx_ring);

// eth_netdev.c
extern const struct net_device_ops netdev_ops;
int eth_open(struct net_device* net_dev);
int eth_close(struct net_device* net_dev);
int eth_set_queues_live(struct net_device_priv* xndev, int count);
void eth_datapath_reset(struct net_device_priv* xndev, bool assert);
void eth_reset_task(struct work_struct* work);
void eth_mac_write(struct net_device_priv* xndev);
void eth_vlan_write(struct net_device_priv* xndev, netdev_features_t features);

// eth_ethtool.c
extern const struct ethtool_ops eth_ethtool_ops;
void eth_rss_init(struct net_device_priv* xndev);
void eth_rx_chans_write(struct net_device_priv* xndev, bool enable);
void eth_tx_chans_write(struct net_device_priv* xndev, bool enable);
int eth_set_rx_queues(struct net_device_priv* xndev, int count);
int eth_set_tx_queues(struct net_device_priv* xndev, int count);

// eth_flow.c
u8 eth_flow_idx(const struct eth_flow* flow);
bool eth_flow_same_key(const struct eth_flow* a, const struct eth_flow* b);
int eth_flow_write(struct net_device_priv* xndev, u8 idx, const struct eth_flow* flow);
void eth_flow_flush(struct net_device_priv* xndev, bool manual);
void eth_flow_restore(struct net_device_priv* xndev);
void eth_flow_init(struct net_device_priv* xndev);

// eth_arfs.c
void eth_flow_expire(struct net_device_priv* xndev);
int eth_rx_rmap_init(struct net_device_priv* xndev);
void eth_rx_rmap_free(struct net_device_priv* xndev);
int eth_rx_flow_steer(struct net_device* net_dev, const struct sk_buff* skb, u16 rxq, u32 flow_id);

#endif
