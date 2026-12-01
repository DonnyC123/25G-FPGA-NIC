package mac_filter_pkg;

  localparam int ETH_ADDR_BYTES = 6;
  localparam int ETH_ADDR_W     = ETH_ADDR_BYTES * 8;
  localparam int MC_HASH_SIZE   = 64;
  localparam int MC_HASH_W      = $clog2(MC_HASH_SIZE);

  typedef struct packed {
    logic                    promisc;
    logic                    allmulti;
    logic [MC_HASH_SIZE-1:0] mc_hash;
    logic [ETH_ADDR_W-1:0]   addr;
  } mac_filter_cfg_t;

endpackage
