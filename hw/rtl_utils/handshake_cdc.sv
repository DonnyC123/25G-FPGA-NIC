module handshake_cdc #(
  parameter int DATA_W     = 32,
  parameter int SYNC_DEPTH = 2
) (
  input  logic              src_clk,
  input  logic              src_rst,
  input  logic [DATA_W-1:0] src_data_i,
  input  logic              src_valid_i,
  output logic              src_ready_o,

  input  logic              dst_clk,
  input  logic              dst_rst,
  output logic [DATA_W-1:0] dst_data_o,
  output logic              dst_valid_o
);

  logic [DATA_W-1:0] hold_d;
  logic [DATA_W-1:0] hold_q;
  logic              req_d;
  logic              req_q;
  logic              ack_d;
  logic              ack_q;
  logic              take;

  (* ASYNC_REG = "TRUE" *) logic [SYNC_DEPTH-1:0] req_sync_q;
  (* ASYNC_REG = "TRUE" *) logic [SYNC_DEPTH-1:0] ack_sync_q;

  always_comb begin
    src_ready_o = req_q == ack_sync_q[SYNC_DEPTH-1];
    take        = src_valid_i && src_ready_o;
    hold_d      = hold_q;
    req_d       = req_q;

    if (take) begin
      hold_d = src_data_i;
      req_d  = !req_q;
    end
  end

  always_ff @(posedge src_clk) begin
    if (src_rst) begin
      req_q <= 1'b0;
    end else begin
      req_q <= req_d;
    end
  end

  always_ff @(posedge src_clk) begin
    hold_q <= hold_d;
  end

  always_ff @(posedge dst_clk) begin
    if (dst_rst) begin
      req_sync_q <= '0;
    end else begin
      req_sync_q <= {req_sync_q[SYNC_DEPTH-2:0], req_q};
    end
  end

  always_comb begin
    dst_valid_o = req_sync_q[SYNC_DEPTH-1] != ack_q;
    ack_d       = req_sync_q[SYNC_DEPTH-1];
  end

  always_ff @(posedge dst_clk) begin
    if (dst_rst) begin
      ack_q <= 1'b0;
    end else begin
      ack_q <= ack_d;
    end
  end

  always_ff @(posedge src_clk) begin
    if (src_rst) begin
      ack_sync_q <= '0;
    end else begin
      ack_sync_q <= {ack_sync_q[SYNC_DEPTH-2:0], ack_q};
    end
  end

  assign dst_data_o = hold_q;

endmodule
