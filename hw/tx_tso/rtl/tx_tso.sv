module tx_tso
  import tx_meta_pkg::*;
  import csum_pkg::*;
(
  input  logic                clk,
  input  logic                rst,
         axi_stream_if.slave  s_axi,
         axi_stream_if.master m_axi
);

  localparam int DATA_W  = s_axi.DATA_W;
  localparam int MASK_W  = s_axi.MASK_W;
  localparam int LANE_W  = $clog2(MASK_W);
  localparam int COUNT_W = $clog2(MASK_W + 1);
  localparam int LEN_W   = TX_META_FIELD_W;

  typedef enum logic [2:0] {
    META,
    PASS,
    SEG_META,
    HDR0,
    PAYLOAD,
    REPLAY_HDR,
    CARRY
  } state_t;

  function automatic logic [MASK_W-1:0] low_mask(input logic [COUNT_W-1:0] bytes);
    for (int i = 0; i < MASK_W; i++) begin
      low_mask[i] = COUNT_W'(i) < bytes;
    end
  endfunction

  logic                                 advance;
  logic                                 accept;
  tx_meta_word_t                        word_in;
  logic          [COUNT_W-1:0]          in_bytes;
  logic          [COUNT_W-1:0]          cut;
  logic                                 seg_start;
  logic                                 seg_first;
  tso_meta_t                            in_meta;
  logic          [LEN_W-1:0]            in_l4_pos;
  logic          [LEN_W-1:0]            in_frame_len;

  tso_meta_t                            frame_meta;
  logic          [LEN_W-1:0]            l4_pos;
  logic                                 first_seg;
  logic          [LEN_W-1:0]            seg_len;
  logic          [LEN_W-1:0]            seg_frame_len;
  logic          [LEN_W-1:0]            tot_len;
  logic          [LEN_W-1:0]            ip_id;
  logic          [CSUM_W-1:0]           ip_check;
  logic          [TSO_SEQ_W-1:0]        seq;
  logic          [TX_META_BYTE_W-1:0]   flags;
  logic          [CSUM_W-1:0]           tcp_check;

  tx_meta_word_t                        meta_out;
  logic          [TSO_HDR_IDX_W-1:0]    hdr_last;
  logic          [LANE_W-1:0]           hdr_tail;
  logic          [COUNT_W-1:0]          hdr0_payload;
  logic          [MASK_W-1:0]           replay_mask;
  logic          [DATA_W-1:0]           hdr_src;
  logic          [DATA_W-1:0]           hdr_out;

  state_t                               state_d;
  state_t                               state_q;
  logic          [DATA_W-1:0]           meta_word_d;
  logic          [DATA_W-1:0]           meta_word_q;
  logic          [TSO_HDR_WORDS-1:0][DATA_W-1:0] hdr_d;
  logic          [TSO_HDR_WORDS-1:0][DATA_W-1:0] hdr_q;
  logic          [TSO_HDR_IDX_W-1:0]    hdr_idx_d;
  logic          [TSO_HDR_IDX_W-1:0]    hdr_idx_q;
  logic          [LEN_W-1:0]            seg_left_d;
  logic          [LEN_W-1:0]            seg_left_q;
  logic          [DATA_W-1:0]           carry_d;
  logic          [DATA_W-1:0]           carry_q;
  logic          [COUNT_W-1:0]          carry_n_d;
  logic          [COUNT_W-1:0]          carry_n_q;
  logic                                 carry_last_d;
  logic                                 carry_last_q;

  logic          [DATA_W-1:0]           data_d;
  logic          [DATA_W-1:0]           data_q;
  logic          [MASK_W-1:0]           mask_d;
  logic          [MASK_W-1:0]           mask_q;
  logic                                 last_d;
  logic                                 last_q;
  logic                                 valid_d;
  logic                                 valid_q;

  tso_seg tso_seg_inst (
      .clk        (clk),
      .rst        (rst),
      .start_i    (seg_start),
      .first_i    (seg_first),
      .meta_i     (in_meta),
      .l4_pos_i   (in_l4_pos),
      .frame_len_i(in_frame_len),
      .meta_o     (frame_meta),
      .l4_pos_o   (l4_pos),
      .first_o    (first_seg),
      .seg_len_o  (seg_len),
      .frame_len_o(seg_frame_len),
      .tot_len_o  (tot_len),
      .ip_id_o    (ip_id),
      .ip_check_o (ip_check),
      .seq_o      (seq),
      .flags_o    (flags),
      .tcp_check_o(tcp_check)
  );

  tso_hdr_patch #(
      .DATA_W(DATA_W)
  ) tso_hdr_patch_inst (
      .data_i     (hdr_src),
      .word_idx_i (hdr_idx_q),
      .ipv6_i     (frame_meta.ipv6),
      .l3_pos_i   (frame_meta.l3_pos),
      .l4_pos_i   (l4_pos),
      .tot_len_i  (tot_len),
      .ip_id_i    (ip_id),
      .ip_check_i (ip_check),
      .seq_i      (seq),
      .flags_i    (flags),
      .tcp_check_i(tcp_check),
      .data_o     (hdr_out)
  );

  always_comb begin
    word_in      = {>>{s_axi.data}};
    in_bytes     = COUNT_W'($countones(s_axi.mask));
    cut          = COUNT_W'(seg_left_q);
    seg_first    = state_q == META;
    in_meta      = tso_meta_unpack(word_in);
    in_l4_pos    = meta_field(word_in, TX_META_START_OFF);
    in_frame_len = meta_field(word_in, TX_META_LEN_OFF);

    hdr_src      = state_q == HDR0 ? s_axi.data : hdr_q[hdr_idx_q];
    hdr_last     = TSO_HDR_IDX_W'((frame_meta.hdr_len - TX_META_BYTE_W'(1)) >> LANE_W);
    hdr_tail     = LANE_W'(frame_meta.hdr_len);
    hdr0_payload = hdr_tail == '0 ? '0 : COUNT_W'(MASK_W) - COUNT_W'(hdr_tail);
    replay_mask  = '1;
    if (hdr_idx_q == hdr_last && hdr_tail != '0) begin
      replay_mask = low_mask(COUNT_W'(hdr_tail));
    end

    meta_out                                     = {>>{meta_word_q}};
    meta_out[TX_META_FLAGS_OFF][TX_META_TSO_BIT] = 1'b0;
    meta_out[TX_META_LEN_OFF]                    = seg_frame_len[TX_META_BYTE_W-1:0];
    meta_out[TX_META_LEN_OFF+1]                  = seg_frame_len[LEN_W-1-:TX_META_BYTE_W];
  end

  always_comb begin
    advance     = !valid_q || m_axi.ready;
    s_axi.ready = advance && (state_q == META || state_q == PASS || state_q == HDR0 || state_q == PAYLOAD);
    accept      = s_axi.valid && s_axi.ready;
    seg_start   = 1'b0;

    state_d      = state_q;
    meta_word_d  = meta_word_q;
    hdr_d        = hdr_q;
    hdr_idx_d    = hdr_idx_q;
    seg_left_d   = seg_left_q;
    carry_d      = carry_q;
    carry_n_d    = carry_n_q;
    carry_last_d = carry_last_q;

    data_d       = data_q;
    mask_d       = mask_q;
    last_d       = last_q;
    valid_d      = valid_q;

    if (advance) begin
      valid_d = 1'b0;
      data_d  = s_axi.data;
      mask_d  = s_axi.mask;
      last_d  = s_axi.last;

      unique case (state_q)
        META: begin
          if (accept && word_in[TX_META_FLAGS_OFF][TX_META_TSO_BIT]) begin
            seg_start   = 1'b1;
            meta_word_d = s_axi.data;
            carry_n_d   = '0;
            state_d     = SEG_META;
          end else if (accept) begin
            valid_d = 1'b1;
            if (!s_axi.last) begin
              state_d = PASS;
            end
          end
        end

        PASS: begin
          valid_d = accept;
          if (accept && s_axi.last) begin
            state_d = META;
          end
        end

        SEG_META: begin
          valid_d    = 1'b1;
          data_d     = {>>{meta_out}};
          mask_d     = '1;
          last_d     = 1'b0;
          hdr_idx_d  = '0;
          seg_left_d = seg_len - LEN_W'(carry_n_q);
          state_d    = first_seg ? HDR0 : REPLAY_HDR;
        end

        HDR0: begin
          valid_d = accept;
          data_d  = hdr_out;
          if (accept) begin
            hdr_d[hdr_idx_q] = s_axi.data;
            hdr_idx_d        = hdr_idx_q + TSO_HDR_IDX_W'(1);
            if (hdr_idx_q == hdr_last) begin
              seg_left_d = seg_left_q - LEN_W'(hdr0_payload);
              state_d    = s_axi.last ? META : PAYLOAD;
            end
          end
        end

        PAYLOAD: begin
          valid_d = accept;
          if (accept && LEN_W'(in_bytes) < seg_left_q) begin
            seg_left_d = seg_left_q - LEN_W'(in_bytes);
            if (s_axi.last) begin
              state_d = META;
            end
          end else if (accept) begin
            mask_d = low_mask(cut);
            last_d = 1'b1;
            if (s_axi.last && in_bytes == cut) begin
              state_d = META;
            end else begin
              seg_start    = 1'b1;
              carry_d      = s_axi.data >> (TX_META_BYTE_W * cut);
              carry_n_d    = in_bytes - cut;
              carry_last_d = s_axi.last;
              state_d      = SEG_META;
            end
          end
        end

        REPLAY_HDR: begin
          valid_d   = 1'b1;
          data_d    = hdr_out;
          mask_d    = replay_mask;
          last_d    = 1'b0;
          hdr_idx_d = hdr_idx_q + TSO_HDR_IDX_W'(1);
          if (hdr_idx_q == hdr_last) begin
            state_d = carry_n_q == '0 ? PAYLOAD : CARRY;
          end
        end

        CARRY: begin
          valid_d = 1'b1;
          data_d  = carry_q;
          mask_d  = low_mask(carry_n_q);
          last_d  = carry_last_q;
          state_d = carry_last_q ? META : PAYLOAD;
        end

        default: begin
          state_d = META;
        end
      endcase
    end
  end

  always_ff @(posedge clk) begin
    if (rst) begin
      state_q      <= META;
      valid_q      <= 1'b0;
      meta_word_q  <= 'x;
      hdr_q        <= 'x;
      hdr_idx_q    <= 'x;
      seg_left_q   <= 'x;
      carry_q      <= 'x;
      carry_n_q    <= 'x;
      carry_last_q <= 'x;
      data_q       <= 'x;
      mask_q       <= 'x;
      last_q       <= 'x;
    end else begin
      state_q      <= state_d;
      valid_q      <= valid_d;
      meta_word_q  <= meta_word_d;
      hdr_q        <= hdr_d;
      hdr_idx_q    <= hdr_idx_d;
      seg_left_q   <= seg_left_d;
      carry_q      <= carry_d;
      carry_n_q    <= carry_n_d;
      carry_last_q <= carry_last_d;
      data_q       <= data_d;
      mask_q       <= mask_d;
      last_q       <= last_d;
    end
  end

  always_comb begin
    m_axi.data  = data_q;
    m_axi.mask  = mask_q;
    m_axi.last  = last_q;
    m_axi.valid = valid_q;
  end

endmodule
