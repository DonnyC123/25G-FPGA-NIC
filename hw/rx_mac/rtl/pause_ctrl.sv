module pause_ctrl
  import pause_pkg::*;
#(
  parameter  int FIFO_DEPTH = 64,
  localparam int USED_W     = $clog2(FIFO_DEPTH) + 1
) (
  input  logic                      clk,
  input  logic                      rst,
  input  pause_cfg_t                cfg_i,

  input  logic                      rx_pause_i,
  input  logic [PAUSE_QUANTA_W-1:0] rx_quanta_i,
  output logic                      paused_o,

  input  logic [USED_W-1:0]         fifo_used_i,
  output logic                      send_valid_o,
  input  logic                      send_ready_i,
  output logic [PAUSE_QUANTA_W-1:0] send_quanta_o
);

  localparam int                        QUANTUM_W   = $clog2(PAUSE_QUANTUM_WORDS);
  localparam int                        TIMER_W     = PAUSE_QUANTA_W + QUANTUM_W;
  localparam logic [PAUSE_QUANTA_W-1:0] XOFF_QUANTA = '1;
  localparam logic [TIMER_W-1:0]        REFRESH     = {XOFF_QUANTA, QUANTUM_W'(0)} >> 1;
  localparam int                        XOFF_ROWS   = FIFO_DEPTH / 2;
  localparam int                        XON_ROWS    = FIFO_DEPTH / 4;

  logic                      xoff_start;
  logic                      xoff_end;
  logic                      refresh_done;

  logic [TIMER_W-1:0]        timer_d;
  logic [TIMER_W-1:0]        timer_q;
  logic                      paused_d;
  logic                      paused_q;

  logic                      xoff_d;
  logic                      xoff_q;
  logic [TIMER_W-1:0]        refresh_d;
  logic [TIMER_W-1:0]        refresh_q;

  logic                      send_d;
  logic                      send_q;
  logic [PAUSE_QUANTA_W-1:0] quanta_d;
  logic [PAUSE_QUANTA_W-1:0] quanta_q;

  always_comb begin
    timer_d = timer_q;

    if (timer_q != '0) begin
      timer_d = timer_q - 1'b1;
    end

    if (rx_pause_i) begin
      timer_d = {rx_quanta_i, QUANTUM_W'(0)};
    end

    paused_d = cfg_i.rx_en && timer_d != '0;
  end

  always_comb begin
    xoff_d = xoff_q;

    if (fifo_used_i >= USED_W'(XOFF_ROWS)) begin
      xoff_d = 1'b1;
    end

    if (fifo_used_i < USED_W'(XON_ROWS) || !cfg_i.tx_en) begin
      xoff_d = 1'b0;
    end
  end

  always_comb begin
    refresh_done = refresh_q == '0;
    xoff_start   = xoff_d && (!xoff_q || refresh_done);
    xoff_end     = xoff_q && !xoff_d;
  end

  always_comb begin
    refresh_d = refresh_q;
    send_d    = send_q && !send_ready_i;
    quanta_d  = quanta_q;

    if (!refresh_done) begin
      refresh_d = refresh_q - 1'b1;
    end

    if (xoff_start) begin
      refresh_d = REFRESH;
      send_d    = 1'b1;
      quanta_d  = XOFF_QUANTA;
    end

    if (xoff_end) begin
      send_d   = 1'b1;
      quanta_d = '0;
    end
  end

  always_ff @(posedge clk) begin
    if (rst) begin
      timer_q   <= '0;
      paused_q  <= 1'b0;
      xoff_q    <= 1'b0;
      refresh_q <= '0;
      send_q    <= 1'b0;
    end else begin
      timer_q   <= timer_d;
      paused_q  <= paused_d;
      xoff_q    <= xoff_d;
      refresh_q <= refresh_d;
      send_q    <= send_d;
    end
  end

  always_ff @(posedge clk) begin
    quanta_q <= quanta_d;
  end

  assign paused_o      = paused_q;
  assign send_valid_o  = send_q;
  assign send_quanta_o = quanta_q;

endmodule
