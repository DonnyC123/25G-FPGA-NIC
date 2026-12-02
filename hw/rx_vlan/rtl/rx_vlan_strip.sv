module rx_vlan_strip
  import parser_pkg::*;
  import rx_meta_pkg::*;
  import csum_pkg::*;
  import pcs_pkg::BYTE_W;
(
  input  logic                      clk,
  input  logic                      rst,
  input  logic                      en_i,
         axi_stream_if.slave        s_axi,
         axi_stream_if.master       m_axi,
  output logic [RX_META_BYTE_W-1:0] queue_o
);

  localparam int DATA_W    = s_axi.DATA_W;
  localparam int MASK_W    = s_axi.MASK_W;
  localparam int COUNT_W   = $clog2(MASK_W + 1);
  localparam int TAG_W     = VLAN_TAG_BYTES * BYTE_W;
  localparam int HEAD_W    = ETH_TYPE_OFF * BYTE_W;
  localparam int KEEP_W    = DATA_W - TAG_W;
  localparam int TCI_OFF   = ETH_TYPE_OFF + ETHERTYPE_BYTES;
  localparam int INNER_OFF = ETH_TYPE_OFF + VLAN_TAG_BYTES;

  typedef enum logic [1:0] {
    META,
    FIRST,
    BODY,
    TAIL
  } state_t;

  typedef logic [MASK_W-1:0][BYTE_W-1:0] bytes_t;

  function automatic logic [MASK_W-1:0] low_mask(input logic [COUNT_W-1:0] bytes);
    for (int i = 0; i < MASK_W; i++) begin
      low_mask[i] = COUNT_W'(i) < bytes;
    end
  endfunction

  logic                 advance;
  logic                 accept;
  bytes_t               in_bytes;
  bytes_t               meta_bytes;
  bytes_t               meta_out;
  logic [COUNT_W-1:0]   in_count;
  logic                 fits;
  logic                 strip;
  logic [CSUM_W-1:0]    csum;
  logic [CSUM_W-1:0]    tci;
  logic [CSUM_W-1:0]    tci_n;
  logic [CSUM_W-1:0]    inner_n;
  logic [CSUM_W-1:0]    csum_fixed;
  logic [KEEP_W-1:0]    untag;
  logic [DATA_W-1:0]    shifted;

  state_t               state_d;
  state_t               state_q;
  logic [DATA_W-1:0]    meta_d;
  logic [DATA_W-1:0]    meta_q;
  logic                 strip_d;
  logic                 strip_q;
  logic [DATA_W-1:0]    hold_d;
  logic [DATA_W-1:0]    hold_q;
  logic [COUNT_W-1:0]   hold_n_d;
  logic [COUNT_W-1:0]   hold_n_q;

  logic [DATA_W-1:0]    data_d;
  logic [DATA_W-1:0]    data_q;
  logic [MASK_W-1:0]    mask_d;
  logic [MASK_W-1:0]    mask_q;
  logic                 last_d;
  logic                 last_q;
  logic                 valid_d;
  logic                 valid_q;

  always_comb begin
    advance     = !valid_q || m_axi.ready;
    s_axi.ready = state_q == META || (advance && state_q != TAIL);
    accept      = s_axi.valid && s_axi.ready;

    in_bytes    = s_axi.data;
    meta_bytes  = meta_q;
    in_count    = COUNT_W'($countones(s_axi.mask));
    fits        = in_count <= COUNT_W'(VLAN_TAG_BYTES);
    strip       = en_i && !s_axi.last && {in_bytes[ETH_TYPE_OFF], in_bytes[ETH_TYPE_OFF+1]} == ETHERTYPE_VLAN;

    csum        = {meta_bytes[RX_META_CSUM_OFF], meta_bytes[RX_META_CSUM_OFF+1]};
    tci         = {in_bytes[TCI_OFF], in_bytes[TCI_OFF+1]};
    tci_n       = ~tci;
    inner_n     = ~{in_bytes[INNER_OFF], in_bytes[INNER_OFF+1]};
    csum_fixed  = ones_sum_fold(CSUM_ACCUM_W'(csum) + CSUM_ACCUM_W'(tci_n) + CSUM_ACCUM_W'(inner_n));

    untag       = {s_axi.data[DATA_W-1:HEAD_W+TAG_W], s_axi.data[HEAD_W-1:0]};
    shifted     = {s_axi.data[TAG_W-1:0], hold_q[KEEP_W-1:0]};
  end

  always_comb begin
    meta_out = meta_bytes;
    if (strip) begin
      meta_out[RX_META_CSUM_OFF]                     = csum_fixed[CSUM_W-1-:BYTE_W];
      meta_out[RX_META_CSUM_OFF+1]                   = csum_fixed[BYTE_W-1:0];
      meta_out[RX_META_TCI_OFF]                      = tci[BYTE_W-1:0];
      meta_out[RX_META_TCI_OFF+1]                    = tci[CSUM_W-1-:BYTE_W];
      meta_out[RX_META_FLAGS_OFF][RX_META_VLAN_BIT]  = 1'b1;
    end
  end

  always_comb begin
    state_d  = state_q;
    meta_d   = meta_q;
    strip_d  = strip_q;
    hold_d   = hold_q;
    hold_n_d = hold_n_q;

    data_d   = data_q;
    mask_d   = mask_q;
    last_d   = last_q;
    valid_d  = valid_q;

    if (advance) begin
      valid_d = 1'b0;
    end

    unique case (state_q)
      META: begin
        if (accept) begin
          meta_d  = s_axi.data;
          state_d = FIRST;
        end
      end

      FIRST: begin
        if (accept) begin
          valid_d  = 1'b1;
          data_d   = meta_out;
          mask_d   = '1;
          last_d   = 1'b0;
          strip_d  = strip;
          hold_d   = strip ? DATA_W'(untag) : s_axi.data;
          hold_n_d = in_count;
          state_d  = s_axi.last ? TAIL : BODY;
        end
      end

      BODY: begin
        if (accept) begin
          valid_d  = 1'b1;
          data_d   = strip_q ? shifted : hold_q;
          mask_d   = '1;
          last_d   = 1'b0;
          hold_d   = strip_q ? DATA_W'(s_axi.data[DATA_W-1:TAG_W]) : s_axi.data;
          hold_n_d = strip_q ? in_count - COUNT_W'(VLAN_TAG_BYTES) : in_count;
          if (s_axi.last) begin
            state_d = TAIL;
          end
          if (s_axi.last && strip_q && fits) begin
            mask_d  = low_mask(in_count + COUNT_W'(MASK_W - VLAN_TAG_BYTES));
            last_d  = 1'b1;
            state_d = META;
          end
        end
      end

      TAIL: begin
        if (advance) begin
          valid_d = 1'b1;
          data_d  = hold_q;
          mask_d  = low_mask(hold_n_q);
          last_d  = 1'b1;
          state_d = META;
        end
      end

      default: begin
        state_d = META;
      end
    endcase
  end

  always_ff @(posedge clk) begin
    if (rst) begin
      state_q <= META;
      valid_q <= 1'b0;
    end else begin
      state_q <= state_d;
      valid_q <= valid_d;
    end
  end

  always_ff @(posedge clk) begin
    meta_q   <= meta_d;
    strip_q  <= strip_d;
    hold_q   <= hold_d;
    hold_n_q <= hold_n_d;
    data_q   <= data_d;
    mask_q   <= mask_d;
    last_q   <= last_d;
  end

  assign m_axi.data  = data_q;
  assign m_axi.mask  = mask_q;
  assign m_axi.last  = last_q;
  assign m_axi.valid = valid_q;
  assign queue_o     = meta_bytes[RX_META_QUEUE_OFF];

endmodule
