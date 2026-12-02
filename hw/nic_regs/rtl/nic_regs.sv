module nic_regs
  import rss_pkg::*;
  import nic_regs_pkg::*;
  import mac_filter_pkg::*;
  import pause_pkg::pause_cfg_t;
(
  input  logic                                                              axi_clk,
  input  logic                                                              axi_rst,
         axi4_lite_if.slave                                                 s_axil,

  input  logic              [NIC_PORTS-1:0]                                 eth_clk,
  input  logic              [NIC_PORTS-1:0]                                 eth_rst,
  input  nic_status_t       [NIC_PORTS-1:0]                                 status_i,
  input  rx_counters_t      [NIC_PORTS-1:0]                                 rx_counters_i,
  input  logic              [NIC_PORTS-1:0]                                 rx_busy_i,
  input  tx_state_t         [NIC_PORTS-1:0]                                 tx_state_i,
  output logic              [NIC_PORTS-1:0][RSS_KEY_W-1:0]                  rss_key_o,
  output logic              [NIC_PORTS-1:0]                                 udp_ports_en_o,
  output logic              [NIC_PORTS-1:0][RETA_SIZE-1:0][RSS_QUEUE_W-1:0] reta_o,
  output rx_chan_mask_t     [NIC_PORTS-1:0]                                 rx_chan_mask_o,
  output logic              [NIC_PORTS-1:0]                                 vlan_strip_o,
  output logic              [NIC_PORTS-1:0]                                 flow_cmd_valid_o,
  output flow_cmd_t         [NIC_PORTS-1:0]                                 flow_cmd_o,
  output logic              [NIC_PORTS-1:0]                                 tx_rst_o,
  output logic              [NIC_PORTS-1:0]                                 rx_rst_o,
  output tx_chan_mask_t     [NIC_PORTS-1:0]                                 tx_chan_mask_o,
  output mac_filter_cfg_t   [NIC_PORTS-1:0]                                 filter_cfg_o,
  output pause_cfg_t        [NIC_PORTS-1:0]                                 pause_cfg_o
);

  localparam int                        SLOT_W          = $clog2(RX_CFG_WORDS);
  localparam int                        COUNTERS_SLOT_W = $clog2(RX_COUNTERS_WORDS);
  localparam int                        TUPLE_SLOT_W    = $clog2(FLOW_TUPLE_WORDS);

  localparam logic [NIC_REGS_IDX_W-1:0] VERSION_IDX  = NIC_REGS_IDX_W'(REG_VERSION_OFF / NIC_REGS_WORD_BYTES);
  localparam logic [NIC_REGS_IDX_W-1:0] RESET_IDX    = NIC_REGS_IDX_W'(REG_RESET_OFF / NIC_REGS_WORD_BYTES);
  localparam logic [NIC_REGS_IDX_W-1:0] TX_CHAN_IDX  = NIC_REGS_IDX_W'(REG_TX_CHAN_OFF / NIC_REGS_WORD_BYTES);
  localparam logic [NIC_REGS_IDX_W-1:0] CFG_IDX      = NIC_REGS_IDX_W'(REG_RSS_CTRL_OFF / NIC_REGS_WORD_BYTES);
  localparam logic [NIC_REGS_IDX_W-1:0] STATUS_IDX   = NIC_REGS_IDX_W'(REG_STATUS_OFF / NIC_REGS_WORD_BYTES);
  localparam logic [NIC_REGS_IDX_W-1:0] COUNTERS_IDX = NIC_REGS_IDX_W'(REG_RX_COUNTERS_OFF / NIC_REGS_WORD_BYTES);
  localparam logic [NIC_REGS_IDX_W-1:0] BUSY_IDX     = NIC_REGS_IDX_W'(REG_RX_BUSY_OFF / NIC_REGS_WORD_BYTES);
  localparam logic [NIC_REGS_IDX_W-1:0] TX_STATE_IDX = NIC_REGS_IDX_W'(REG_TX_STATE_OFF / NIC_REGS_WORD_BYTES);
  localparam logic [NIC_REGS_IDX_W-1:0] TUPLE_IDX    =NIC_REGS_IDX_W'(REG_FLOW_TUPLE_OFF / NIC_REGS_WORD_BYTES);
  localparam logic [NIC_REGS_IDX_W-1:0] CMD_IDX      = NIC_REGS_IDX_W'(REG_FLOW_CMD_OFF / NIC_REGS_WORD_BYTES);

  localparam logic [1:0]                RESP_OKAY   = 2'b00;

  if (s_axil.DATA_W != NIC_REGS_DATA_W) begin : g_data_width_check
    $error("s_axil.DATA_W (%0d) must be %0d", s_axil.DATA_W, NIC_REGS_DATA_W);
  end

  localparam rx_cfg_regs_t RESET_REGS = '{
      vlan: '0,
      pause: NIC_REGS_DATA_W'((1 << PAUSE_RX_BIT) | (1 << PAUSE_TX_BIT)),
      filter: NIC_REGS_DATA_W'(1 << FILTER_PROMISC_BIT),
      mc_hash: '0,
      mac: '0,
      reta: '0,
      key: {<<NIC_REGS_DATA_W{RSS_DEFAULT_KEY}},
      ctrl: '0
  };

  function automatic rx_cfg_regs_t reset_regs(input int p);
    rx_cfg_regs_t r;
    r = RESET_REGS;
    r.ctrl[RSS_CTRL_CHAN_OFF+:NIC_RX_CHANNELS] = rx_chan_mask_t'(1 << p);
    return r;
  endfunction

  function automatic logic [NIC_REGS_DATA_W-1:0] merge_strb(
      input logic [NIC_REGS_DATA_W-1:0] old, input logic [NIC_REGS_DATA_W-1:0] data,
      input logic [NIC_REGS_WORD_BYTES-1:0] strb);
    for (int b = 0; b < NIC_REGS_WORD_BYTES; b++) begin
      if (strb[b]) begin
        old[b*8+:8] = data[b*8+:8];
      end
    end
    return old;
  endfunction

  function automatic flow_cmd_t flow_cmd(input logic [NIC_REGS_DATA_W-1:0] word, input flow_tuple_words_t tuple);
    flow_cmd_t cmd;
    cmd.flush                = word[FLOW_CMD_FLUSH_BIT];
    cmd.valid                = word[FLOW_CMD_VALID_BIT];
    cmd.idx                  = word[FLOW_CMD_IDX_OFF+:FLOW_IDX_W];
    cmd.entry.chan           = word[FLOW_CMD_CHAN_OFF+:RSS_QUEUE_W];
    cmd.entry.key.l4_proto   = word[FLOW_CMD_PROTO_OFF+:$bits(cmd.entry.key.l4_proto)];
    cmd.entry.key.ip_v6      = word[FLOW_CMD_V6_BIT];
    cmd.entry.key.addr_ports = {<<NIC_REGS_DATA_W{tuple}};
    return cmd;
  endfunction

  logic      [NIC_REGS_PORT_SEL_W-1:0] wr_sel;
  logic      [NIC_REGS_PORT_SEL_W-1:0] rd_sel;
  logic      [NIC_PORT_W-1:0]          wr_port;
  logic      [NIC_PORT_W-1:0]          rd_port;
  logic                                wr_port_ok;
  logic                                rd_port_ok;
  logic      [NIC_REGS_IDX_W-1:0]      wr_idx;
  logic      [NIC_REGS_IDX_W-1:0]      rd_idx;
  logic      [NIC_REGS_IDX_W-1:0]      wr_slot;
  logic      [NIC_REGS_IDX_W-1:0]      rd_slot;
  logic                                wr_cfg;
  logic                                rd_cfg;
  logic      [NIC_REGS_IDX_W-1:0]      rd_counters_slot;
  logic                                rd_counters;
  logic      [NIC_REGS_IDX_W-1:0]      wr_tuple_slot;
  logic      [NIC_REGS_IDX_W-1:0]      rd_tuple_slot;
  logic                                wr_tuple;
  logic                                rd_tuple;
  logic                                wr_cmd;
  logic                                wr_reset;
  logic                                wr_tx_chan;
  logic      [NIC_REGS_DATA_W-1:0]     wr_tuple_data;
  logic                                wr_fire;
  logic                                rd_fire;
  logic      [NIC_REGS_DATA_W-1:0]     wr_data;
  logic      [NIC_REGS_DATA_W-1:0]     rd_data;

  rx_cfg_t   [NIC_PORTS-1:0]           cfg_d;
  rx_cfg_t   [NIC_PORTS-1:0]           cfg_q;
  logic      [NIC_PORTS-1:0]           dirty_d;
  logic      [NIC_PORTS-1:0]           dirty_q;
  logic      [NIC_PORTS-1:0]           handshake_ready;
  logic      [NIC_PORTS-1:0]           send;
  logic      [NIC_PORTS-1:0][RESET_W-1:0] port_rst_d;
  logic      [NIC_PORTS-1:0][RESET_W-1:0] port_rst_q;
  tx_chan_mask_t [NIC_PORTS-1:0]       tx_chan_d;
  tx_chan_mask_t [NIC_PORTS-1:0]       tx_chan_q;

  nic_status_t     [NIC_PORTS-1:0]     status_axi;
  rx_counters_t       [NIC_PORTS-1:0]  counters_axi;
  logic               [NIC_PORTS-1:0]  counters_valid;
  rx_counters_words_t [NIC_PORTS-1:0]  counters_d;
  rx_counters_words_t [NIC_PORTS-1:0]  counters_q;

  flow_tuple_words_t [NIC_PORTS-1:0]   tuple_d;
  flow_tuple_words_t [NIC_PORTS-1:0]   tuple_q;
  flow_cmd_t         [NIC_PORTS-1:0]   cmd_d;
  flow_cmd_t         [NIC_PORTS-1:0]   cmd_q;
  logic              [NIC_PORTS-1:0]   cmd_pending_d;
  logic              [NIC_PORTS-1:0]   cmd_pending_q;
  logic              [NIC_PORTS-1:0]   cmd_ready;
  logic              [NIC_PORTS-1:0]   cmd_send;

  logic                                bvalid_d;
  logic                                bvalid_q;
  logic                                rvalid_d;
  logic                                rvalid_q;
  logic      [NIC_REGS_DATA_W-1:0]     rdata_d;
  logic      [NIC_REGS_DATA_W-1:0]     rdata_q;

  always_comb begin
    wr_sel     = s_axil.awaddr[NIC_REGS_ADDR_W-1:NIC_REGS_PORT_ADDR_W];
    rd_sel     = s_axil.araddr[NIC_REGS_ADDR_W-1:NIC_REGS_PORT_ADDR_W];
    wr_port    = wr_sel[NIC_PORT_W-1:0];
    rd_port    = rd_sel[NIC_PORT_W-1:0];
    wr_port_ok = wr_sel < NIC_REGS_PORT_SEL_W'(NIC_PORTS);
    rd_port_ok = rd_sel < NIC_REGS_PORT_SEL_W'(NIC_PORTS);
    wr_idx     = s_axil.awaddr[NIC_REGS_PORT_ADDR_W-1:2];
    rd_idx     = s_axil.araddr[NIC_REGS_PORT_ADDR_W-1:2];
    wr_slot    = wr_idx - CFG_IDX;
    rd_slot    = rd_idx - CFG_IDX;
    wr_cfg     = wr_port_ok && wr_slot < NIC_REGS_IDX_W'(RX_CFG_WORDS);
    rd_cfg     = rd_port_ok && rd_slot < NIC_REGS_IDX_W'(RX_CFG_WORDS);
    rd_counters_slot = rd_idx - COUNTERS_IDX;
    rd_counters      = rd_port_ok && rd_counters_slot < NIC_REGS_IDX_W'(RX_COUNTERS_WORDS);
    wr_tuple_slot = wr_idx - TUPLE_IDX;
    rd_tuple_slot = rd_idx - TUPLE_IDX;
    wr_tuple      = wr_port_ok && wr_tuple_slot < NIC_REGS_IDX_W'(FLOW_TUPLE_WORDS);
    rd_tuple      = rd_port_ok && rd_tuple_slot < NIC_REGS_IDX_W'(FLOW_TUPLE_WORDS);
    wr_cmd        = wr_port_ok && wr_idx == CMD_IDX;
    wr_reset      = wr_port_ok && wr_idx == RESET_IDX;
    wr_tx_chan    = wr_port_ok && wr_idx == TX_CHAN_IDX;
    wr_fire    = s_axil.awvalid && s_axil.wvalid && !bvalid_q;
    rd_fire    = s_axil.arvalid && !rvalid_q;
    send       = dirty_q & handshake_ready;
    cmd_send   = cmd_pending_q & cmd_ready;

    wr_data       = merge_strb(cfg_q[wr_port].words[wr_slot[SLOT_W-1:0]], s_axil.wdata, s_axil.wstrb);
    wr_tuple_data = merge_strb(tuple_q[wr_port][wr_tuple_slot[TUPLE_SLOT_W-1:0]], s_axil.wdata, s_axil.wstrb);

    rd_data = '0;
    if (rd_port_ok && rd_idx == VERSION_IDX) begin
      rd_data = NIC_REGS_VERSION;
    end
    if (rd_port_ok && rd_idx == RESET_IDX) begin
      rd_data = NIC_REGS_DATA_W'(port_rst_q[rd_port]);
    end
    if (rd_port_ok && rd_idx == TX_CHAN_IDX) begin
      rd_data = NIC_REGS_DATA_W'(tx_chan_q[rd_port]);
    end
    if (rd_cfg) begin
      rd_data = cfg_q[rd_port].words[rd_slot[SLOT_W-1:0]];
    end
    if (rd_port_ok && rd_idx == STATUS_IDX) begin
      rd_data = NIC_REGS_DATA_W'(status_axi[rd_port]);
    end
    if (rd_counters) begin
      rd_data = counters_q[rd_port][rd_counters_slot[COUNTERS_SLOT_W-1:0]];
    end
    if (rd_port_ok && rd_idx == BUSY_IDX) begin
      rd_data = NIC_REGS_DATA_W'(rx_busy_i[rd_port]);
    end
    if (rd_port_ok && rd_idx == TX_STATE_IDX) begin
      rd_data = NIC_REGS_DATA_W'(tx_state_i[rd_port]);
    end
    if (rd_tuple) begin
      rd_data = tuple_q[rd_port][rd_tuple_slot[TUPLE_SLOT_W-1:0]];
    end
    if (rd_port_ok && rd_idx == CMD_IDX) begin
      rd_data = NIC_REGS_DATA_W'(cmd_pending_q[rd_port]);
    end
  end

  always_comb begin
    tuple_d       = tuple_q;
    cmd_d         = cmd_q;
    cmd_pending_d = cmd_pending_q & ~cmd_send;

    if (wr_fire && wr_tuple) begin
      tuple_d[wr_port][wr_tuple_slot[TUPLE_SLOT_W-1:0]] = wr_tuple_data;
    end
    if (wr_fire && wr_cmd && !cmd_pending_q[wr_port]) begin
      cmd_d[wr_port]         = flow_cmd(s_axil.wdata, tuple_q[wr_port]);
      cmd_pending_d[wr_port] = 1'b1;
    end
  end

  always_comb begin
    cfg_d   = cfg_q;
    dirty_d    = dirty_q & ~send;
    counters_d = counters_q;
    port_rst_d = port_rst_q;
    tx_chan_d  = tx_chan_q;

    for (int p = 0; p < NIC_PORTS; p++) begin
      if (counters_valid[p]) begin
        counters_d[p] = counters_axi[p];
      end
    end

    if (wr_fire && wr_cfg) begin
      cfg_d[wr_port].words[wr_slot[SLOT_W-1:0]] = wr_data;
      dirty_d[wr_port]                          = 1'b1;
    end

    if (wr_fire && wr_reset && s_axil.wstrb[0]) begin
      port_rst_d[wr_port] = s_axil.wdata[RESET_W-1:0];
    end

    if (wr_fire && wr_tx_chan && s_axil.wstrb[0]) begin
      tx_chan_d[wr_port] = s_axil.wdata[NIC_TX_CHANNELS-1:0];
    end
  end

  always_comb begin
    bvalid_d = bvalid_q;
    rvalid_d = rvalid_q;
    rdata_d  = rdata_q;

    if (s_axil.bvalid && s_axil.bready) begin
      bvalid_d = 1'b0;
    end
    if (wr_fire) begin
      bvalid_d = 1'b1;
    end

    if (s_axil.rvalid && s_axil.rready) begin
      rvalid_d = 1'b0;
    end
    if (rd_fire) begin
      rvalid_d = 1'b1;
      rdata_d  = rd_data;
    end
  end

  always_ff @(posedge axi_clk) begin
    if (axi_rst) begin
      for (int p = 0; p < NIC_PORTS; p++) begin
        cfg_q[p].regs <= reset_regs(p);
        tx_chan_q[p]  <= tx_chan_mask_t'(1 << p);
      end
      dirty_q       <= '1;
      counters_q    <= '0;
      port_rst_q    <= '0;
      tuple_q       <= '0;
      cmd_pending_q <= '0;
      bvalid_q      <= 1'b0;
      rvalid_q      <= 1'b0;
    end else begin
      cfg_q         <= cfg_d;
      dirty_q       <= dirty_d;
      counters_q    <= counters_d;
      port_rst_q    <= port_rst_d;
      tx_chan_q     <= tx_chan_d;
      tuple_q       <= tuple_d;
      cmd_pending_q <= cmd_pending_d;
      bvalid_q      <= bvalid_d;
      rvalid_q      <= rvalid_d;
    end
  end

  always_ff @(posedge axi_clk) begin
    rdata_q <= rdata_d;
    cmd_q   <= cmd_d;
  end

  for (genvar p = 0; p < NIC_PORTS; p++) begin : g_port
    rx_cfg_regs_t apply_regs;
    logic         apply;
    rx_cfg_regs_t eth_regs_d;
    rx_cfg_regs_t eth_regs_q;
    logic         [$bits(nic_status_t)-1:0] status_sync [2];

    shift_reg #(
        .DATA_W    ($bits(nic_status_t)),
        .PIPE_DEPTH(2),
        .RST_EN    (0)
    ) status_sync_inst (
        .clk   (axi_clk),
        .rst   (1'b0),
        .data_i(status_i[p]),
        .data_o(status_sync)
    );

    assign status_axi[p] = status_sync[1];

    handshake_cdc #(
        .DATA_W($bits(rx_counters_t))
    ) counters_handshake_cdc_inst (
        .src_clk    (eth_clk[p]),
        .src_rst    (eth_rst[p]),
        .src_data_i (rx_counters_i[p]),
        .src_valid_i(1'b1),
        .src_ready_o(),
        .dst_clk    (axi_clk),
        .dst_rst    (axi_rst),
        .dst_data_o (counters_axi[p]),
        .dst_valid_o(counters_valid[p])
    );

    handshake_cdc #(
        .DATA_W($bits(rx_cfg_regs_t))
    ) handshake_cdc_inst (
        .src_clk    (axi_clk),
        .src_rst    (axi_rst),
        .src_data_i (cfg_q[p].regs),
        .src_valid_i(dirty_q[p]),
        .src_ready_o(handshake_ready[p]),
        .dst_clk    (eth_clk[p]),
        .dst_rst    (eth_rst[p]),
        .dst_data_o (apply_regs),
        .dst_valid_o(apply)
    );

    handshake_cdc #(
        .DATA_W($bits(flow_cmd_t))
    ) flow_handshake_cdc_inst (
        .src_clk    (axi_clk),
        .src_rst    (axi_rst),
        .src_data_i (cmd_q[p]),
        .src_valid_i(cmd_pending_q[p]),
        .src_ready_o(cmd_ready[p]),
        .dst_clk    (eth_clk[p]),
        .dst_rst    (eth_rst[p]),
        .dst_data_o (flow_cmd_o[p]),
        .dst_valid_o(flow_cmd_valid_o[p])
    );

    always_comb begin
      eth_regs_d = eth_regs_q;
      if (apply) begin
        eth_regs_d = apply_regs;
      end
    end

    always_ff @(posedge eth_clk[p]) begin
      eth_regs_q <= eth_regs_d;
    end

    always_comb begin
      rss_key_o[p]      = {<<NIC_REGS_DATA_W{eth_regs_q.key}};
      reta_o[p]         = eth_regs_q.reta;
      udp_ports_en_o[p] = eth_regs_q.ctrl[RSS_CTRL_UDP_PORTS_BIT];

      filter_cfg_o[p].addr     = ETH_ADDR_W'(eth_regs_q.mac);
      filter_cfg_o[p].mc_hash  = eth_regs_q.mc_hash;
      filter_cfg_o[p].promisc  = eth_regs_q.filter[FILTER_PROMISC_BIT];
      filter_cfg_o[p].allmulti = eth_regs_q.filter[FILTER_ALLMULTI_BIT];

      pause_cfg_o[p].rx_en = eth_regs_q.pause[PAUSE_RX_BIT];
      pause_cfg_o[p].tx_en = eth_regs_q.pause[PAUSE_TX_BIT];
    end
  end

  always_comb begin
    for (int p = 0; p < NIC_PORTS; p++) begin
      rx_chan_mask_o[p] = cfg_q[p].regs.ctrl[RSS_CTRL_CHAN_OFF+:NIC_RX_CHANNELS];
      vlan_strip_o[p]   = cfg_q[p].regs.vlan[VLAN_STRIP_BIT];
      tx_rst_o[p]       = port_rst_q[p][RESET_TX_BIT];
      rx_rst_o[p]       = port_rst_q[p][RESET_RX_BIT];
      tx_chan_mask_o[p] = tx_chan_q[p];
    end
  end

  always_comb begin
    s_axil.awready = wr_fire;
    s_axil.wready  = wr_fire;
    s_axil.bresp   = RESP_OKAY;
    s_axil.bvalid  = bvalid_q;
    s_axil.arready = rd_fire;
    s_axil.rdata   = rdata_q;
    s_axil.rresp   = RESP_OKAY;
    s_axil.rvalid  = rvalid_q;
  end
endmodule
