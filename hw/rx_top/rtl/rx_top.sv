module rx_top
  import pcs_pkg::*;
  import parser_pkg::*;
  import rss_pkg::*;
  import csum_pkg::*;
  import rx_meta_pkg::*;
  import mac_filter_pkg::mac_filter_cfg_t;
  import pause_pkg::*;
#(
  parameter int DIN_W        = 64,
  parameter int GOOD_COUNT   = 64,
  parameter int BAD_COUNT    = 8,
  parameter int BITSLIP_WAIT = 40,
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
  input  logic                                  cfg_rst,
  input  logic                                  flow_cmd_valid_i,
  input  flow_cmd_t                             flow_cmd_i,
  input  mac_filter_cfg_t                       filter_cfg_i,
  input  pause_cfg_t                            pause_cfg_i,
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
  output logic [DROP_COUNT_W-1:0]               pause_tx_o,

  output rx_eth_stream_t                       pcs_stream_o,
  output logic                                  crc_drop_o,
  output logic                                  fifo_cancel_o,

  output logic [RX_META_BYTE_W-1:0]             queue_o,
         axi_stream_if.master                   m_axi
);

  localparam int MIN_WORDS = ETH_MIN_FRAME_BYTES / ETH_DATA_BYTES;
  localparam int WORDS_W   = $clog2(MIN_WORDS + 1);
  localparam int USED_W    = $clog2(FIFO_DEPTH) + 1;

  axi_stream_if #(.DATA_W(m_axi.DATA_W)) fifo_axi ();

  rx_eth_stream_t          pcs_stream;
  rx_eth_stream_t          eth_stream;
  rx_eth_stream_t          fifo_stream;

  logic                    frame_end;
  logic                    crc_drop;
  logic                    crc_drop_q;

  logic                    pcs_end;
  logic [WORDS_W-1:0]      words_d;
  logic [WORDS_W-1:0]      words_q;
  logic                    undersize;
  logic                    undersize_q;
  logic                    filter_drop;
  logic                    filter_drop_q;

  logic                      pause_frame;
  logic [PAUSE_QUANTA_W-1:0] pause_quanta;
  logic                      pause_frame_q;
  logic [PAUSE_QUANTA_W-1:0] pause_quanta_q;
  logic                      pause_good;
  logic [USED_W-1:0]         fifo_used;

  rss_meta_t              rss;
  logic [CSUM_W-1:0]       csum;
  logic [CSUM_W-1:0]       csum_q;
  rx_meta_t                meta;
  logic                    fifo_cancel;

  logic                    discard_d;
  logic                    discard_q;

  logic                    overflow_drop;
  logic                    crc_error;
  logic                    pcs_error;
  logic                    undersize_error;
  logic                    filter_error;

  logic [DROP_COUNT_W-1:0] overflow_drops_d;
  logic [DROP_COUNT_W-1:0] overflow_drops_q;
  logic [DROP_COUNT_W-1:0] crc_drops_d;
  logic [DROP_COUNT_W-1:0] crc_drops_q;
  logic [DROP_COUNT_W-1:0] pcs_drops_d;
  logic [DROP_COUNT_W-1:0] pcs_drops_q;
  logic [DROP_COUNT_W-1:0] undersize_drops_d;
  logic [DROP_COUNT_W-1:0] undersize_drops_q;
  logic [DROP_COUNT_W-1:0] filter_drops_d;
  logic [DROP_COUNT_W-1:0] filter_drops_q;
  logic [DROP_COUNT_W-1:0] pause_rx_d;
  logic [DROP_COUNT_W-1:0] pause_rx_q;
  logic [DROP_COUNT_W-1:0] pause_tx_d;
  logic [DROP_COUNT_W-1:0] pause_tx_q;

  rx_pcs #(
      .DIN_W       (DIN_W),
      .GOOD_COUNT  (GOOD_COUNT),
      .BAD_COUNT   (BAD_COUNT),
      .BITSLIP_WAIT(BITSLIP_WAIT)
  ) rx_pcs_inst (
      .clk         (eth_clk),
      .rst         (eth_rst),
      .raw_data_i  (raw_data_i),
      .raw_valid_i (raw_valid_i),
      .locked_o    (locked_o),
      .bitslip_o   (bitslip_o),
      .eth_stream_o(pcs_stream)
  );

  crc_checker crc_checker_inst (
      .clk         (eth_clk),
      .rst         (eth_rst),
      .eth_stream_i(pcs_stream),
      .drop_o      (crc_drop)
  );

  mac_filter mac_filter_inst (
      .clk         (eth_clk),
      .rst         (eth_rst),
      .eth_stream_i(pcs_stream),
      .cfg_i       (filter_cfg_i),
      .drop_o      (filter_drop)
  );

  pause_detect pause_detect_inst (
      .clk         (eth_clk),
      .rst         (eth_rst),
      .eth_stream_i(pcs_stream),
      .pause_o     (pause_frame),
      .quanta_o    (pause_quanta)
  );

  rx_rss rx_rss_inst (
      .clk             (eth_clk),
      .rst             (eth_rst),
      .eth_stream_i    (pcs_stream),
      .rss_key_i       (rss_key_i),
      .udp_ports_en_i  (udp_ports_en_i),
      .reta_i          (reta_i),
      .flow_rst        (cfg_rst),
      .flow_cmd_valid_i(flow_cmd_valid_i),
      .flow_cmd_i      (flow_cmd_i),
      .eth_stream_o    (eth_stream),
      .rss_valid_o     (),
      .rss_o           (rss)
  );

  rx_csum rx_csum_inst (
      .clk         (eth_clk),
      .rst         (eth_rst),
      .eth_stream_i(pcs_stream),
      .csum_valid_o(),
      .csum_o      (csum)
  );

  data_pipeline #(
      .DATA_W    (CSUM_W),
      .PIPE_DEPTH(RX_RSS_LATENCY - RX_CSUM_LATENCY),
      .RST_EN    (0)
  ) csum_pipeline_inst (
      .clk   (eth_clk),
      .rst   (eth_rst),
      .data_i(csum),
      .data_o(csum_q)
  );

  data_pipeline #(
      .DATA_W    ($bits(crc_drop)),
      .PIPE_DEPTH(RX_RSS_LATENCY),
      .RST_EN    (1)
  ) crc_pipeline_inst (
      .clk   (eth_clk),
      .rst   (eth_rst),
      .data_i(crc_drop),
      .data_o(crc_drop_q)
  );

  always_comb begin
    pcs_end   = pcs_stream.valid && pcs_stream.last;
    undersize = pcs_end && words_q < WORDS_W'(MIN_WORDS);

    words_d = words_q;
    if (pcs_stream.valid && words_q < WORDS_W'(MIN_WORDS)) begin
      words_d = words_q + 1'b1;
    end
    if (pcs_end || pcs_stream.drop) begin
      words_d = '0;
    end
  end

  always_ff @(posedge eth_clk) begin
    if (eth_rst) begin
      words_q <= '0;
    end else begin
      words_q <= words_d;
    end
  end

  data_pipeline #(
      .DATA_W    ($bits(undersize)),
      .PIPE_DEPTH(RX_RSS_LATENCY),
      .RST_EN    (1)
  ) undersize_pipeline_inst (
      .clk   (eth_clk),
      .rst   (eth_rst),
      .data_i(undersize),
      .data_o(undersize_q)
  );

  data_pipeline #(
      .DATA_W    ($bits(filter_drop)),
      .PIPE_DEPTH(RX_RSS_LATENCY),
      .RST_EN    (1)
  ) filter_pipeline_inst (
      .clk   (eth_clk),
      .rst   (eth_rst),
      .data_i(filter_drop),
      .data_o(filter_drop_q)
  );

  data_pipeline #(
      .DATA_W    ($bits({pause_frame, pause_quanta})),
      .PIPE_DEPTH(RX_RSS_LATENCY),
      .RST_EN    (1)
  ) pause_pipeline_inst (
      .clk   (eth_clk),
      .rst   (eth_rst),
      .data_i({pause_frame, pause_quanta}),
      .data_o({pause_frame_q, pause_quanta_q})
  );

  pause_ctrl #(
      .FIFO_DEPTH(FIFO_DEPTH)
  ) pause_ctrl_inst (
      .clk          (eth_clk),
      .rst          (eth_rst),
      .cfg_i        (pause_cfg_i),
      .rx_pause_i   (pause_good),
      .rx_quanta_i  (pause_quanta_q),
      .paused_o     (paused_o),
      .fifo_used_i  (fifo_used),
      .send_valid_o (pause_valid_o),
      .send_ready_i (pause_ready_i),
      .send_quanta_o(pause_quanta_o)
  );

  always_comb begin
    meta           = '0;
    meta.hash      = rss.hash;
    meta.csum      = csum_q;
    meta.hash_type = RX_META_BYTE_W'(rss.hash_type);
    meta.rx_queue  = RX_META_BYTE_W'(rss.rx_queue);
  end

  always_comb begin
    frame_end = (eth_stream.valid && eth_stream.last) || eth_stream.drop;
    discard_d = !frame_end && (discard_q || fifo_cancel);
  end

  always_comb begin
    fifo_stream      = eth_stream;
    fifo_stream.drop = eth_stream.drop || crc_drop_q || undersize_q || filter_drop_q || pause_frame_q;
    if (discard_q) begin
      fifo_stream.valid = 1'b0;
    end
  end

  always_comb begin
    overflow_drop   = fifo_cancel && !fifo_stream.drop;
    pcs_error       = eth_stream.drop && !discard_q;
    undersize_error = undersize_q && !eth_stream.drop && !discard_q;
    crc_error       = crc_drop_q && !undersize_q && !eth_stream.drop && !discard_q;
    pause_good      = pause_frame_q && !crc_drop_q && !undersize_q && !eth_stream.drop;
    filter_error    = filter_drop_q && !pause_frame_q && !crc_drop_q && !undersize_q && !eth_stream.drop && !discard_q;
  end

  always_comb begin
    overflow_drops_d  = overflow_drops_q;
    crc_drops_d       = crc_drops_q;
    pcs_drops_d       = pcs_drops_q;
    undersize_drops_d = undersize_drops_q;
    filter_drops_d    = filter_drops_q;
    pause_rx_d        = pause_rx_q;
    pause_tx_d        = pause_tx_q;

    if (overflow_drop) begin
      overflow_drops_d = overflow_drops_q + 1'b1;
    end

    if (crc_error) begin
      crc_drops_d = crc_drops_q + 1'b1;
    end

    if (pcs_error) begin
      pcs_drops_d = pcs_drops_q + 1'b1;
    end

    if (undersize_error) begin
      undersize_drops_d = undersize_drops_q + 1'b1;
    end

    if (filter_error) begin
      filter_drops_d = filter_drops_q + 1'b1;
    end

    if (pause_good) begin
      pause_rx_d = pause_rx_q + 1'b1;
    end

    if (pause_valid_o && pause_ready_i) begin
      pause_tx_d = pause_tx_q + 1'b1;
    end
  end

  always_ff @(posedge eth_clk) begin
    if (eth_rst) begin
      discard_q <= 1'b0;
    end else begin
      discard_q <= discard_d;
    end
  end

  always_ff @(posedge eth_clk) begin
    if (cfg_rst) begin
      overflow_drops_q  <= '0;
      crc_drops_q       <= '0;
      pcs_drops_q       <= '0;
      undersize_drops_q <= '0;
      filter_drops_q    <= '0;
      pause_rx_q        <= '0;
      pause_tx_q        <= '0;
    end else if (!eth_rst) begin
      overflow_drops_q  <= overflow_drops_d;
      crc_drops_q       <= crc_drops_d;
      pcs_drops_q       <= pcs_drops_d;
      undersize_drops_q <= undersize_drops_d;
      filter_drops_q    <= filter_drops_d;
      pause_rx_q        <= pause_rx_d;
      pause_tx_q        <= pause_tx_d;
    end
  end

  rx_fifo_ctrl #(
      .FIFO_DEPTH(FIFO_DEPTH)
  ) rx_fifo_ctrl_inst (
      .s_clk       (eth_clk),
      .s_rst       (eth_rst),
      .m_clk       (axi_clk),
      .m_rst       (axi_rst),
      .eth_stream_i(fifo_stream),
      .meta_i      (meta),
      .cancel_o    (fifo_cancel),
      .used_o      (fifo_used),
      .queue_o     (),
      .m_axi       (fifo_axi)
  );

  rx_vlan_strip rx_vlan_strip_inst (
      .clk    (axi_clk),
      .rst    (axi_rst),
      .en_i   (vlan_strip_i),
      .s_axi  (fifo_axi),
      .m_axi  (m_axi),
      .queue_o(queue_o)
  );

  assign overflow_drops_o  = overflow_drops_q;
  assign crc_drops_o       = crc_drops_q;
  assign pcs_drops_o       = pcs_drops_q;
  assign undersize_drops_o = undersize_drops_q;
  assign filter_drops_o    = filter_drops_q;
  assign pause_rx_o        = pause_rx_q;
  assign pause_tx_o        = pause_tx_q;
  assign pcs_stream_o      = pcs_stream;
  assign crc_drop_o        = crc_drop;
  assign fifo_cancel_o     = fifo_cancel;

endmodule
