module mac_filter
  import pcs_pkg::rx_eth_stream_t;
  import crc32_pkg::*;
  import mac_filter_pkg::*;
(
  input  logic            clk,
  input  logic            rst,
  input  rx_eth_stream_t  eth_stream_i,
  input  mac_filter_cfg_t cfg_i,
  output logic            drop_o
);

  logic                  frame_end;
  logic                  first_d;
  logic                  first_q;
  logic [ETH_ADDR_W-1:0] dmac_d;
  logic [ETH_ADDR_W-1:0] dmac_q;

  logic [CRC_W-1:0]      crc;
  logic [MC_HASH_W-1:0]  hash_d;
  logic [MC_HASH_W-1:0]  hash_q;
  logic                  bcast_d;
  logic                  bcast_q;
  logic                  mcast_d;
  logic                  mcast_q;
  logic                  ucast_d;
  logic                  ucast_q;
  logic                  pass_d;
  logic                  pass_q;

  always_comb begin
    frame_end = eth_stream_i.valid && eth_stream_i.last;

    first_d = first_q;
    dmac_d  = dmac_q;
    if (eth_stream_i.valid) begin
      first_d = 1'b0;
      if (first_q) begin
        dmac_d = eth_stream_i.data[ETH_ADDR_W-1:0];
      end
    end
    if (frame_end || eth_stream_i.drop) begin
      first_d = 1'b1;
    end
  end

  always_comb begin
    crc = CRC_INIT;
    for (int b = 0; b < ETH_ADDR_BYTES; b++) begin
      crc = crc32_byte(crc, dmac_q[b*BYTE_W+:BYTE_W]);
    end

    hash_d  = crc[CRC_W-1-:MC_HASH_W];
    bcast_d = &dmac_q;
    mcast_d = dmac_q[0];
    ucast_d = dmac_q == cfg_i.addr;
    pass_d  = cfg_i.promisc || bcast_q || ucast_q || (mcast_q && (cfg_i.allmulti || cfg_i.mc_hash[hash_q]));
  end

  always_ff @(posedge clk) begin
    if (rst) begin
      first_q <= 1'b1;
    end else begin
      first_q <= first_d;
    end
  end

  always_ff @(posedge clk) begin
    dmac_q  <= dmac_d;
    hash_q  <= hash_d;
    bcast_q <= bcast_d;
    mcast_q <= mcast_d;
    ucast_q <= ucast_d;
    pass_q  <= pass_d;
  end

  assign drop_o = frame_end && !pass_q;

endmodule
