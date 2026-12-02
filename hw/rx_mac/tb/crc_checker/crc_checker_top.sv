module crc_checker_top
  import pcs_pkg::*;
(
  input  logic                    clk,
  input  logic                    rst,

  input  logic [ETH_DATA_W-1:0]   data_i,
  input  logic [LAST_BYTES_W-1:0] last_bytes_i,
  input  logic                    valid_i,
  input  logic                    last_i,
  input  logic                    drop_i,

  output logic [ETH_DATA_W-1:0]   data_q,
  output logic [LAST_BYTES_W-1:0] last_bytes_q,
  output logic                    valid_q,
  output logic                    last_q,
  output logic                    drop_q,
  output logic                    drop_o
);

  rx_eth_stream_t eth_stream;

  always_ff @(posedge clk) begin
    data_q       <= data_i;
    last_bytes_q <= last_bytes_i;
    valid_q      <= valid_i;
    last_q       <= last_i;
    drop_q       <= drop_i;
  end

  always_comb begin
    eth_stream.data       = data_i;
    eth_stream.last_bytes = last_bytes_i;
    eth_stream.valid      = valid_i;
    eth_stream.last       = last_i;
    eth_stream.drop       = drop_i;
  end

  crc_checker crc_checker_inst (
      .clk         (clk),
      .rst         (rst),
      .eth_stream_i(eth_stream),
      .drop_o      (drop_o)
  );

endmodule
