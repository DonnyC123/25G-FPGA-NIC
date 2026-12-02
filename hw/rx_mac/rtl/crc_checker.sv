module crc_checker
  import pcs_pkg::*;
  import crc32_pkg::*;
(
  input  logic           clk,
  input  logic           rst,
  input  rx_eth_stream_t eth_stream_i,
  output logic           drop_o
);

  logic [CRC_W-1:0] crc_d;
  logic [CRC_W-1:0] crc_q;

  logic [CRC_W-1:0]          crc_by_bytes [ETH_DATA_BYTES];
  logic [CRC_W-1:0]          crc_next;
  logic                      frame_end;

  logic [ETH_DATA_BYTES-1:0] ok_d;
  logic [ETH_DATA_BYTES-1:0] ok_q;
  logic [LAST_BYTES_W-1:0]   last_bytes_q;
  logic                      frame_end_q;

  crc32_word #(
      .BYTES(ETH_DATA_BYTES)
  ) crc32_word_inst (
      .crc_i         (crc_q),
      .data_i        (eth_stream_i.data),
      .crc_by_bytes_o(crc_by_bytes),
      .crc_next_o    (crc_next)
  );

  always_comb begin
    for (int b = 0; b < ETH_DATA_BYTES; b++) begin
      ok_d[b] = crc_by_bytes[b] == CRC32_RESIDUE;
    end
    frame_end = eth_stream_i.valid && eth_stream_i.last;
  end

  always_comb begin
    crc_d = crc_q;

    if (eth_stream_i.valid) begin
      crc_d = crc_next;
    end

    if (frame_end || eth_stream_i.drop) begin
      crc_d = CRC_INIT;
    end
  end

  always_ff @(posedge clk) begin
    if (rst) begin
      crc_q       <= CRC_INIT;
      frame_end_q <= 1'b0;
    end else begin
      crc_q       <= crc_d;
      frame_end_q <= frame_end;
    end
  end

  always_ff @(posedge clk) begin
    ok_q         <= ok_d;
    last_bytes_q <= eth_stream_i.last_bytes;
  end

  assign drop_o = frame_end_q && !ok_q[last_bytes_q];

endmodule
