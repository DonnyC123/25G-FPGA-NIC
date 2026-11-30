module rx_queue_demux
  import nic_regs_pkg::*;
  import rx_meta_pkg::RX_META_BYTE_W;
(
  input  logic                      clk,
  input  logic                      rst,
  input  logic [RX_META_BYTE_W-1:0] queue_i,
  input  logic                      valid_i,
  input  logic                      last_i,
  output logic                      ready_o,
  input  rx_chan_mask_t             chan_mask_i,
  output rx_chan_mask_t             valid_o,
  input  rx_chan_mask_t             ready_i,
  output rx_chan_mask_t             busy_o
);

  localparam int CHAN_W = $clog2(NIC_RX_CHANNELS);

  logic [CHAN_W-1:0] queue;
  logic [CHAN_W-1:0] fallback;
  logic [CHAN_W-1:0] target;
  logic [CHAN_W-1:0] sel;
  logic              enabled;

  logic              first_d;
  logic              first_q;
  logic [CHAN_W-1:0] sel_d;
  logic [CHAN_W-1:0] sel_q;

  always_comb begin
    queue    = queue_i[CHAN_W-1:0];
    fallback = '0;
    for (int c = NIC_RX_CHANNELS - 1; c >= 0; c--) begin
      if (chan_mask_i[c]) begin
        fallback = CHAN_W'(c);
      end
    end
    target  = chan_mask_i[queue] ? queue : fallback;
    sel     = first_q ? target : sel_q;
    enabled = !first_q || chan_mask_i != '0;

    valid_o      = '0;
    valid_o[sel] = valid_i && enabled;
    ready_o      = enabled && ready_i[sel];

    busy_o = first_q ? '0 : rx_chan_mask_t'(1) << sel_q;

    first_d = first_q;
    sel_d   = sel_q;
    if (valid_i && ready_o) begin
      first_d = last_i;
      sel_d   = sel;
    end
  end

  always_ff @(posedge clk) begin
    if (rst) begin
      first_q <= 1'b1;
      sel_q   <= 'x;
    end else begin
      first_q <= first_d;
      sel_q   <= sel_d;
    end
  end

endmodule
