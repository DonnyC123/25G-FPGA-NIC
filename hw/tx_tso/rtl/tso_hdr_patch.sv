module tso_hdr_patch
  import tx_meta_pkg::*;
  import csum_pkg::CSUM_W;
#(
  parameter int DATA_W = 256
) (
  input  logic [DATA_W-1:0]          data_i,
  input  logic [TSO_HDR_IDX_W-1:0]   word_idx_i,
  input  logic                       ipv6_i,
  input  logic [TX_META_BYTE_W-1:0]  l3_pos_i,
  input  logic [TX_META_FIELD_W-1:0] l4_pos_i,
  input  logic [TX_META_FIELD_W-1:0] tot_len_i,
  input  logic [TX_META_FIELD_W-1:0] ip_id_i,
  input  logic [CSUM_W-1:0]          ip_check_i,
  input  logic [TSO_SEQ_W-1:0]       seq_i,
  input  logic [TX_META_BYTE_W-1:0]  flags_i,
  input  logic [CSUM_W-1:0]          tcp_check_i,
  output logic [DATA_W-1:0]          data_o
);

  localparam int MASK_W         = DATA_W / TX_META_BYTE_W;
  localparam int LANE_W         = $clog2(MASK_W);
  localparam int POS_W          = TSO_HDR_IDX_W + LANE_W;

  localparam int IP_TOT_LEN_OFF      = 2;
  localparam int IP_ID_OFF           = 4;
  localparam int IP_CHECK_OFF        = 10;
  localparam int IP6_PAYLOAD_LEN_OFF = 4;
  localparam int TCP_SEQ_OFF         = 4;
  localparam int TCP_FLAGS_OFF       = 13;
  localparam int TCP_CHECK_OFF       = 16;

  localparam int FIELDS         = 6;
  localparam int FIELD_BYTES    [FIELDS] = '{2, 2, 2, 4, 1, 2};

  logic [MASK_W-1:0][TX_META_BYTE_W-1:0] bytes_in;
  logic [MASK_W-1:0][TX_META_BYTE_W-1:0] bytes_out;
  logic [FIELDS-1:0]                     field_en;
  logic [FIELDS-1:0][POS_W-1:0]          field_pos;
  logic [FIELDS-1:0][TSO_SEQ_W-1:0]      field_val;
  logic [POS_W-1:0]                      lane_pos;

  always_comb begin
    field_en     = '1;
    field_en[1]  = !ipv6_i;
    field_en[2]  = !ipv6_i;

    field_pos[0] = POS_W'(l3_pos_i) + POS_W'(ipv6_i ? IP6_PAYLOAD_LEN_OFF : IP_TOT_LEN_OFF);
    field_pos[1] = POS_W'(l3_pos_i) + POS_W'(IP_ID_OFF);
    field_pos[2] = POS_W'(l3_pos_i) + POS_W'(IP_CHECK_OFF);
    field_pos[3] = POS_W'(l4_pos_i) + POS_W'(TCP_SEQ_OFF);
    field_pos[4] = POS_W'(l4_pos_i) + POS_W'(TCP_FLAGS_OFF);
    field_pos[5] = POS_W'(l4_pos_i) + POS_W'(TCP_CHECK_OFF);

    field_val[0] = TSO_SEQ_W'(tot_len_i);
    field_val[1] = TSO_SEQ_W'(ip_id_i);
    field_val[2] = TSO_SEQ_W'(ip_check_i);
    field_val[3] = seq_i;
    field_val[4] = TSO_SEQ_W'(flags_i);
    field_val[5] = TSO_SEQ_W'(tcp_check_i);

    bytes_in  = {>>{data_i}};
    bytes_out = bytes_in;
    lane_pos  = '0;
    for (int b = 0; b < MASK_W; b++) begin
      lane_pos = {word_idx_i, LANE_W'(b)};
      for (int f = 0; f < FIELDS; f++) begin
        for (int i = 0; i < FIELD_BYTES[f]; i++) begin
          if (field_en[f] && lane_pos == field_pos[f] + POS_W'(i)) begin
            bytes_out[b] = field_val[f][(FIELD_BYTES[f]-1-i)*TX_META_BYTE_W+:TX_META_BYTE_W];
          end
        end
      end
    end

    data_o = {>>{bytes_out}};
  end

endmodule
