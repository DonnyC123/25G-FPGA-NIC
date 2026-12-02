module tx_queue_xbar
  import nic_regs_pkg::*;
#(
  parameter  int DATA_W = 256,
  localparam int MASK_W = DATA_W / 8
) (
  input  logic                                                    clk,
  input  logic          [NIC_PORTS-1:0]                           rst,

  input  logic          [NIC_TX_CHANNELS-1:0][DATA_W-1:0]         data_i,
  input  logic          [NIC_TX_CHANNELS-1:0][MASK_W-1:0]         mask_i,
  input  tx_chan_mask_t                                           last_i,
  input  tx_chan_mask_t                                           valid_i,
  output tx_chan_mask_t                                           ready_o,
  input  tx_chan_mask_t [NIC_PORTS-1:0]                           chan_mask_i,
  output logic          [NIC_PORTS-1:0]                           busy_o,
  output tx_chan_mask_t [NIC_PORTS-1:0]                           lock_o,

  output logic          [NIC_PORTS-1:0][DATA_W-1:0]               data_o,
  output logic          [NIC_PORTS-1:0][MASK_W-1:0]               mask_o,
  output logic          [NIC_PORTS-1:0]                           last_o,
  output logic          [NIC_PORTS-1:0]                           valid_o,
  input  logic          [NIC_PORTS-1:0]                           ready_i
);

  tx_chan_mask_t                 claimed;
  tx_chan_mask_t                 busy_all;
  tx_chan_mask_t [NIC_PORTS-1:0] busy;
  tx_chan_mask_t [NIC_PORTS-1:0] owned;
  tx_chan_mask_t [NIC_PORTS-1:0] port_ready;

  always_comb begin
    busy_all = '0;
    for (int p = 0; p < NIC_PORTS; p++) begin
      busy_all  = busy_all | busy[p];
      busy_o[p] = busy[p] != '0;
      lock_o[p] = busy[p];
    end

    claimed = '0;
    for (int p = 0; p < NIC_PORTS; p++) begin
      owned[p] = chan_mask_i[p] & ~claimed & ~busy_all;
      claimed  = claimed | chan_mask_i[p];
    end

    ready_o = '0;
    for (int p = 0; p < NIC_PORTS; p++) begin
      ready_o = ready_o | port_ready[p];
    end
  end

  for (genvar p = 0; p < NIC_PORTS; p++) begin : g_port
    tx_queue_arb #(
        .DATA_W(DATA_W)
    ) tx_queue_arb_inst (
        .clk        (clk),
        .rst        (rst[p]),
        .data_i     (data_i),
        .mask_i     (mask_i),
        .last_i     (last_i),
        .valid_i    (valid_i),
        .ready_o    (port_ready[p]),
        .chan_mask_i(owned[p]),
        .busy_o     (busy[p]),
        .data_o     (data_o[p]),
        .mask_o     (mask_o[p]),
        .last_o     (last_o[p]),
        .valid_o    (valid_o[p]),
        .ready_i    (ready_i[p])
    );
  end

endmodule
