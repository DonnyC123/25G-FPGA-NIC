module tso_seg
  import tx_meta_pkg::*;
  import csum_pkg::*;
  import parser_pkg::IPV6_HDR_BYTES;
(
  input  logic                              clk,
  input  logic                              rst,
  input  logic                              start_i,
  input  logic                              first_i,
  input  tso_meta_t                         meta_i,
  input  logic       [TX_META_FIELD_W-1:0]  l4_pos_i,
  input  logic       [TX_META_FIELD_W-1:0]  frame_len_i,

  output tso_meta_t                         meta_o,
  output logic       [TX_META_FIELD_W-1:0]  l4_pos_o,
  output logic                              first_o,
  output logic       [TX_META_FIELD_W-1:0]  seg_len_o,
  output logic       [TX_META_FIELD_W-1:0]  frame_len_o,
  output logic       [TX_META_FIELD_W-1:0]  tot_len_o,
  output logic       [TX_META_FIELD_W-1:0]  ip_id_o,
  output logic       [CSUM_W-1:0]           ip_check_o,
  output logic       [TSO_SEQ_W-1:0]        seq_o,
  output logic       [TX_META_BYTE_W-1:0]   flags_o,
  output logic       [CSUM_W-1:0]           tcp_check_o
);

  localparam int                        LEN_W   = TX_META_FIELD_W;

  localparam logic [TX_META_BYTE_W-1:0] TCP_FIN = 8'h01;
  localparam logic [TX_META_BYTE_W-1:0] TCP_PSH = 8'h08;
  localparam logic [TX_META_BYTE_W-1:0] TCP_CWR = 8'h80;

  tso_meta_t                       meta;
  logic      [LEN_W-1:0]           l4_pos;
  logic      [LEN_W-1:0]           src_left;
  logic      [LEN_W-1:0]           ip_id;
  logic      [TSO_SEQ_W-1:0]       seq;
  logic      [LEN_W-1:0]           seg_len;
  logic      [LEN_W-1:0]           left_after;
  logic                            seg_last;
  logic      [LEN_W-1:0]           l3_len;
  logic      [LEN_W-1:0]           tot_len;
  logic      [TX_META_BYTE_W-1:0]  flags;

  tso_meta_t                       meta_d;
  tso_meta_t                       meta_q;
  logic      [LEN_W-1:0]           l4_pos_d;
  logic      [LEN_W-1:0]           l4_pos_q;
  logic      [LEN_W-1:0]           left_d;
  logic      [LEN_W-1:0]           left_q;
  logic                            first_d;
  logic                            first_q;
  logic      [LEN_W-1:0]           seg_len_d;
  logic      [LEN_W-1:0]           seg_len_q;
  logic      [LEN_W-1:0]           frame_len_d;
  logic      [LEN_W-1:0]           frame_len_q;
  logic      [LEN_W-1:0]           tot_len_d;
  logic      [LEN_W-1:0]           tot_len_q;
  logic      [LEN_W-1:0]           ip_id_d;
  logic      [LEN_W-1:0]           ip_id_q;
  logic      [CSUM_W-1:0]          ip_check_d;
  logic      [CSUM_W-1:0]          ip_check_q;
  logic      [TSO_SEQ_W-1:0]       seq_d;
  logic      [TSO_SEQ_W-1:0]       seq_q;
  logic      [TX_META_BYTE_W-1:0]  flags_d;
  logic      [TX_META_BYTE_W-1:0]  flags_q;
  logic      [CSUM_W-1:0]          tcp_check_d;
  logic      [CSUM_W-1:0]          tcp_check_q;

  always_comb begin
    meta       = first_i ? meta_i : meta_q;
    l4_pos     = first_i ? l4_pos_i : l4_pos_q;
    src_left   = first_i ? frame_len_i - LEN_W'(meta_i.hdr_len) : left_q;
    ip_id      = first_i ? meta_i.ip_id : ip_id_q + LEN_W'(1);
    seq        = first_i ? meta_i.tcp_seq : seq_q + TSO_SEQ_W'(meta_q.mss);

    seg_len    = src_left < meta.mss ? src_left : meta.mss;
    left_after = src_left - seg_len;
    seg_last   = left_after == '0;
    l3_len     = LEN_W'(meta.hdr_len) - LEN_W'(meta.l3_pos) + seg_len;
    tot_len    = meta.ipv6 ? l3_len - LEN_W'(IPV6_HDR_BYTES) : l3_len;

    flags      = meta.tcp_flags;
    if (!seg_last) begin
      flags = flags & ~(TCP_FIN | TCP_PSH);
    end
    if (!first_i) begin
      flags = flags & ~TCP_CWR;
    end

    meta_d      = meta_q;
    l4_pos_d    = l4_pos_q;
    left_d      = left_q;
    first_d     = first_q;
    seg_len_d   = seg_len_q;
    frame_len_d = frame_len_q;
    tot_len_d   = tot_len_q;
    ip_id_d     = ip_id_q;
    seq_d       = seq_q;
    flags_d     = flags_q;

    if (start_i) begin
      meta_d      = meta;
      l4_pos_d    = l4_pos;
      left_d      = left_after;
      first_d     = first_i;
      seg_len_d   = seg_len;
      frame_len_d = LEN_W'(meta.hdr_len) + seg_len;
      tot_len_d   = tot_len;
      ip_id_d     = ip_id;
      seq_d       = seq;
      flags_d     = flags;
    end

    ip_check_d  = ~ones_sum_fold(CSUM_ACCUM_W'(meta_q.ip_csum_base) + CSUM_ACCUM_W'(tot_len_q) + CSUM_ACCUM_W'(ip_id_q));
    tcp_check_d = ones_sum_fold(CSUM_ACCUM_W'(meta_q.tcp_csum_seed) + CSUM_ACCUM_W'(frame_len_q - l4_pos_q));
  end

  always_ff @(posedge clk) begin
    if (rst) begin
      meta_q      <= 'x;
      l4_pos_q    <= 'x;
      left_q      <= 'x;
      first_q     <= 'x;
      seg_len_q   <= 'x;
      frame_len_q <= 'x;
      tot_len_q   <= 'x;
      ip_id_q     <= 'x;
      ip_check_q  <= 'x;
      seq_q       <= 'x;
      flags_q     <= 'x;
      tcp_check_q <= 'x;
    end else begin
      meta_q      <= meta_d;
      l4_pos_q    <= l4_pos_d;
      left_q      <= left_d;
      first_q     <= first_d;
      seg_len_q   <= seg_len_d;
      frame_len_q <= frame_len_d;
      tot_len_q   <= tot_len_d;
      ip_id_q     <= ip_id_d;
      ip_check_q  <= ip_check_d;
      seq_q       <= seq_d;
      flags_q     <= flags_d;
      tcp_check_q <= tcp_check_d;
    end
  end

  always_comb begin
    meta_o      = meta_q;
    l4_pos_o    = l4_pos_q;
    first_o     = first_q;
    seg_len_o   = seg_len_q;
    frame_len_o = frame_len_q;
    tot_len_o   = tot_len_q;
    ip_id_o     = ip_id_q;
    ip_check_o  = ip_check_q;
    seq_o       = seq_q;
    flags_o     = flags_q;
    tcp_check_o = tcp_check_q;
  end

endmodule
