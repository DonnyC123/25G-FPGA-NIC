#include "build_mode.hpp"

namespace hwtest {
namespace {

using PeerTest = HwTest;

TEST_F(PeerTest, IdlePortHasNoCarrier) {
  const Port* idle = env().idle();
  if (!idle) GTEST_SKIP() << "no second FPGA port";
  EXPECT_FALSE(link_state(*idle).carrier)
      << idle->name << " is cabled; the peer suite expects one port";
}

TEST_F(PeerTest, IdlePortUntouchedByTraffic) {
  this->allow_missed();
  const Port* idle = env().idle();
  if (!idle) GTEST_SKIP() << "no second FPGA port";

  const LinkState before = link_state(*idle);
  const Channels channels = get_channels(*idle);
  const UserBar* bar = env().bar();
  const std::uint32_t idle_chans = bar ? bar->read(idle->dev_port, nic_reg_rss_ctrl) : 0;

  BackgroundStream forward(env().dut(), env().far(), {.streams = 2});
  BackgroundStream reverse(env().far(), env().dut(), {.streams = 2});
  pktgen(env().far(), port_mac(env().dut()), 60, 500000);
  sleep_for(std::chrono::milliseconds(2000));
  EXPECT_TRUE(forward.stop().intact);
  EXPECT_TRUE(reverse.stop().intact);

  const LinkStats delta = link_state(*idle).stats - before.stats;
  EXPECT_EQ(delta.rx_packets, 0u);
  EXPECT_EQ(delta.rx_otherhost_dropped, 0u);
  EXPECT_EQ(delta.rx_missed_errors, 0u);
  EXPECT_EQ(delta.rx_crc_errors, 0u);
  EXPECT_EQ(delta.tx_packets, 0u);
  EXPECT_EQ(get_channels(*idle).combined, channels.combined);
  if (bar) {
    EXPECT_EQ(bar->read(idle->dev_port, nic_reg_rss_ctrl), idle_chans);
    const std::uint32_t dut_chans =
        bar->read(env().dut().dev_port, nic_reg_rss_ctrl) >> rss_ctrl_chan_shift & 0xF;
    EXPECT_EQ(dut_chans & (idle_chans >> rss_ctrl_chan_shift & 0xF), 0u);
  }
}

TEST_F(PeerTest, ReferenceSeesCleanFrames) {
  this->allow_missed();
  const Port& ref = env().far();
  const LinkStats before = link_stats(ref);

  const StreamResult result =
      stream(env().dut(), ref, {.duration = std::chrono::milliseconds(3000), .streams = 2});
  const PktgenResult sent = pktgen(env().dut(), port_mac(ref), 1514, 1000000);
  EXPECT_TRUE(result.intact);
  EXPECT_EQ(sent.sent, 1000000u);

  const LinkStats delta = link_stats(ref) - before;
  EXPECT_EQ(delta.rx_crc_errors, 0u) << "the reference NIC saw bad FCS from the FPGA";
  EXPECT_EQ(delta.rx_frame_errors, 0u);
  EXPECT_EQ(delta.rx_length_errors, 0u);
  EXPECT_EQ(delta.rx_errors, 0u);
}

}  // namespace
}  // namespace hwtest
