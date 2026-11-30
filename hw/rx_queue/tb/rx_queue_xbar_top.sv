module rx_queue_xbar_top
  import nic_regs_pkg::*;
  import rx_meta_pkg::*;
#(
  parameter int AXI_DATA_W = 256
) (
  input  logic                 axi_clk,
  input  logic                 axi_rst,
  input  rx_chan_mask_t        chan_mask_0_i,
  input  rx_chan_mask_t        chan_mask_1_i,
  output logic [NIC_PORTS-1:0] busy_o
);

  localparam int MASK_W = AXI_DATA_W / 8;

  axi_stream_if #(.DATA_W(AXI_DATA_W)) s_axi_0 ();
  axi_stream_if #(.DATA_W(AXI_DATA_W)) s_axi_1 ();
  axi_stream_if #(.DATA_W(AXI_DATA_W)) m_axi_0 ();
  axi_stream_if #(.DATA_W(AXI_DATA_W)) m_axi_1 ();
  axi_stream_if #(.DATA_W(AXI_DATA_W)) m_axi_2 ();
  axi_stream_if #(.DATA_W(AXI_DATA_W)) m_axi_3 ();

  logic [NIC_RX_CHANNELS-1:0][AXI_DATA_W-1:0] data;
  logic [NIC_RX_CHANNELS-1:0][MASK_W-1:0]     mask;
  logic [NIC_RX_CHANNELS-1:0]                 last;
  logic [NIC_RX_CHANNELS-1:0]                 valid;
  logic [NIC_PORTS-1:0]                       ready;

  rx_queue_xbar #(
      .DATA_W(AXI_DATA_W)
  ) rx_queue_xbar_inst (
      .clk        (axi_clk),
      .rst        ({NIC_PORTS{axi_rst}}),
      .data_i     ({s_axi_1.data, s_axi_0.data}),
      .mask_i     ({s_axi_1.mask, s_axi_0.mask}),
      .last_i     ({s_axi_1.last, s_axi_0.last}),
      .valid_i    ({s_axi_1.valid, s_axi_0.valid}),
      .ready_o    (ready),
      .queue_i    ({s_axi_1.data[RX_META_QUEUE_OFF*RX_META_BYTE_W+:RX_META_BYTE_W],
                    s_axi_0.data[RX_META_QUEUE_OFF*RX_META_BYTE_W+:RX_META_BYTE_W]}),
      .chan_mask_i({chan_mask_1_i, chan_mask_0_i}),
      .busy_o     (busy_o),
      .data_o     (data),
      .mask_o     (mask),
      .last_o     (last),
      .valid_o    (valid),
      .ready_i    ({m_axi_3.ready, m_axi_2.ready, m_axi_1.ready, m_axi_0.ready})
  );

  always_comb begin
    s_axi_0.ready = ready[0];
    s_axi_1.ready = ready[1];
    {m_axi_0.data, m_axi_0.mask, m_axi_0.last, m_axi_0.valid} = {data[0], mask[0], last[0], valid[0]};
    {m_axi_1.data, m_axi_1.mask, m_axi_1.last, m_axi_1.valid} = {data[1], mask[1], last[1], valid[1]};
    {m_axi_2.data, m_axi_2.mask, m_axi_2.last, m_axi_2.valid} = {data[2], mask[2], last[2], valid[2]};
    {m_axi_3.data, m_axi_3.mask, m_axi_3.last, m_axi_3.valid} = {data[3], mask[3], last[3], valid[3]};
  end

endmodule
