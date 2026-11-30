module rx_queue_xbar
  import nic_regs_pkg::*;
  import rx_meta_pkg::RX_META_BYTE_W;
#(
  parameter  int DATA_W = 256,
  localparam int MASK_W = DATA_W / 8
) (
  input  logic                                                    clk,
  input  logic          [NIC_PORTS-1:0]                           rst,

  input  logic          [NIC_PORTS-1:0][DATA_W-1:0]               data_i,
  input  logic          [NIC_PORTS-1:0][MASK_W-1:0]               mask_i,
  input  logic          [NIC_PORTS-1:0]                           last_i,
  input  logic          [NIC_PORTS-1:0]                           valid_i,
  output logic          [NIC_PORTS-1:0]                           ready_o,
  input  logic          [NIC_PORTS-1:0][RX_META_BYTE_W-1:0]       queue_i,
  input  rx_chan_mask_t [NIC_PORTS-1:0]                           chan_mask_i,
  output logic          [NIC_PORTS-1:0]                           busy_o,

  output logic          [NIC_RX_CHANNELS-1:0][DATA_W-1:0]         data_o,
  output logic          [NIC_RX_CHANNELS-1:0][MASK_W-1:0]         mask_o,
  output logic          [NIC_RX_CHANNELS-1:0]                     last_o,
  output logic          [NIC_RX_CHANNELS-1:0]                     valid_o,
  input  logic          [NIC_RX_CHANNELS-1:0]                     ready_i
);

  rx_chan_mask_t                 claimed;
  rx_chan_mask_t                 busy_all;
  rx_chan_mask_t [NIC_PORTS-1:0] busy;
  rx_chan_mask_t [NIC_PORTS-1:0] owned;
  rx_chan_mask_t [NIC_PORTS-1:0] conn;
  rx_chan_mask_t [NIC_PORTS-1:0] port_valid;
  rx_chan_mask_t [NIC_PORTS-1:0] port_ready;

  always_comb begin
    busy_all = '0;
    for (int p = 0; p < NIC_PORTS; p++) begin
      busy_all  = busy_all | busy[p];
      busy_o[p] = busy[p] != '0;
    end

    claimed = '0;
    for (int p = 0; p < NIC_PORTS; p++) begin
      owned[p] = chan_mask_i[p] & ~claimed & ~busy_all;
      conn[p]  = owned[p] | busy[p];
      claimed  = claimed | chan_mask_i[p];
    end
  end

  for (genvar p = 0; p < NIC_PORTS; p++) begin : g_port
    rx_queue_demux rx_queue_demux_inst (
        .clk        (clk),
        .rst        (rst[p]),
        .queue_i    (queue_i[p]),
        .valid_i    (valid_i[p]),
        .last_i     (last_i[p]),
        .ready_o    (ready_o[p]),
        .chan_mask_i(owned[p]),
        .valid_o    (port_valid[p]),
        .ready_i    (port_ready[p]),
        .busy_o     (busy[p])
    );
  end

  always_comb begin
    for (int p = 0; p < NIC_PORTS; p++) begin
      port_ready[p] = conn[p] & ready_i;
    end
  end

  always_comb begin
    for (int c = 0; c < NIC_RX_CHANNELS; c++) begin
      data_o[c]  = data_i[0];
      mask_o[c]  = mask_i[0];
      last_o[c]  = last_i[0];
      valid_o[c] = 1'b0;
      for (int p = 0; p < NIC_PORTS; p++) begin
        if (conn[p][c]) begin
          data_o[c]  = data_i[p];
          mask_o[c]  = mask_i[p];
          last_o[c]  = last_i[p];
          valid_o[c] = port_valid[p][c];
        end
      end
    end
  end

endmodule
