module nic_top
  import rss_pkg::*;
  import nic_regs_pkg::*;
  import rx_meta_pkg::RX_META_BYTE_W;
  import mac_filter_pkg::mac_filter_cfg_t;
  import pause_pkg::*;
#(
  parameter int SCRAMBLER_BYPASS = 0
) (
  input  logic       diff_100mhz_clk_p,
  input  logic       diff_100mhz_clk_n,

  input  logic       sfp_mgt_clk_p,
  input  logic       sfp_mgt_clk_n,

  input  logic       sfp_1_rxp,
  input  logic       sfp_1_rxn,
  output logic       sfp_1_txp,
  output logic       sfp_1_txn,

  input  logic       sfp_1_mod_def_0,
  input  logic       sfp_1_tx_fault,
  input  logic       sfp_1_los,
  output logic       sfp_1_led,

  input  logic       sfp_2_rxp,
  input  logic       sfp_2_rxn,
  output logic       sfp_2_txp,
  output logic       sfp_2_txn,

  input  logic       sfp_2_mod_def_0,
  input  logic       sfp_2_tx_fault,
  input  logic       sfp_2_los,
  output logic       sfp_2_led,

  input  logic [7:0] pci_express_x8_rxn,
  input  logic [7:0] pci_express_x8_rxp,
  output logic [7:0] pci_express_x8_txn,
  output logic [7:0] pci_express_x8_txp,
  input  logic       pcie_perstn,
  input  logic       pcie_refclk_clk_p,
  input  logic       pcie_refclk_clk_n,

  output logic       led_g
);

  localparam int AXI_DATA_W = 256;
  localparam int GT_DATA_W  = 64;

  localparam int AXI_MASK_W = AXI_DATA_W / 8;

  axi_stream_if #(.DATA_W(AXI_DATA_W)) rx_axi_stream  [NIC_PORTS] ();
  axi_stream_if #(.DATA_W(AXI_DATA_W)) c2h_axi_stream [NIC_RX_CHANNELS] ();
  axi_stream_if #(.DATA_W(AXI_DATA_W)) h2c_axi_stream [NIC_TX_CHANNELS] ();
  axi_stream_if #(.DATA_W(AXI_DATA_W)) tx_axi_stream  [NIC_PORTS] ();
  axi4_lite_if                         nic_axil ();

  logic [NIC_PORTS-1:0][RSS_KEY_W-1:0]                  rss_key;
  logic [NIC_PORTS-1:0]                                 udp_ports_en;
  logic [NIC_PORTS-1:0][RETA_SIZE-1:0][RSS_QUEUE_W-1:0] reta;
  logic [NIC_PORTS-1:0]                                 cfg_eth_rst;
  rx_chan_mask_t [NIC_PORTS-1:0]                        rx_chan_mask;
  logic [NIC_PORTS-1:0]                                 vlan_strip;
  logic [NIC_PORTS-1:0]                                 rx_busy;
  logic [NIC_PORTS-1:0]                                 flow_cmd_valid;
  flow_cmd_t [NIC_PORTS-1:0]                            flow_cmd;
  logic [NIC_PORTS-1:0]                                 tx_soft_rst;
  logic [NIC_PORTS-1:0]                                 rx_soft_rst;
  tx_chan_mask_t [NIC_PORTS-1:0]                        tx_chan_mask;

  logic [NIC_TX_CHANNELS-1:0][AXI_DATA_W-1:0]           h2c_data;
  logic [NIC_TX_CHANNELS-1:0][AXI_MASK_W-1:0]           h2c_mask;
  tx_chan_mask_t                                        h2c_last;
  tx_chan_mask_t                                        h2c_valid;
  tx_chan_mask_t                                        h2c_ready;
  logic [NIC_PORTS-1:0][AXI_DATA_W-1:0]                 port_tx_data;
  logic [NIC_PORTS-1:0][AXI_MASK_W-1:0]                 port_tx_mask;
  logic [NIC_PORTS-1:0]                                 port_tx_last;
  logic [NIC_PORTS-1:0]                                 port_tx_valid;
  logic [NIC_PORTS-1:0]                                 port_tx_ready;
  tx_chan_mask_t [NIC_PORTS-1:0]                        tx_lock;
  tx_state_t [NIC_PORTS-1:0]                            tx_state_d;
  tx_state_t [NIC_PORTS-1:0]                            tx_state_q;

  logic [NIC_PORTS-1:0][AXI_DATA_W-1:0]                 port_rx_data;
  logic [NIC_PORTS-1:0][AXI_MASK_W-1:0]                 port_rx_mask;
  logic [NIC_PORTS-1:0]                                 port_rx_last;
  logic [NIC_PORTS-1:0]                                 port_rx_valid;
  logic [NIC_PORTS-1:0]                                 port_rx_ready;
  logic [NIC_PORTS-1:0][RX_META_BYTE_W-1:0]             port_rx_queue;
  logic [NIC_RX_CHANNELS-1:0][AXI_DATA_W-1:0]           c2h_data;
  logic [NIC_RX_CHANNELS-1:0][AXI_MASK_W-1:0]           c2h_mask;
  logic [NIC_RX_CHANNELS-1:0]                           c2h_last;
  logic [NIC_RX_CHANNELS-1:0]                           c2h_valid;
  logic [NIC_RX_CHANNELS-1:0]                           c2h_ready;

  logic                 freerun_clk;
  logic                 mgtrefclk_227;

  logic [7:0]           por_count_d;
  logic [7:0]           por_count_q = '0;
  logic                 freerun_rst_d;
  logic                 freerun_rst_q = 1'b1;

  logic                 axi_aclk;
  logic                 axi_aresetn;
  logic                 axi_rst;
  logic                 pcie_link_up;

  logic                 qpll0_clk;
  logic                 qpll0_refclk;
  logic                 qpll0_lock;

  logic [NIC_PORTS-1:0]                 tx_usrclk;
  logic [NIC_PORTS-1:0]                 rx_usrclk;
  logic [NIC_PORTS-1:0]                 tx_userclk_active;
  logic [NIC_PORTS-1:0]                 rx_userclk_active;
  logic [NIC_PORTS-1:0]                 gt_powergood;
  logic [NIC_PORTS-1:0]                 tx_reset_done;
  logic [NIC_PORTS-1:0]                 rx_reset_done;
  logic [NIC_PORTS-1:0]                 rx_cdr_stable;

  logic [NIC_PORTS-1:0][GT_DATA_W-1:0]  gt_tx_data;
  logic [NIC_PORTS-1:0][GT_DATA_W-1:0]  gt_rx_data;
  logic [NIC_PORTS-1:0]                 rx_locked;
  logic [NIC_PORTS-1:0]                 rx_bitslip;
  logic [NIC_PORTS-1:0]                 rx_watchdog_rst;

  rx_counters_t [NIC_PORTS-1:0]         rx_counters;
  mac_filter_cfg_t [NIC_PORTS-1:0]      filter_cfg;
  pause_cfg_t  [NIC_PORTS-1:0]          pause_cfg;
  nic_status_t [NIC_PORTS-1:0]          status;
  logic [NIC_PORTS-1:0]                 sfp_mod_def0;
  logic [NIC_PORTS-1:0]                 sfp_los;
  logic [NIC_PORTS-1:0]                 sfp_tx_fault;

  logic [NIC_PORTS-1:0]                 rx_eth_rst;
  logic [NIC_PORTS-1:0]                 rx_axi_rst;
  logic [NIC_PORTS-1:0]                 tx_eth_rst;
  logic [NIC_PORTS-1:0]                 tx_axi_rst;

  IBUFDS sysclk_buf_inst (
      .I (diff_100mhz_clk_p),
      .IB(diff_100mhz_clk_n),
      .O (freerun_clk)
  );

  IBUFDS_GTE4 #(
      .REFCLK_EN_TX_PATH (1'b0),
      .REFCLK_HROW_CK_SEL(2'b00),
      .REFCLK_ICNTL_RX   (2'b00)
  ) mgtrefclk_buf_inst (
      .I    (sfp_mgt_clk_p),
      .IB   (sfp_mgt_clk_n),
      .CEB  (1'b0),
      .O    (mgtrefclk_227),
      .ODIV2()
  );

  always_comb begin
    por_count_d   = por_count_q;
    freerun_rst_d = 1'b0;
    if (por_count_q != '1) begin
      por_count_d   = por_count_q + 1'b1;
      freerun_rst_d = 1'b1;
    end
  end

  always_ff @(posedge freerun_clk) begin
    por_count_q   <= por_count_d;
    freerun_rst_q <= freerun_rst_d;
  end

`ifdef SIM_NO_PCIE
  assign axi_aclk            = freerun_clk;
  assign axi_aresetn         = !freerun_rst_q;
  assign pcie_link_up        = 1'b0;
  assign pci_express_x8_txn  = '0;
  assign pci_express_x8_txp  = '0;
  assign nic_axil.awaddr     = '0;
  assign nic_axil.awprot     = '0;
  assign nic_axil.awvalid    = 1'b0;
  assign nic_axil.wdata      = '0;
  assign nic_axil.wstrb      = '0;
  assign nic_axil.wvalid     = 1'b0;
  assign nic_axil.bready     = 1'b1;
  assign nic_axil.araddr     = '0;
  assign nic_axil.arprot     = '0;
  assign nic_axil.arvalid    = 1'b0;
  assign nic_axil.rready     = 1'b1;

  for (genvar c = 0; c < NIC_TX_CHANNELS; c++) begin : g_no_pcie
    assign h2c_axi_stream[c].data  = '0;
    assign h2c_axi_stream[c].mask  = '0;
    assign h2c_axi_stream[c].valid = 1'b0;
    assign h2c_axi_stream[c].last  = 1'b0;
  end

  for (genvar c = 0; c < NIC_RX_CHANNELS; c++) begin : g_no_pcie_c2h
    assign c2h_axi_stream[c].ready = 1'b1;
  end
`else
  design_1_wrapper design_1_wrapper_inst (
      .pci_express_x8_rxn   (pci_express_x8_rxn),
      .pci_express_x8_rxp   (pci_express_x8_rxp),
      .pci_express_x8_txn   (pci_express_x8_txn),
      .pci_express_x8_txp   (pci_express_x8_txp),
      .pcie_perstn          (pcie_perstn),
      .pcie_refclk_clk_n    (pcie_refclk_clk_n),
      .pcie_refclk_clk_p    (pcie_refclk_clk_p),
      .axi_aclk             (axi_aclk),
      .axi_aresetn          (axi_aresetn),
      .user_lnk_up          (pcie_link_up),
      .M_AXIS_H2C_0_0_tdata (h2c_axi_stream[0].data),
      .M_AXIS_H2C_0_0_tkeep (h2c_axi_stream[0].mask),
      .M_AXIS_H2C_0_0_tvalid(h2c_axi_stream[0].valid),
      .M_AXIS_H2C_0_0_tlast (h2c_axi_stream[0].last),
      .M_AXIS_H2C_0_0_tready(h2c_axi_stream[0].ready),
      .S_AXIS_C2H_0_0_tdata (c2h_axi_stream[0].data),
      .S_AXIS_C2H_0_0_tkeep (c2h_axi_stream[0].mask),
      .S_AXIS_C2H_0_0_tvalid(c2h_axi_stream[0].valid),
      .S_AXIS_C2H_0_0_tlast (c2h_axi_stream[0].last),
      .S_AXIS_C2H_0_0_tready(c2h_axi_stream[0].ready),
      .M_AXIS_H2C_1_0_tdata (h2c_axi_stream[1].data),
      .M_AXIS_H2C_1_0_tkeep (h2c_axi_stream[1].mask),
      .M_AXIS_H2C_1_0_tvalid(h2c_axi_stream[1].valid),
      .M_AXIS_H2C_1_0_tlast (h2c_axi_stream[1].last),
      .M_AXIS_H2C_1_0_tready(h2c_axi_stream[1].ready),
      .M_AXIS_H2C_2_0_tdata (h2c_axi_stream[2].data),
      .M_AXIS_H2C_2_0_tkeep (h2c_axi_stream[2].mask),
      .M_AXIS_H2C_2_0_tvalid(h2c_axi_stream[2].valid),
      .M_AXIS_H2C_2_0_tlast (h2c_axi_stream[2].last),
      .M_AXIS_H2C_2_0_tready(h2c_axi_stream[2].ready),
      .M_AXIS_H2C_3_0_tdata (h2c_axi_stream[3].data),
      .M_AXIS_H2C_3_0_tkeep (h2c_axi_stream[3].mask),
      .M_AXIS_H2C_3_0_tvalid(h2c_axi_stream[3].valid),
      .M_AXIS_H2C_3_0_tlast (h2c_axi_stream[3].last),
      .M_AXIS_H2C_3_0_tready(h2c_axi_stream[3].ready),
      .S_AXIS_C2H_1_0_tdata (c2h_axi_stream[1].data),
      .S_AXIS_C2H_1_0_tkeep (c2h_axi_stream[1].mask),
      .S_AXIS_C2H_1_0_tvalid(c2h_axi_stream[1].valid),
      .S_AXIS_C2H_1_0_tlast (c2h_axi_stream[1].last),
      .S_AXIS_C2H_1_0_tready(c2h_axi_stream[1].ready),
      .S_AXIS_C2H_2_0_tdata (c2h_axi_stream[2].data),
      .S_AXIS_C2H_2_0_tkeep (c2h_axi_stream[2].mask),
      .S_AXIS_C2H_2_0_tvalid(c2h_axi_stream[2].valid),
      .S_AXIS_C2H_2_0_tlast (c2h_axi_stream[2].last),
      .S_AXIS_C2H_2_0_tready(c2h_axi_stream[2].ready),
      .S_AXIS_C2H_3_0_tdata (c2h_axi_stream[3].data),
      .S_AXIS_C2H_3_0_tkeep (c2h_axi_stream[3].mask),
      .S_AXIS_C2H_3_0_tvalid(c2h_axi_stream[3].valid),
      .S_AXIS_C2H_3_0_tlast (c2h_axi_stream[3].last),
      .S_AXIS_C2H_3_0_tready(c2h_axi_stream[3].ready),
      .M_AXI_LITE_0_awaddr  (nic_axil.awaddr),
      .M_AXI_LITE_0_awprot  (nic_axil.awprot),
      .M_AXI_LITE_0_awvalid (nic_axil.awvalid),
      .M_AXI_LITE_0_awready (nic_axil.awready),
      .M_AXI_LITE_0_wdata   (nic_axil.wdata),
      .M_AXI_LITE_0_wstrb   (nic_axil.wstrb),
      .M_AXI_LITE_0_wvalid  (nic_axil.wvalid),
      .M_AXI_LITE_0_wready  (nic_axil.wready),
      .M_AXI_LITE_0_bresp   (nic_axil.bresp),
      .M_AXI_LITE_0_bvalid  (nic_axil.bvalid),
      .M_AXI_LITE_0_bready  (nic_axil.bready),
      .M_AXI_LITE_0_araddr  (nic_axil.araddr),
      .M_AXI_LITE_0_arprot  (nic_axil.arprot),
      .M_AXI_LITE_0_arvalid (nic_axil.arvalid),
      .M_AXI_LITE_0_arready (nic_axil.arready),
      .M_AXI_LITE_0_rdata   (nic_axil.rdata),
      .M_AXI_LITE_0_rresp   (nic_axil.rresp),
      .M_AXI_LITE_0_rvalid  (nic_axil.rvalid),
      .M_AXI_LITE_0_rready  (nic_axil.rready)
  );
`endif

  gtwizard_ultrascale_0 gt0_inst (
      .gtwiz_reset_clk_freerun_in        (freerun_clk),
      .gtwiz_reset_all_in                (freerun_rst_q),
      .gtwiz_reset_tx_pll_and_datapath_in(1'b0),
      .gtwiz_reset_tx_datapath_in        (1'b0),
      .gtwiz_reset_rx_pll_and_datapath_in(1'b0),
      .gtwiz_reset_rx_datapath_in        (rx_watchdog_rst[0]),
      .gtwiz_userclk_tx_reset_in         (freerun_rst_q),
      .gtwiz_userclk_rx_reset_in         (freerun_rst_q),
      .gtwiz_userclk_tx_srcclk_out       (),
      .gtwiz_userclk_tx_usrclk_out       (),
      .gtwiz_userclk_tx_usrclk2_out      (tx_usrclk[0]),
      .gtwiz_userclk_tx_active_out       (tx_userclk_active[0]),
      .gtwiz_userclk_rx_srcclk_out       (),
      .gtwiz_userclk_rx_usrclk_out       (),
      .gtwiz_userclk_rx_usrclk2_out      (rx_usrclk[0]),
      .gtwiz_userclk_rx_active_out       (rx_userclk_active[0]),
      .gtrefclk00_in                     (mgtrefclk_227),
      .gtyrxp_in                         (sfp_1_rxp),
      .gtyrxn_in                         (sfp_1_rxn),
      .gtytxp_out                        (sfp_1_txp),
      .gtytxn_out                        (sfp_1_txn),
      .gtwiz_userdata_tx_in              (gt_tx_data[0]),
      .gtwiz_userdata_rx_out             (gt_rx_data[0]),
      .loopback_in                       (3'b000),
      .rxslide_in                        (rx_bitslip[0]),
      .gtpowergood_out                   (gt_powergood[0]),
      .gtwiz_reset_tx_done_out           (tx_reset_done[0]),
      .gtwiz_reset_rx_done_out           (rx_reset_done[0]),
      .gtwiz_reset_rx_cdr_stable_out     (rx_cdr_stable[0]),
      .rxpmaresetdone_out                (),
      .txpmaresetdone_out                (),
      .qpll0lock_out                     (qpll0_lock),
      .qpll0outclk_out                   (qpll0_clk),
      .qpll0outrefclk_out                (qpll0_refclk)
  );

  gtwizard_ultrascale_1 gt1_inst (
      .gtwiz_reset_clk_freerun_in        (freerun_clk),
      .gtwiz_reset_all_in                (freerun_rst_q),
      .gtwiz_reset_tx_pll_and_datapath_in(1'b0),
      .gtwiz_reset_tx_datapath_in        (1'b0),
      .gtwiz_reset_rx_pll_and_datapath_in(1'b0),
      .gtwiz_reset_rx_datapath_in        (rx_watchdog_rst[1]),
      .gtwiz_userclk_tx_reset_in         (freerun_rst_q),
      .gtwiz_userclk_rx_reset_in         (freerun_rst_q),
      .gtwiz_userclk_tx_srcclk_out       (),
      .gtwiz_userclk_tx_usrclk_out       (),
      .gtwiz_userclk_tx_usrclk2_out      (tx_usrclk[1]),
      .gtwiz_userclk_tx_active_out       (tx_userclk_active[1]),
      .gtwiz_userclk_rx_srcclk_out       (),
      .gtwiz_userclk_rx_usrclk_out       (),
      .gtwiz_userclk_rx_usrclk2_out      (rx_usrclk[1]),
      .gtwiz_userclk_rx_active_out       (rx_userclk_active[1]),
      .gtwiz_reset_qpll0lock_in          (qpll0_lock),
      .gtwiz_reset_qpll0reset_out        (),
      .qpll0clk_in                       (qpll0_clk),
      .qpll0refclk_in                    (qpll0_refclk),
      .qpll1clk_in                       (1'b0),
      .qpll1refclk_in                    (1'b0),
      .gtyrxp_in                         (sfp_2_rxp),
      .gtyrxn_in                         (sfp_2_rxn),
      .gtytxp_out                        (sfp_2_txp),
      .gtytxn_out                        (sfp_2_txn),
      .gtwiz_userdata_tx_in              (gt_tx_data[1]),
      .gtwiz_userdata_rx_out             (gt_rx_data[1]),
      .loopback_in                       (3'b000),
      .rxslide_in                        (rx_bitslip[1]),
      .gtpowergood_out                   (gt_powergood[1]),
      .gtwiz_reset_tx_done_out           (tx_reset_done[1]),
      .gtwiz_reset_rx_done_out           (rx_reset_done[1]),
      .gtwiz_reset_rx_cdr_stable_out     (rx_cdr_stable[1]),
      .rxpmaresetdone_out                (),
      .txpmaresetdone_out                ()
  );

  assign axi_rst = !axi_aresetn;

  assign sfp_mod_def0 = {sfp_2_mod_def_0, sfp_1_mod_def_0};
  assign sfp_los      = {sfp_2_los, sfp_1_los};
  assign sfp_tx_fault = {sfp_2_tx_fault, sfp_1_tx_fault};

  nic_regs nic_regs_inst (
      .axi_clk         (axi_aclk),
      .axi_rst         (axi_rst),
      .s_axil          (nic_axil),
      .eth_clk         (rx_usrclk),
      .eth_rst         (cfg_eth_rst),
      .status_i        (status),
      .rx_counters_i   (rx_counters),
      .rx_busy_i       (rx_busy),
      .tx_state_i      (tx_state_q),
      .rss_key_o       (rss_key),
      .udp_ports_en_o  (udp_ports_en),
      .reta_o          (reta),
      .rx_chan_mask_o  (rx_chan_mask),
      .vlan_strip_o    (vlan_strip),
      .flow_cmd_valid_o(flow_cmd_valid),
      .flow_cmd_o      (flow_cmd),
      .tx_rst_o        (tx_soft_rst),
      .rx_rst_o        (rx_soft_rst),
      .tx_chan_mask_o  (tx_chan_mask),
      .filter_cfg_o    (filter_cfg),
      .pause_cfg_o     (pause_cfg)
  );

  for (genvar c = 0; c < NIC_TX_CHANNELS; c++) begin : g_h2c
    always_comb begin
      h2c_data[c]             = h2c_axi_stream[c].data;
      h2c_mask[c]             = h2c_axi_stream[c].mask;
      h2c_last[c]             = h2c_axi_stream[c].last;
      h2c_valid[c]            = h2c_axi_stream[c].valid;
      h2c_axi_stream[c].ready = h2c_ready[c];
    end
  end

  always_comb begin
    for (int p = 0; p < NIC_PORTS; p++) begin
      tx_state_d[p].port_ready = port_tx_ready[p];
      tx_state_d[p].port_valid = port_tx_valid[p];
      tx_state_d[p].h2c_ready  = h2c_ready;
      tx_state_d[p].h2c_valid  = h2c_valid;
      tx_state_d[p].lock       = tx_lock[p];
    end
  end

  always_ff @(posedge axi_aclk) begin
    tx_state_q <= tx_state_d;
  end

  tx_queue_xbar #(
      .DATA_W(AXI_DATA_W)
  ) tx_queue_xbar_inst (
      .clk        (axi_aclk),
      .rst        (tx_axi_rst),
      .data_i     (h2c_data),
      .mask_i     (h2c_mask),
      .last_i     (h2c_last),
      .valid_i    (h2c_valid),
      .ready_o    (h2c_ready),
      .chan_mask_i(tx_chan_mask),
      .busy_o     (),
      .lock_o     (tx_lock),
      .data_o     (port_tx_data),
      .mask_o     (port_tx_mask),
      .last_o     (port_tx_last),
      .valid_o    (port_tx_valid),
      .ready_i    (port_tx_ready)
  );

  for (genvar p = 0; p < NIC_PORTS; p++) begin : g_port_tx
    always_comb begin
      tx_axi_stream[p].data  = port_tx_data[p];
      tx_axi_stream[p].mask  = port_tx_mask[p];
      tx_axi_stream[p].last  = port_tx_last[p];
      tx_axi_stream[p].valid = port_tx_valid[p];
      port_tx_ready[p]       = tx_axi_stream[p].ready;
    end
  end

  for (genvar p = 0; p < NIC_PORTS; p++) begin : g_port_rx
    always_comb begin
      port_rx_data[p]        = rx_axi_stream[p].data;
      port_rx_mask[p]        = rx_axi_stream[p].mask;
      port_rx_last[p]        = rx_axi_stream[p].last;
      port_rx_valid[p]       = rx_axi_stream[p].valid;
      rx_axi_stream[p].ready = port_rx_ready[p];
    end
  end

  rx_queue_xbar #(
      .DATA_W(AXI_DATA_W)
  ) rx_queue_xbar_inst (
      .clk        (axi_aclk),
      .rst        (rx_axi_rst),
      .data_i     (port_rx_data),
      .mask_i     (port_rx_mask),
      .last_i     (port_rx_last),
      .valid_i    (port_rx_valid),
      .ready_o    (port_rx_ready),
      .queue_i    (port_rx_queue),
      .chan_mask_i(rx_chan_mask),
      .busy_o     (rx_busy),
      .data_o     (c2h_data),
      .mask_o     (c2h_mask),
      .last_o     (c2h_last),
      .valid_o    (c2h_valid),
      .ready_i    (c2h_ready)
  );

  for (genvar c = 0; c < NIC_RX_CHANNELS; c++) begin : g_c2h
    always_comb begin
      c2h_axi_stream[c].data  = c2h_data[c];
      c2h_axi_stream[c].mask  = c2h_mask[c];
      c2h_axi_stream[c].last  = c2h_last[c];
      c2h_axi_stream[c].valid = c2h_valid[c];
      c2h_ready[c]            = c2h_axi_stream[c].ready;
    end
  end

  for (genvar p = 0; p < NIC_PORTS; p++) begin : g_port
    logic       rx_reset_done_sync;
    logic       rx_userclk_active_sync;
    logic       tx_reset_done_sync;
    logic       tx_userclk_active_sync;
    logic       gt_powergood_sync;
    logic       axi_aresetn_sync;
    logic       rx_soft_rst_sync;
    logic       tx_soft_rst_sync;
    logic [7:0] link_status_sync [2];
    logic       rx_ready;
    logic       tx_ready;
    logic       rx_link_rst_d;
    logic       rx_link_rst_q;
    logic       tx_link_rst_d;
    logic       tx_link_rst_q;

    logic                      rx_paused;
    logic                      rx_pause_valid;
    logic                      rx_pause_ready;
    logic [PAUSE_QUANTA_W-1:0] rx_pause_quanta;
    logic                      tx_pause_valid;
    pause_req_t                tx_pause_req;

    shift_reg #(
        .DATA_W    (8),
        .PIPE_DEPTH(2),
        .RST_EN    (1),
        .RST_VAL   ('0)
    ) link_rst_sync_inst (
        .clk   (freerun_clk),
        .rst   (freerun_rst_q),
        .data_i({rx_reset_done[p], rx_userclk_active[p], tx_reset_done[p], tx_userclk_active[p],
                 gt_powergood[p], axi_aresetn, rx_soft_rst[p], tx_soft_rst[p]}),
        .data_o(link_status_sync)
    );

    always_comb begin
      {rx_reset_done_sync, rx_userclk_active_sync, tx_reset_done_sync, tx_userclk_active_sync,
       gt_powergood_sync, axi_aresetn_sync, rx_soft_rst_sync, tx_soft_rst_sync} = link_status_sync[1];

      rx_ready      = rx_reset_done_sync && rx_userclk_active_sync && gt_powergood_sync;
      tx_ready      = tx_reset_done_sync && tx_userclk_active_sync && gt_powergood_sync;
      rx_link_rst_d = !rx_ready || !axi_aresetn_sync || rx_soft_rst_sync;
      tx_link_rst_d = !tx_ready || !axi_aresetn_sync || tx_soft_rst_sync;
    end

    always_ff @(posedge freerun_clk) begin
      if (freerun_rst_q) begin
        rx_link_rst_q <= 1'b1;
        tx_link_rst_q <= 1'b1;
      end else begin
        rx_link_rst_q <= rx_link_rst_d;
        tx_link_rst_q <= tx_link_rst_d;
      end
    end

    rst_sync rx_eth_rst_sync_inst (
        .clk  (rx_usrclk[p]),
        .rst_i(rx_link_rst_q),
        .rst_o(rx_eth_rst[p])
    );

    rst_sync rx_axi_rst_sync_inst (
        .clk  (axi_aclk),
        .rst_i(rx_link_rst_q),
        .rst_o(rx_axi_rst[p])
    );

    rst_sync tx_eth_rst_sync_inst (
        .clk  (tx_usrclk[p]),
        .rst_i(tx_link_rst_q),
        .rst_o(tx_eth_rst[p])
    );

    rst_sync tx_axi_rst_sync_inst (
        .clk  (axi_aclk),
        .rst_i(tx_link_rst_q),
        .rst_o(tx_axi_rst[p])
    );

    rst_sync cfg_eth_rst_sync_inst (
        .clk  (rx_usrclk[p]),
        .rst_i(axi_rst),
        .rst_o(cfg_eth_rst[p])
    );

    rx_lock_watchdog rx_lock_watchdog_inst (
        .clk            (freerun_clk),
        .rst            (freerun_rst_q),
        .rx_reset_done_i(rx_reset_done[p]),
        .locked_i       (rx_locked[p]),
        .rx_reset_o     (rx_watchdog_rst[p])
    );

    always_comb begin
      status[p] = '{
          sfp_tx_fault : sfp_tx_fault[p],
          sfp_los      : sfp_los[p],
          sfp_mod_def0 : sfp_mod_def0[p],
          qpll_lock    : qpll0_lock,
          gt_powergood : gt_powergood[p],
          tx_reset_done: tx_reset_done[p],
          rx_reset_done: rx_reset_done[p],
          rx_locked    : rx_locked[p]
      };
    end

    rx_top #(
        .DIN_W       (GT_DATA_W),
        .GOOD_COUNT  (64),
        .BAD_COUNT   (8),
        .BITSLIP_WAIT(256),
        .FIFO_DEPTH  (4096),
        .DROP_COUNT_W(NIC_REGS_DATA_W)
    ) rx_top_inst (
        .eth_clk          (rx_usrclk[p]),
        .eth_rst          (rx_eth_rst[p]),
        .axi_clk          (axi_aclk),
        .axi_rst          (rx_axi_rst[p]),
        .raw_data_i       (gt_rx_data[p]),
        .raw_valid_i      (1'b1),
        .rss_key_i        (rss_key[p]),
        .udp_ports_en_i   (udp_ports_en[p]),
        .reta_i           (reta[p]),
        .cfg_rst          (cfg_eth_rst[p]),
        .flow_cmd_valid_i (flow_cmd_valid[p]),
        .flow_cmd_i       (flow_cmd[p]),
        .filter_cfg_i     (filter_cfg[p]),
        .pause_cfg_i      (pause_cfg[p]),
        .vlan_strip_i     (vlan_strip[p]),
        .paused_o         (rx_paused),
        .pause_valid_o    (rx_pause_valid),
        .pause_ready_i    (rx_pause_ready),
        .pause_quanta_o   (rx_pause_quanta),
        .locked_o         (rx_locked[p]),
        .bitslip_o        (rx_bitslip[p]),
        .overflow_drops_o (rx_counters[p].overflow),
        .crc_drops_o      (rx_counters[p].crc),
        .pcs_drops_o      (rx_counters[p].pcs),
        .undersize_drops_o(rx_counters[p].undersize),
        .filter_drops_o   (rx_counters[p].filter),
        .pause_rx_o       (rx_counters[p].pause_rx),
        .pause_tx_o       (rx_counters[p].pause_tx),
        .pcs_stream_o     (),
        .crc_drop_o       (),
        .fifo_cancel_o    (),
        .queue_o          (port_rx_queue[p]),
        .m_axi            (rx_axi_stream[p])
    );

    handshake_cdc #(
        .DATA_W($bits(pause_req_t))
    ) pause_cdc_inst (
        .src_clk    (rx_usrclk[p]),
        .src_rst    (rx_eth_rst[p]),
        .src_data_i ({filter_cfg[p].addr, rx_pause_quanta}),
        .src_valid_i(rx_pause_valid),
        .src_ready_o(rx_pause_ready),
        .dst_clk    (tx_usrclk[p]),
        .dst_rst    (tx_eth_rst[p]),
        .dst_data_o (tx_pause_req),
        .dst_valid_o(tx_pause_valid)
    );

    tx_top #(
        .FIFO_DEPTH      (512),
        .SCRAMBLER_BYPASS(SCRAMBLER_BYPASS)
    ) tx_top_inst (
        .axi_clk      (axi_aclk),
        .axi_rst      (tx_axi_rst[p]),
        .eth_clk      (tx_usrclk[p]),
        .eth_rst      (tx_eth_rst[p]),
        .s_axi        (tx_axi_stream[p]),
        .paused_i     (rx_paused),
        .pause_valid_i(tx_pause_valid),
        .pause_req_i  (tx_pause_req),
        .raw_data_o   (gt_tx_data[p]),
        .raw_valid_o  ()
    );
  end

  assign led_g     = pcie_link_up;
  assign sfp_1_led = rx_locked[0];
  assign sfp_2_led = rx_locked[1];

endmodule
