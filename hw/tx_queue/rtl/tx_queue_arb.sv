module tx_queue_arb
  import nic_regs_pkg::*;
#(
  parameter  int DATA_W = 256,
  localparam int MASK_W = DATA_W / 8
) (
  input  logic                                            clk,
  input  logic                                            rst,

  input  logic          [NIC_TX_CHANNELS-1:0][DATA_W-1:0] data_i,
  input  logic          [NIC_TX_CHANNELS-1:0][MASK_W-1:0] mask_i,
  input  tx_chan_mask_t                                   last_i,
  input  tx_chan_mask_t                                   valid_i,
  output tx_chan_mask_t                                   ready_o,
  input  tx_chan_mask_t                                   chan_mask_i,
  output tx_chan_mask_t                                   busy_o,

  output logic          [DATA_W-1:0]                      data_o,
  output logic          [MASK_W-1:0]                      mask_o,
  output logic                                            last_o,
  output logic                                            valid_o,
  input  logic                                            ready_i
);

  localparam int CHAN_W = $clog2(NIC_TX_CHANNELS);

  tx_chan_mask_t     req;
  logic [CHAN_W-1:0] sel;
  logic              found;
  logic              advance;
  logic              accept;

  tx_chan_mask_t     lock_d;
  tx_chan_mask_t     lock_q;
  logic [CHAN_W-1:0] prev_d;
  logic [CHAN_W-1:0] prev_q;

  logic [DATA_W-1:0] data_d;
  logic [DATA_W-1:0] data_q;
  logic [MASK_W-1:0] mask_d;
  logic [MASK_W-1:0] mask_q;
  logic              last_d;
  logic              last_q;
  logic              valid_d;
  logic              valid_q;

  always_comb begin
    req   = valid_i & (lock_q != '0 ? lock_q : chan_mask_i);
    sel   = prev_q;
    found = 1'b0;
    for (int i = 1; i <= NIC_TX_CHANNELS; i++) begin
      if (!found && req[CHAN_W'(prev_q + i)]) begin
        sel   = CHAN_W'(prev_q + i);
        found = 1'b1;
      end
    end

    advance      = !valid_q || ready_i;
    accept       = advance && found;
    ready_o      = '0;
    ready_o[sel] = accept;
    busy_o       = lock_q;
  end

  always_comb begin
    lock_d  = lock_q;
    prev_d  = prev_q;
    data_d  = data_q;
    mask_d  = mask_q;
    last_d  = last_q;
    valid_d = valid_q && !ready_i;

    if (accept) begin
      lock_d  = last_i[sel] ? '0 : tx_chan_mask_t'(1) << sel;
      prev_d  = sel;
      data_d  = data_i[sel];
      mask_d  = mask_i[sel];
      last_d  = last_i[sel];
      valid_d = 1'b1;
    end
  end

  always_ff @(posedge clk) begin
    if (rst) begin
      lock_q  <= '0;
      prev_q  <= CHAN_W'(NIC_TX_CHANNELS - 1);
      valid_q <= 1'b0;
    end else begin
      lock_q  <= lock_d;
      prev_q  <= prev_d;
      valid_q <= valid_d;
    end
  end

  always_ff @(posedge clk) begin
    data_q <= data_d;
    mask_q <= mask_d;
    last_q <= last_d;
  end

  assign data_o  = data_q;
  assign mask_o  = mask_q;
  assign last_o  = last_q;
  assign valid_o = valid_q;

endmodule
