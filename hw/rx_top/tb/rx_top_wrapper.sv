module rx_top_wrapper
  import rss_pkg::*;
  import mac_filter_pkg::mac_filter_cfg_t;
  import pause_pkg::*;
#(
  parameter int DIN_W        = 64,
  parameter int M_AXI_W      = 256,
  parameter int GOOD_COUNT   = 1,
  parameter int BAD_COUNT    = 8,
  parameter int BITSLIP_WAIT = 3,
  parameter int FIFO_DEPTH   = 64,
  parameter int DROP_COUNT_W = 32
) (
  input  logic                                  eth_clk,
  input  logic                                  eth_rst,
  input  logic                                  axi_clk,
  input  logic                                  axi_rst,
  input  logic [DIN_W-1:0]                      raw_data_i,
  input  logic                                  raw_valid_i,

  input  logic [RSS_KEY_W-1:0]                  rss_key_i,
  input  logic                                  udp_ports_en_i,
  input  logic [RETA_SIZE-1:0][RSS_QUEUE_W-1:0] reta_i,
  input  logic [$bits(mac_filter_cfg_t)-1:0]    filter_cfg_i,
  input  logic [$bits(pause_cfg_t)-1:0]         pause_cfg_i,
  input  logic                                  vlan_strip_i,

  output logic                                  paused_o,
  output logic                                  pause_valid_o,
  input  logic                                  pause_ready_i,
  output logic [PAUSE_QUANTA_W-1:0]             pause_quanta_o,

  output logic                                  locked_o,
  output logic                                  bitslip_o,

  output logic [DROP_COUNT_W-1:0]               overflow_drops_o,
  output logic [DROP_COUNT_W-1:0]               crc_drops_o,
  output logic [DROP_COUNT_W-1:0]               pcs_drops_o,
  output logic [DROP_COUNT_W-1:0]               undersize_drops_o,
  output logic [DROP_COUNT_W-1:0]               filter_drops_o,
  output logic [DROP_COUNT_W-1:0]               pause_rx_o,
  output logic [DROP_COUNT_W-1:0]               pause_tx_o
);

  axi_stream_if #(.DATA_W(M_AXI_W)) m_axi ();

  rx_top #(
      .DIN_W       (DIN_W),
      .GOOD_COUNT  (GOOD_COUNT),
      .BAD_COUNT   (BAD_COUNT),
      .BITSLIP_WAIT(BITSLIP_WAIT),
      .FIFO_DEPTH  (FIFO_DEPTH),
      .DROP_COUNT_W(DROP_COUNT_W)
  ) rx_top_inst (
      .eth_clk          (eth_clk),
      .eth_rst          (eth_rst),
      .axi_clk          (axi_clk),
      .axi_rst          (axi_rst),
      .raw_data_i       (raw_data_i),
      .raw_valid_i      (raw_valid_i),
      .rss_key_i        (rss_key_i),
      .udp_ports_en_i   (udp_ports_en_i),
      .reta_i           (reta_i),
      .cfg_rst          (eth_rst),
      .flow_cmd_valid_i (1'b0),
      .flow_cmd_i       ('0),
      .filter_cfg_i     (filter_cfg_i),
      .pause_cfg_i      (pause_cfg_i),
      .vlan_strip_i     (vlan_strip_i),
      .paused_o         (paused_o),
      .pause_valid_o    (pause_valid_o),
      .pause_ready_i    (pause_ready_i),
      .pause_quanta_o   (pause_quanta_o),
      .locked_o         (locked_o),
      .bitslip_o        (bitslip_o),
      .overflow_drops_o (overflow_drops_o),
      .crc_drops_o      (crc_drops_o),
      .pcs_drops_o      (pcs_drops_o),
      .undersize_drops_o(undersize_drops_o),
      .filter_drops_o   (filter_drops_o),
      .pause_rx_o       (pause_rx_o),
      .pause_tx_o       (pause_tx_o),
      .pcs_stream_o     (),
      .crc_drop_o       (),
      .fifo_cancel_o    (),
      .queue_o          (),
      .m_axi            (m_axi)
  );

endmodule
