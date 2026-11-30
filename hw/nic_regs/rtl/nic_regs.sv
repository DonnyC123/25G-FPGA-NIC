module nic_regs
  import rss_pkg::*;
  import nic_regs_pkg::*;
(
  input  logic                                                              axi_clk,
  input  logic                                                              axi_rst,
         axi4_lite_if.slave                                                 s_axil,

  input  logic              [NIC_PORTS-1:0]                                 eth_clk,
  input  logic              [NIC_PORTS-1:0]                                 eth_rst,
  input  nic_status_t       [NIC_PORTS-1:0]                                 status_i,
  input  rx_drops_t         [NIC_PORTS-1:0]                                 rx_drops_i,
  input  logic              [NIC_PORTS-1:0]                                 rx_busy_i,
  output logic              [NIC_PORTS-1:0][RSS_KEY_W-1:0]                  rss_key_o,
  output logic              [NIC_PORTS-1:0]                                 udp_ports_en_o,
  output logic              [NIC_PORTS-1:0][RETA_SIZE-1:0][RSS_QUEUE_W-1:0] reta_o,
  output rx_chan_mask_t     [NIC_PORTS-1:0]                                 rx_chan_mask_o
);

  localparam int                        SLOT_W       = $clog2(RSS_REGS_WORDS);
  localparam int                        DROPS_SLOT_W = $clog2(RX_DROPS_WORDS);

  localparam logic [NIC_REGS_IDX_W-1:0] VERSION_IDX  = NIC_REGS_IDX_W'(REG_VERSION_OFF / NIC_REGS_WORD_BYTES);
  localparam logic [NIC_REGS_IDX_W-1:0] RSS_IDX      = NIC_REGS_IDX_W'(REG_RSS_CTRL_OFF / NIC_REGS_WORD_BYTES);
  localparam logic [NIC_REGS_IDX_W-1:0] STATUS_IDX   = NIC_REGS_IDX_W'(REG_STATUS_OFF / NIC_REGS_WORD_BYTES);
  localparam logic [NIC_REGS_IDX_W-1:0] DROPS_IDX    = NIC_REGS_IDX_W'(REG_RX_DROPS_OFF / NIC_REGS_WORD_BYTES);
  localparam logic [NIC_REGS_IDX_W-1:0] BUSY_IDX     = NIC_REGS_IDX_W'(REG_RX_BUSY_OFF / NIC_REGS_WORD_BYTES);

  localparam logic [1:0]                RESP_OKAY   = 2'b00;

  if (s_axil.DATA_W != NIC_REGS_DATA_W) begin : g_data_width_check
    $error("s_axil.DATA_W (%0d) must be %0d", s_axil.DATA_W, NIC_REGS_DATA_W);
  end

  localparam rss_regs_t RESET_REGS = '{reta: '0, key: {<<NIC_REGS_DATA_W{RSS_DEFAULT_KEY}}, ctrl: '0};

  function automatic rss_regs_t reset_regs(input int p);
    rss_regs_t r;
    r = RESET_REGS;
    r.ctrl[RSS_CTRL_CHAN_OFF+:NIC_RX_CHANNELS] = rx_chan_mask_t'(1 << p);
    return r;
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
  logic                                wr_rss;
  logic                                rd_rss;
  logic      [NIC_REGS_IDX_W-1:0]      rd_drops_slot;
  logic                                rd_drops;
  logic                                wr_fire;
  logic                                rd_fire;
  logic      [NIC_REGS_DATA_W-1:0]     wr_data;
  logic      [NIC_REGS_DATA_W-1:0]     rd_data;

  rss_cfg_t  [NIC_PORTS-1:0]           cfg_d;
  rss_cfg_t  [NIC_PORTS-1:0]           cfg_q;
  logic      [NIC_PORTS-1:0]           dirty_d;
  logic      [NIC_PORTS-1:0]           dirty_q;
  logic      [NIC_PORTS-1:0]           handshake_ready;
  logic      [NIC_PORTS-1:0]           send;

  nic_status_t     [NIC_PORTS-1:0]     status_axi;
  rx_drops_t       [NIC_PORTS-1:0]     drops_axi;
  logic            [NIC_PORTS-1:0]     drops_valid;
  rx_drops_words_t [NIC_PORTS-1:0]     drops_d;
  rx_drops_words_t [NIC_PORTS-1:0]     drops_q;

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
    wr_slot    = wr_idx - RSS_IDX;
    rd_slot    = rd_idx - RSS_IDX;
    wr_rss     = wr_port_ok && wr_slot < NIC_REGS_IDX_W'(RSS_REGS_WORDS);
    rd_rss     = rd_port_ok && rd_slot < NIC_REGS_IDX_W'(RSS_REGS_WORDS);
    rd_drops_slot = rd_idx - DROPS_IDX;
    rd_drops      = rd_port_ok && rd_drops_slot < NIC_REGS_IDX_W'(RX_DROPS_WORDS);
    wr_fire    = s_axil.awvalid && s_axil.wvalid && !bvalid_q;
    rd_fire    = s_axil.arvalid && !rvalid_q;
    send       = dirty_q & handshake_ready;

    wr_data = cfg_q[wr_port].words[wr_slot[SLOT_W-1:0]];
    for (int b = 0; b < NIC_REGS_WORD_BYTES; b++) begin
      if (s_axil.wstrb[b]) begin
        wr_data[b*8+:8] = s_axil.wdata[b*8+:8];
      end
    end

    rd_data = '0;
    if (rd_port_ok && rd_idx == VERSION_IDX) begin
      rd_data = NIC_REGS_VERSION;
    end
    if (rd_rss) begin
      rd_data = cfg_q[rd_port].words[rd_slot[SLOT_W-1:0]];
    end
    if (rd_port_ok && rd_idx == STATUS_IDX) begin
      rd_data = NIC_REGS_DATA_W'(status_axi[rd_port]);
    end
    if (rd_drops) begin
      rd_data = drops_q[rd_port][rd_drops_slot[DROPS_SLOT_W-1:0]];
    end
    if (rd_port_ok && rd_idx == BUSY_IDX) begin
      rd_data = NIC_REGS_DATA_W'(rx_busy_i[rd_port]);
    end
  end

  always_comb begin
    cfg_d   = cfg_q;
    dirty_d = dirty_q & ~send;
    drops_d = drops_q;

    for (int p = 0; p < NIC_PORTS; p++) begin
      if (drops_valid[p]) begin
        drops_d[p] = drops_axi[p];
      end
    end

    if (wr_fire && wr_rss) begin
      cfg_d[wr_port].words[wr_slot[SLOT_W-1:0]] = wr_data;
      dirty_d[wr_port]                          = 1'b1;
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
      end
      dirty_q  <= '1;
      drops_q  <= '0;
      bvalid_q <= 1'b0;
      rvalid_q <= 1'b0;
    end else begin
      cfg_q    <= cfg_d;
      dirty_q  <= dirty_d;
      drops_q  <= drops_d;
      bvalid_q <= bvalid_d;
      rvalid_q <= rvalid_d;
    end
  end

  always_ff @(posedge axi_clk) begin
    rdata_q <= rdata_d;
  end

  for (genvar p = 0; p < NIC_PORTS; p++) begin : g_port
    rss_regs_t apply_regs;
    logic      apply;
    rss_regs_t eth_regs_d;
    rss_regs_t eth_regs_q;
    logic      [$bits(nic_status_t)-1:0] status_sync [2];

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
        .DATA_W($bits(rx_drops_t))
    ) drops_handshake_cdc_inst (
        .src_clk    (eth_clk[p]),
        .src_rst    (eth_rst[p]),
        .src_data_i (rx_drops_i[p]),
        .src_valid_i(1'b1),
        .src_ready_o(),
        .dst_clk    (axi_clk),
        .dst_rst    (axi_rst),
        .dst_data_o (drops_axi[p]),
        .dst_valid_o(drops_valid[p])
    );

    handshake_cdc #(
        .DATA_W($bits(rss_regs_t))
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
    end
  end

  always_comb begin
    for (int p = 0; p < NIC_PORTS; p++) begin
      rx_chan_mask_o[p] = cfg_q[p].regs.ctrl[RSS_CTRL_CHAN_OFF+:NIC_RX_CHANNELS];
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
