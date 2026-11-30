module rx_flow_table
  import pcs_pkg::BYTE_W;
  import parser_pkg::*;
  import rss_pkg::*;
(
  input  logic                   clk,
  input  logic                   rst,
  input  logic                   cmd_valid_i,
  input  flow_cmd_t              cmd_i,
  input  rx_parse_meta_t         parse_meta_i,
  output logic                   hit_o,
  output logic [RSS_QUEUE_W-1:0] chan_o
);

  localparam int IPV4_ADDR_W = IPV4_ADDR_LEN * BYTE_W;
  localparam int IPV6_ADDR_W = IPV6_ADDR_LEN * BYTE_W;
  localparam int PORTS_W     = PORTS_BYTES * BYTE_W;
  localparam int FOLD_WORDS  = RSS_TUPLE_W / FLOW_IDX_W;

  function automatic logic [FLOW_IDX_W-1:0] flow_idx(input flow_key_t key);
    logic [FLOW_IDX_W-1:0] idx;
    idx = FLOW_IDX_W'(key.l4_proto);
    for (int w = 0; w < FOLD_WORDS; w++) begin
      idx = idx ^ key.addr_ports[w*FLOW_IDX_W+:FLOW_IDX_W];
    end
    return idx;
  endfunction

  flow_key_t               key_d;
  logic                    lookup_d;
  logic [FLOW_IDX_W-1:0]   idx_d;

  flow_key_t               key_q;
  logic                    lookup_q;
  logic [FLOW_IDX_W-1:0]   idx_q;

  flow_key_t               cmp_key_q;
  logic                    cmp_lookup_q;
  logic                    entry_valid_q;
  flow_entry_t             entry;

  logic                    hit_d;
  logic                    hit_q;
  logic [RSS_QUEUE_W-1:0]  chan_q;

  logic [FLOW_ENTRIES-1:0] valid_d;
  logic [FLOW_ENTRIES-1:0] valid_q;
  logic                    wr_en;

  always_comb begin
    key_d          = '0;
    key_d.ip_v6    = parse_meta_i.ip_v6;
    key_d.l4_proto = parse_meta_i.l4_proto;

    unique0 if (parse_meta_i.ip_v6) begin
      key_d.addr_ports[RSS_TUPLE_W-1-:2*IPV6_ADDR_W] = {parse_meta_i.src_addr, parse_meta_i.dst_addr};
      if (parse_meta_i.ports_valid) begin
        key_d.addr_ports[RSS_TUPLE_W-1-2*IPV6_ADDR_W-:PORTS_W] = {parse_meta_i.src_port, parse_meta_i.dst_port};
      end
    end else if (parse_meta_i.ip_v4) begin
      key_d.addr_ports[RSS_TUPLE_W-1-:2*IPV4_ADDR_W] = {
        parse_meta_i.src_addr[IPV4_ADDR_W-1:0], parse_meta_i.dst_addr[IPV4_ADDR_W-1:0]
      };
      if (parse_meta_i.ports_valid) begin
        key_d.addr_ports[RSS_TUPLE_W-1-2*IPV4_ADDR_W-:PORTS_W] = {parse_meta_i.src_port, parse_meta_i.dst_port};
      end
    end

    lookup_d = parse_meta_i.ip_v4 || parse_meta_i.ip_v6;
    idx_d    = flow_idx(key_d);
  end

  always_comb begin
    valid_d = valid_q;
    wr_en   = 1'b0;
    if (cmd_valid_i) begin
      if (cmd_i.flush) begin
        valid_d = '0;
      end else begin
        valid_d[cmd_i.idx] = cmd_i.valid;
        wr_en              = cmd_i.valid;
      end
    end
  end

  bram #(
      .DATA_W($bits(flow_entry_t)),
      .ADDR_W(FLOW_IDX_W)
  ) entry_bram_inst (
      .clk      (clk),
      .wr_en_i  (wr_en),
      .wr_data_i(cmd_i.entry),
      .wr_addr_i(cmd_i.idx),
      .rd_addr_i(idx_q),
      .rd_data_o(entry)
  );

  always_comb begin
    hit_d = cmp_lookup_q && entry_valid_q && entry.key == cmp_key_q;
  end

  always_ff @(posedge clk) begin
    if (rst) begin
      valid_q       <= '0;
      lookup_q      <= 1'b0;
      cmp_lookup_q  <= 1'b0;
      entry_valid_q <= 1'b0;
      hit_q         <= 1'b0;
    end else begin
      valid_q       <= valid_d;
      lookup_q      <= lookup_d;
      cmp_lookup_q  <= lookup_q;
      entry_valid_q <= valid_q[idx_q];
      hit_q         <= hit_d;
    end
  end

  always_ff @(posedge clk) begin
    key_q     <= key_d;
    idx_q     <= idx_d;
    cmp_key_q <= key_q;
    chan_q    <= entry.chan;
  end

  assign hit_o  = hit_q;
  assign chan_o = chan_q;

endmodule
