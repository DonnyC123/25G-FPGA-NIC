module pause_detect
  import pcs_pkg::*;
  import mac_filter_pkg::ETH_ADDR_W;
  import pause_pkg::*;
(
  input  logic                      clk,
  input  logic                      rst,
  input  rx_eth_stream_t            eth_stream_i,
  output logic                      pause_o,
  output logic [PAUSE_QUANTA_W-1:0] quanta_o
);

  localparam int                WORD_W      = 2;
  localparam int                ADDR_WORD   = 0;
  localparam int                CTRL_WORD   = 1;
  localparam int                QUANTA_WORD = 2;
  localparam int                CTRL_W      = 32;
  localparam logic [CTRL_W-1:0] CTRL_MATCH  = {
    PAUSE_OPCODE[7:0], PAUSE_OPCODE[15:8], MAC_CTRL_TYPE[7:0], MAC_CTRL_TYPE[15:8]
  };

  logic                      frame_end;
  logic                      addr_hit;
  logic                      ctrl_hit;

  logic [WORD_W-1:0]         word_d;
  logic [WORD_W-1:0]         word_q;

  logic                      addr_hit_d;
  logic                      addr_hit_q;
  logic                      ctrl_hit_d;
  logic                      ctrl_hit_q;

  logic                      pause_d;
  logic                      pause_q;
  logic [PAUSE_QUANTA_W-1:0] quanta_d;
  logic [PAUSE_QUANTA_W-1:0] quanta_q;

  always_comb begin
    frame_end = eth_stream_i.valid && eth_stream_i.last;
    addr_hit  = eth_stream_i.data[ETH_ADDR_W-1:0] == PAUSE_ADDR;
    ctrl_hit  = eth_stream_i.data[ETH_DATA_W-1-:CTRL_W] == CTRL_MATCH;
  end

  always_comb begin
    word_d = word_q;

    if (eth_stream_i.valid && word_q != WORD_W'(QUANTA_WORD + 1)) begin
      word_d = word_q + 1'b1;
    end

    if (frame_end || eth_stream_i.drop) begin
      word_d = '0;
    end
  end

  always_comb begin
    addr_hit_d = addr_hit_q;
    ctrl_hit_d = ctrl_hit_q;
    pause_d    = pause_q;
    quanta_d   = quanta_q;

    if (eth_stream_i.valid && word_q == WORD_W'(ADDR_WORD)) begin
      addr_hit_d = addr_hit;
      pause_d    = 1'b0;
    end

    if (eth_stream_i.valid && word_q == WORD_W'(CTRL_WORD)) begin
      ctrl_hit_d = addr_hit_q && ctrl_hit;
    end

    if (eth_stream_i.valid && word_q == WORD_W'(QUANTA_WORD)) begin
      pause_d  = ctrl_hit_q;
      quanta_d = {<<8{eth_stream_i.data[PAUSE_QUANTA_W-1:0]}};
    end
  end

  always_ff @(posedge clk) begin
    if (rst) begin
      word_q  <= '0;
      pause_q <= 1'b0;
    end else begin
      word_q  <= word_d;
      pause_q <= pause_d;
    end
  end

  always_ff @(posedge clk) begin
    addr_hit_q <= addr_hit_d;
    ctrl_hit_q <= ctrl_hit_d;
    quanta_q   <= quanta_d;
  end

  assign pause_o  = frame_end && pause_q;
  assign quanta_o = quanta_q;

endmodule
