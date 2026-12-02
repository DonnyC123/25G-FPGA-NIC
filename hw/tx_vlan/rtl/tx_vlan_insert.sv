module tx_vlan_insert
  import parser_pkg::*;
  import tx_meta_pkg::tx_meta_t;
  import pcs_pkg::BYTE_W;
(
  input  logic                clk,
  input  logic                rst,
         axi_stream_if.slave  s_axi,
  input  tx_meta_t            meta_i,
         axi_stream_if.master m_axi
);

  localparam int DATA_W     = s_axi.DATA_W;
  localparam int MASK_W     = s_axi.MASK_W;
  localparam int COUNT_W    = $clog2(MASK_W + 1);
  localparam int TAG_W      = VLAN_TAG_BYTES * BYTE_W;
  localparam int HEAD_W     = ETH_TYPE_OFF * BYTE_W;
  localparam int KEEP_BYTES = MASK_W - VLAN_TAG_BYTES;

  typedef enum logic [1:0] {
    FIRST,
    BODY,
    TAIL
  } state_t;

  function automatic logic [MASK_W-1:0] low_mask(input logic [COUNT_W-1:0] bytes);
    for (int i = 0; i < MASK_W; i++) begin
      low_mask[i] = COUNT_W'(i) < bytes;
    end
  endfunction

  logic                advance;
  logic                accept;
  logic                insert;
  logic [COUNT_W-1:0]  in_bytes;
  logic                fits;
  logic [TAG_W-1:0]    tag;
  logic [DATA_W-1:0]   tag_word;
  logic [DATA_W-1:0]   shifted;

  state_t              state_d;
  state_t              state_q;
  logic                insert_d;
  logic                insert_q;
  logic [TAG_W-1:0]    carry_d;
  logic [TAG_W-1:0]    carry_q;
  logic [COUNT_W-1:0]  carry_n_d;
  logic [COUNT_W-1:0]  carry_n_q;

  logic [DATA_W-1:0]   data_d;
  logic [DATA_W-1:0]   data_q;
  logic [MASK_W-1:0]   mask_d;
  logic [MASK_W-1:0]   mask_q;
  logic                last_d;
  logic                last_q;
  logic                valid_d;
  logic                valid_q;

  always_comb begin
    advance     = !valid_q || m_axi.ready;
    s_axi.ready = advance && state_q != TAIL;
    accept      = s_axi.valid && s_axi.ready;
    insert      = state_q == FIRST ? meta_i.vlan : insert_q;

    in_bytes    = COUNT_W'($countones(s_axi.mask));
    fits        = in_bytes <= COUNT_W'(KEEP_BYTES);
    tag         = {<<BYTE_W{ETHERTYPE_VLAN, meta_i.vlan_tci}};
    tag_word    = {s_axi.data[DATA_W-TAG_W-1:HEAD_W], tag, s_axi.data[HEAD_W-1:0]};
    shifted     = {s_axi.data[DATA_W-TAG_W-1:0], carry_q};
  end

  always_comb begin
    state_d   = state_q;
    insert_d  = insert_q;
    carry_d   = carry_q;
    carry_n_d = carry_n_q;

    data_d    = data_q;
    mask_d    = mask_q;
    last_d    = last_q;
    valid_d   = valid_q;

    if (advance) begin
      valid_d = 1'b0;
    end

    unique case (state_q)
      FIRST, BODY: begin
        if (accept) begin
          valid_d  = 1'b1;
          insert_d = insert;
          data_d   = s_axi.data;
          mask_d   = s_axi.mask;
          last_d   = s_axi.last;
          state_d  = s_axi.last ? FIRST : BODY;
          if (insert) begin
            data_d    = state_q == FIRST ? tag_word : shifted;
            mask_d    = s_axi.last && fits ? low_mask(in_bytes + COUNT_W'(VLAN_TAG_BYTES)) : '1;
            last_d    = s_axi.last && fits;
            carry_d   = s_axi.data[DATA_W-1-:TAG_W];
            carry_n_d = in_bytes - COUNT_W'(KEEP_BYTES);
            if (s_axi.last && !fits) begin
              state_d = TAIL;
            end
          end
        end
      end

      TAIL: begin
        if (advance) begin
          valid_d = 1'b1;
          data_d  = DATA_W'(carry_q);
          mask_d  = low_mask(carry_n_q);
          last_d  = 1'b1;
          state_d = FIRST;
        end
      end

      default: begin
        state_d = FIRST;
      end
    endcase
  end

  always_ff @(posedge clk) begin
    if (rst) begin
      state_q <= FIRST;
      valid_q <= 1'b0;
    end else begin
      state_q <= state_d;
      valid_q <= valid_d;
    end
  end

  always_ff @(posedge clk) begin
    insert_q  <= insert_d;
    carry_q   <= carry_d;
    carry_n_q <= carry_n_d;
    data_q    <= data_d;
    mask_q    <= mask_d;
    last_q    <= last_d;
  end

  assign m_axi.data  = data_q;
  assign m_axi.mask  = mask_q;
  assign m_axi.last  = last_q;
  assign m_axi.valid = valid_q;

endmodule
