package tx_meta_pkg;
  import csum_pkg::CSUM_W;

  localparam int TX_META_BYTES      = 32;
  localparam int TX_META_FIELD_W    = 16;
  localparam int TX_META_FLAGS_OFF  = 0;
  localparam int TX_META_START_OFF  = 2;
  localparam int TX_META_OFFSET_OFF = 4;
  localparam int TX_META_LEN_OFF    = 6;
  localparam int TX_META_CSUM_BIT   = 0;
  localparam int TX_META_VLAN_BIT   = 3;
  localparam int TX_META_TCI_OFF    = 24;
  localparam int TX_OFF_W           = TX_META_FIELD_W + 1;

  localparam int TX_META_TSO_BIT       = 1;
  localparam int TX_META_IPV6_BIT      = 2;
  localparam int TX_META_MSS_OFF       = 8;
  localparam int TX_META_HDR_LEN_OFF   = 10;
  localparam int TX_META_L3_POS_OFF    = 11;
  localparam int TX_META_IP_ID_OFF     = 12;
  localparam int TX_META_IP_CSUM_OFF   = 14;
  localparam int TX_META_TCP_SEQ_OFF   = 16;
  localparam int TX_META_TCP_FLAGS_OFF = 20;
  localparam int TX_META_TCP_CSUM_OFF  = 22;
  localparam int TSO_HDR_WORDS         = 4;
  localparam int TSO_HDR_IDX_W         = $clog2(TSO_HDR_WORDS);
  localparam int TX_META_BYTE_W        = 8;
  localparam int TSO_SEQ_W             = 32;

  typedef struct packed {
    logic                       csum;
    logic [TX_META_FIELD_W-1:0] csum_start;
    logic [TX_META_FIELD_W-1:0] csum_offset;
    logic [TX_META_FIELD_W-1:0] frame_len;
    logic                       vlan;
    logic [TX_META_FIELD_W-1:0] vlan_tci;
  } tx_meta_t;

  typedef struct packed {
    logic                       ipv6;
    logic [TX_META_FIELD_W-1:0] mss;
    logic [TX_META_BYTE_W-1:0]  hdr_len;
    logic [TX_META_BYTE_W-1:0]  l3_pos;
    logic [TX_META_FIELD_W-1:0] ip_id;
    logic [TX_META_FIELD_W-1:0] ip_csum_base;
    logic [TSO_SEQ_W-1:0]       tcp_seq;
    logic [TX_META_BYTE_W-1:0]  tcp_flags;
    logic [TX_META_FIELD_W-1:0] tcp_csum_seed;
  } tso_meta_t;

  typedef logic [TX_META_BYTES-1:0][TX_META_BYTE_W-1:0] tx_meta_word_t;

  function automatic logic [TX_META_FIELD_W-1:0] meta_field(input tx_meta_word_t word, input int off);
    return {word[off+1], word[off]};
  endfunction

  function automatic tso_meta_t tso_meta_unpack(input tx_meta_word_t word);
    tso_meta_t meta;
    meta.ipv6          = word[TX_META_FLAGS_OFF][TX_META_IPV6_BIT];
    meta.mss          = meta_field(word, TX_META_MSS_OFF);
    meta.hdr_len       = word[TX_META_HDR_LEN_OFF];
    meta.l3_pos        = word[TX_META_L3_POS_OFF];
    meta.ip_id         = meta_field(word, TX_META_IP_ID_OFF);
    meta.ip_csum_base  = meta_field(word, TX_META_IP_CSUM_OFF);
    meta.tcp_seq       = {meta_field(word, TX_META_TCP_SEQ_OFF + 2), meta_field(word, TX_META_TCP_SEQ_OFF)};
    meta.tcp_flags     = word[TX_META_TCP_FLAGS_OFF];
    meta.tcp_csum_seed = meta_field(word, TX_META_TCP_CSUM_OFF);
    return meta;
  endfunction

  typedef struct packed {
    logic                l4_en;
    logic [TX_OFF_W-1:0] l4_pos;
    logic [CSUM_W-1:0]   l4_csum;
  } csum_result_t;

endpackage
