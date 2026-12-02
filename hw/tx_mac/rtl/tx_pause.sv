module tx_pause
  import pcs_pkg::*;
  import mac_filter_pkg::ETH_ADDR_BYTES;
  import pause_pkg::*;
(
  input  logic                   clk,
  input  logic                   rst,

  input  logic                   paused_i,
  input  logic                   req_valid_i,
  input  pause_req_t             req_i,

         tx_eth_stream_if.slave  s_stream,
         tx_eth_stream_if.master m_stream
);

  localparam int FRAME_WORDS     = (PAUSE_FRAME_BYTES + PCS_PAYLOAD_BYTES - 1) / PCS_PAYLOAD_BYTES;
  localparam int FRAME_BYTES     = FRAME_WORDS * PCS_PAYLOAD_BYTES;
  localparam int WORD_IDX_W      = $clog2(FRAME_WORDS);
  localparam int LAST_WORD_BYTES = PAUSE_FRAME_BYTES % PCS_PAYLOAD_BYTES;
  localparam int FIELD_BYTES     = 2;
  localparam int SA_OFF          = ETH_ADDR_BYTES;
  localparam int TYPE_OFF        = 2 * ETH_ADDR_BYTES;
  localparam int OPCODE_OFF      = TYPE_OFF + FIELD_BYTES;
  localparam int QUANTA_OFF      = OPCODE_OFF + FIELD_BYTES;
  localparam int SYNC_DEPTH      = 2;

  typedef enum logic [1:0] {
    IDLE,
    DATA,
    PAUSE
  } sel_t;

  typedef logic [FRAME_WORDS-1:0][PCS_PAYLOAD_W-1:0] frame_t;

  function automatic frame_t pause_frame(input pause_req_t req);
    logic [FRAME_BYTES-1:0][BYTE_W-1:0] bytes;
    bytes                          = '0;
    bytes[0+:ETH_ADDR_BYTES]       = PAUSE_ADDR;
    bytes[SA_OFF+:ETH_ADDR_BYTES]  = req.addr;
    bytes[TYPE_OFF+:FIELD_BYTES]   = {<<8{MAC_CTRL_TYPE}};
    bytes[OPCODE_OFF+:FIELD_BYTES] = {<<8{PAUSE_OPCODE}};
    bytes[QUANTA_OFF+:FIELD_BYTES] = {<<8{req.quanta}};
    return bytes;
  endfunction

  logic                  paused_sync [SYNC_DEPTH];
  logic                  paused;
  frame_t                frame;
  logic                  frame_last;
  logic                  data_end;

  sel_t                  sel_d;
  sel_t                  sel_q;

  logic                  req_d;
  logic                  req_q;
  pause_req_t            req_data_d;
  pause_req_t            req_data_q;

  pause_req_t            frame_d;
  pause_req_t            frame_q;
  logic [WORD_IDX_W-1:0] word_d;
  logic [WORD_IDX_W-1:0] word_q;

  shift_reg #(
      .DATA_W    (1),
      .PIPE_DEPTH(SYNC_DEPTH)
  ) paused_sync_inst (
      .clk   (clk),
      .rst   (rst),
      .data_i(paused_i),
      .data_o(paused_sync)
  );

  always_comb begin
    paused     = paused_sync[SYNC_DEPTH-1];
    frame      = pause_frame(frame_q);
    frame_last = word_q == WORD_IDX_W'(FRAME_WORDS - 1);
    data_end   = s_stream.valid && m_stream.ready && s_stream.last;
  end

  always_comb begin
    sel_d               = sel_q;
    req_d               = req_q;
    req_data_d          = req_data_q;
    frame_d             = frame_q;
    word_d              = word_q;

    m_stream.data       = s_stream.data;
    m_stream.last_bytes = s_stream.last_bytes;
    m_stream.last       = s_stream.last;
    m_stream.valid      = 1'b0;
    s_stream.ready      = 1'b0;

    unique case (sel_q)
      IDLE: begin
        if (req_q) begin
          sel_d   = PAUSE;
          req_d   = 1'b0;
          frame_d = req_data_q;
          word_d  = '0;
        end else if (!paused) begin
          m_stream.valid = s_stream.valid;
          s_stream.ready = m_stream.ready;
          if (s_stream.valid && !data_end) begin
            sel_d = DATA;
          end
        end
      end

      DATA: begin
        m_stream.valid = s_stream.valid;
        s_stream.ready = m_stream.ready;
        if (data_end) begin
          sel_d = IDLE;
        end
      end

      PAUSE: begin
        m_stream.data       = frame[word_q];
        m_stream.last_bytes = LAST_BYTES_W'(LAST_WORD_BYTES);
        m_stream.last       = frame_last;
        m_stream.valid      = 1'b1;
        if (m_stream.ready) begin
          word_d = word_q + 1'b1;
        end
        if (m_stream.ready && frame_last) begin
          sel_d = IDLE;
        end
      end

      default: begin
        sel_d = IDLE;
      end
    endcase

    if (req_valid_i) begin
      req_d      = 1'b1;
      req_data_d = req_i;
    end
  end

  always_ff @(posedge clk) begin
    if (rst) begin
      sel_q <= IDLE;
      req_q <= 1'b0;
    end else begin
      sel_q <= sel_d;
      req_q <= req_d;
    end
  end

  always_ff @(posedge clk) begin
    req_data_q <= req_data_d;
    frame_q    <= frame_d;
    word_q     <= word_d;
  end

endmodule
