module tx_tso_top #(
  parameter int AXI_DATA_W = 256
) (
  input logic axi_clk,
  input logic axi_rst
);

  axi_stream_if #(.DATA_W(AXI_DATA_W)) s_axi ();
  axi_stream_if #(.DATA_W(AXI_DATA_W)) tso_axi ();
  axi_stream_if #(.DATA_W(AXI_DATA_W)) m_axi ();

  tx_tso tx_tso_inst (
      .clk  (axi_clk),
      .rst  (axi_rst),
      .s_axi(s_axi),
      .m_axi(tso_axi)
  );

  tx_pack tx_pack_inst (
      .clk  (axi_clk),
      .rst  (axi_rst),
      .s_axi(tso_axi),
      .m_axi(m_axi)
  );

endmodule
