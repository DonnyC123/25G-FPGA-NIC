package pause_pkg;
  import mac_filter_pkg::ETH_ADDR_W;

  localparam int                    PAUSE_QUANTA_W      = 16;
  localparam int                    PAUSE_QUANTUM_WORDS = 8;
  localparam logic [ETH_ADDR_W-1:0] PAUSE_ADDR          = 48'h01_00_00_C2_80_01;
  localparam logic [15:0]           MAC_CTRL_TYPE       = 16'h8808;
  localparam logic [15:0]           PAUSE_OPCODE        = 16'h0001;
  localparam int                    PAUSE_FRAME_BYTES   = 18;

  typedef struct packed {
    logic tx_en;
    logic rx_en;
  } pause_cfg_t;

  typedef struct packed {
    logic [ETH_ADDR_W-1:0]     addr;
    logic [PAUSE_QUANTA_W-1:0] quanta;
  } pause_req_t;

endpackage
