package nic_regs_pkg;
  import rss_pkg::*;
  import mac_filter_pkg::MC_HASH_SIZE;

  localparam int NIC_PORTS              = 2;
  localparam int NIC_PORT_W             = $clog2(NIC_PORTS);

  localparam int NIC_REGS_DATA_W        = 32;
  localparam int NIC_REGS_WORD_BYTES    = NIC_REGS_DATA_W / 8;
  localparam int NIC_REGS_ADDR_W        = 12;
  localparam int NIC_REGS_PORT_ADDR_W   = 10;
  localparam int NIC_REGS_PORT_SEL_W    = NIC_REGS_ADDR_W - NIC_REGS_PORT_ADDR_W;
  localparam int NIC_REGS_PORT_STRIDE   = 1 << NIC_REGS_PORT_ADDR_W;
  localparam int NIC_REGS_IDX_W         = NIC_REGS_PORT_ADDR_W - 2;

  localparam logic [NIC_REGS_DATA_W-1:0] NIC_REGS_VERSION = 32'h0001_0000;

  localparam int RSS_KEY_WORDS          = RSS_KEY_W / NIC_REGS_DATA_W;
  localparam int RETA_WORDS             = RETA_SIZE * RSS_QUEUE_W / NIC_REGS_DATA_W;
  localparam int MAC_WORDS              = 2;
  localparam int MC_HASH_WORDS          = MC_HASH_SIZE / NIC_REGS_DATA_W;
  localparam int RX_CFG_WORDS           = 1 + RSS_KEY_WORDS + RETA_WORDS + MAC_WORDS + MC_HASH_WORDS + 3;
  localparam int RSS_CTRL_UDP_PORTS_BIT = 0;
  localparam int FILTER_PROMISC_BIT     = 0;
  localparam int FILTER_ALLMULTI_BIT    = 1;
  localparam int PAUSE_RX_BIT           = 0;
  localparam int PAUSE_TX_BIT           = 1;
  localparam int VLAN_STRIP_BIT         = 0;
  localparam int RSS_CTRL_CHAN_OFF      = 8;
  localparam int NIC_RX_CHANNELS        = RSS_MAX_QUEUES;
  localparam int NIC_TX_CHANNELS        = 4;

  localparam int REG_VERSION_OFF        = 'h000;
  localparam int REG_RESET_OFF          = 'h004;
  localparam int RESET_TX_BIT           = 0;
  localparam int RESET_RX_BIT           = 1;
  localparam int RESET_W                = 2;
  localparam int REG_TX_CHAN_OFF        = 'h008;
  localparam int REG_RX_BUSY_OFF        = 'h00C;
  localparam int REG_RSS_CTRL_OFF       = 'h010;
  localparam int REG_RSS_KEY_OFF        = REG_RSS_CTRL_OFF + NIC_REGS_WORD_BYTES;
  localparam int REG_RETA_OFF           = REG_RSS_KEY_OFF + RSS_KEY_WORDS * NIC_REGS_WORD_BYTES;
  localparam int REG_MAC_OFF            = REG_RETA_OFF + RETA_WORDS * NIC_REGS_WORD_BYTES;
  localparam int REG_MC_HASH_OFF        = REG_MAC_OFF + MAC_WORDS * NIC_REGS_WORD_BYTES;
  localparam int REG_FILTER_OFF         = REG_MC_HASH_OFF + MC_HASH_WORDS * NIC_REGS_WORD_BYTES;
  localparam int REG_PAUSE_OFF          = REG_FILTER_OFF + NIC_REGS_WORD_BYTES;
  localparam int REG_VLAN_OFF           = REG_PAUSE_OFF + NIC_REGS_WORD_BYTES;
  localparam int REG_TX_STATE_OFF       = 'h068;
  localparam int REG_STATUS_OFF         = 'h080;
  localparam int REG_RX_COUNTERS_OFF    = REG_STATUS_OFF + NIC_REGS_WORD_BYTES;
  localparam int RX_COUNTERS_WORDS      = 7;

  localparam int FLOW_TUPLE_WORDS       = RSS_TUPLE_W / NIC_REGS_DATA_W;
  localparam int REG_FLOW_TUPLE_OFF     = 'h0A0;
  localparam int REG_FLOW_CMD_OFF       = REG_FLOW_TUPLE_OFF + FLOW_TUPLE_WORDS * NIC_REGS_WORD_BYTES;
  localparam int FLOW_CMD_IDX_OFF       = 0;
  localparam int FLOW_CMD_CHAN_OFF      = 8;
  localparam int FLOW_CMD_PROTO_OFF     = 16;
  localparam int FLOW_CMD_V6_BIT        = 29;
  localparam int FLOW_CMD_FLUSH_BIT     = 30;
  localparam int FLOW_CMD_VALID_BIT     = 31;

  typedef struct packed {
    logic [NIC_REGS_DATA_W-1:0]                    vlan;
    logic [NIC_REGS_DATA_W-1:0]                    pause;
    logic [NIC_REGS_DATA_W-1:0]                    filter;
    logic [MC_HASH_WORDS-1:0][NIC_REGS_DATA_W-1:0] mc_hash;
    logic [MAC_WORDS-1:0][NIC_REGS_DATA_W-1:0]     mac;
    logic [RETA_SIZE-1:0][RSS_QUEUE_W-1:0]         reta;
    logic [RSS_KEY_WORDS-1:0][NIC_REGS_DATA_W-1:0] key;
    logic [NIC_REGS_DATA_W-1:0]                    ctrl;
  } rx_cfg_regs_t;

  typedef logic [RX_CFG_WORDS-1:0][NIC_REGS_DATA_W-1:0] rx_cfg_words_t;

  typedef logic [NIC_RX_CHANNELS-1:0] rx_chan_mask_t;
  typedef logic [NIC_TX_CHANNELS-1:0] tx_chan_mask_t;

  typedef struct packed {
    logic          port_ready;
    logic          port_valid;
    tx_chan_mask_t h2c_ready;
    tx_chan_mask_t h2c_valid;
    tx_chan_mask_t lock;
  } tx_state_t;

  typedef union packed {
    rx_cfg_regs_t  regs;
    rx_cfg_words_t words;
  } rx_cfg_t;

  typedef struct packed {
    logic sfp_tx_fault;
    logic sfp_los;
    logic sfp_mod_def0;
    logic qpll_lock;
    logic gt_powergood;
    logic tx_reset_done;
    logic rx_reset_done;
    logic rx_locked;
  } nic_status_t;

  typedef struct packed {
    logic [NIC_REGS_DATA_W-1:0] pause_tx;
    logic [NIC_REGS_DATA_W-1:0] pause_rx;
    logic [NIC_REGS_DATA_W-1:0] filter;
    logic [NIC_REGS_DATA_W-1:0] undersize;
    logic [NIC_REGS_DATA_W-1:0] pcs;
    logic [NIC_REGS_DATA_W-1:0] crc;
    logic [NIC_REGS_DATA_W-1:0] overflow;
  } rx_counters_t;

  typedef logic [RX_COUNTERS_WORDS-1:0][NIC_REGS_DATA_W-1:0] rx_counters_words_t;

  typedef logic [FLOW_TUPLE_WORDS-1:0][NIC_REGS_DATA_W-1:0] flow_tuple_words_t;

endpackage
