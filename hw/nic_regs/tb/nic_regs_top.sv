module nic_regs_top
  import rss_pkg::*;
  import nic_regs_pkg::*;
  import mac_filter_pkg::mac_filter_cfg_t;
  import pause_pkg::pause_cfg_t;
(
  input  logic                               axi_clk,
  input  logic                               axi_rst,
  input  logic                               eth_clk,
  input  logic                               eth_rst,

  input  logic [31:0]                        s_axil_awaddr,
  input  logic [2:0]                         s_axil_awprot,
  input  logic                               s_axil_awvalid,
  output logic                               s_axil_awready,
  input  logic [31:0]                        s_axil_wdata,
  input  logic [3:0]                         s_axil_wstrb,
  input  logic                               s_axil_wvalid,
  output logic                               s_axil_wready,
  output logic [1:0]                         s_axil_bresp,
  output logic                               s_axil_bvalid,
  input  logic                               s_axil_bready,
  input  logic [31:0]                        s_axil_araddr,
  input  logic [2:0]                         s_axil_arprot,
  input  logic                               s_axil_arvalid,
  output logic                               s_axil_arready,
  output logic [31:0]                        s_axil_rdata,
  output logic [1:0]                         s_axil_rresp,
  output logic                               s_axil_rvalid,
  input  logic                               s_axil_rready,

  input  logic [NIC_PORTS-1:0]               rx_busy_i,
  output logic [RSS_KEY_W-1:0]               rss_key_o,
  output logic                               udp_ports_en_o,
  output logic [RETA_SIZE*RSS_QUEUE_W-1:0]   reta_o,
  output rx_chan_mask_t                      rx_chan_mask_o,
  output logic                               vlan_strip_o,
  output logic                               flow_cmd_valid_o,
  output logic [$bits(flow_cmd_t)-1:0]       flow_cmd_o,
  output logic [NIC_PORTS-1:0]               tx_rst_o,
  output logic [NIC_PORTS-1:0]               rx_rst_o,
  output tx_chan_mask_t                      tx_chan_mask_o,
  output logic [$bits(mac_filter_cfg_t)-1:0] filter_cfg_o,
  output logic [$bits(pause_cfg_t)-1:0]      pause_cfg_o
);

  axi4_lite_if s_axil ();

  logic [NIC_PORTS-1:0][RSS_KEY_W-1:0]                  rss_key;
  logic [NIC_PORTS-1:0]                                 udp_ports_en;
  logic [NIC_PORTS-1:0][RETA_SIZE-1:0][RSS_QUEUE_W-1:0] reta;
  rx_chan_mask_t [NIC_PORTS-1:0]                        rx_chan_mask;
  logic [NIC_PORTS-1:0]                                 vlan_strip;
  logic [NIC_PORTS-1:0]                                 flow_cmd_valid;
  flow_cmd_t [NIC_PORTS-1:0]                            flow_cmd;
  tx_chan_mask_t [NIC_PORTS-1:0]                        tx_chan_mask;
  mac_filter_cfg_t [NIC_PORTS-1:0]                      filter_cfg;
  pause_cfg_t [NIC_PORTS-1:0]                           pause_cfg;

  always_comb begin
    s_axil.awaddr  = s_axil_awaddr;
    s_axil.awprot  = s_axil_awprot;
    s_axil.awvalid = s_axil_awvalid;
    s_axil.wdata   = s_axil_wdata;
    s_axil.wstrb   = s_axil_wstrb;
    s_axil.wvalid  = s_axil_wvalid;
    s_axil.bready  = s_axil_bready;
    s_axil.araddr  = s_axil_araddr;
    s_axil.arprot  = s_axil_arprot;
    s_axil.arvalid = s_axil_arvalid;
    s_axil.rready  = s_axil_rready;
  end

  nic_regs nic_regs_inst (
      .axi_clk         (axi_clk),
      .axi_rst         (axi_rst),
      .s_axil          (s_axil),
      .eth_clk         ({NIC_PORTS{eth_clk}}),
      .eth_rst         ({NIC_PORTS{eth_rst}}),
      .status_i        ('0),
      .rx_counters_i   ('0),
      .rx_busy_i       (rx_busy_i),
      .tx_state_i      ('0),
      .rss_key_o       (rss_key),
      .udp_ports_en_o  (udp_ports_en),
      .reta_o          (reta),
      .rx_chan_mask_o  (rx_chan_mask),
      .vlan_strip_o    (vlan_strip),
      .flow_cmd_valid_o(flow_cmd_valid),
      .flow_cmd_o      (flow_cmd),
      .tx_rst_o        (tx_rst_o),
      .rx_rst_o        (rx_rst_o),
      .tx_chan_mask_o  (tx_chan_mask),
      .filter_cfg_o    (filter_cfg),
      .pause_cfg_o     (pause_cfg)
  );

  always_comb begin
    s_axil_awready = s_axil.awready;
    s_axil_wready  = s_axil.wready;
    s_axil_bresp   = s_axil.bresp;
    s_axil_bvalid  = s_axil.bvalid;
    s_axil_arready = s_axil.arready;
    s_axil_rdata   = s_axil.rdata;
    s_axil_rresp   = s_axil.rresp;
    s_axil_rvalid  = s_axil.rvalid;
    rss_key_o      = rss_key[0];
    udp_ports_en_o = udp_ports_en[0];
    reta_o         = reta[0];
    rx_chan_mask_o   = rx_chan_mask[0];
    vlan_strip_o     = vlan_strip[0];
    flow_cmd_valid_o = flow_cmd_valid[0];
    flow_cmd_o       = flow_cmd[0];
    tx_chan_mask_o   = tx_chan_mask[0];
    filter_cfg_o     = filter_cfg[0];
    pause_cfg_o      = pause_cfg[0];
  end

endmodule
