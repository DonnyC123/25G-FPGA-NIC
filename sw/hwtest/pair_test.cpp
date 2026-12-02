#include <bit>
#include <cerrno>

#include "build_mode.hpp"

namespace hwtest {
namespace {

using PairTest = HwTest;

void expect_disjoint_chans() {
  const UserBar* bar = env().bar();
  if (!bar) return;

  const Port& a = env().dut();
  const Port& b = env().far();
  const std::uint32_t rx_a = bar->read(a.dev_port, nic_reg_rss_ctrl) >> rss_ctrl_chan_shift & 0xF;
  const std::uint32_t rx_b = bar->read(b.dev_port, nic_reg_rss_ctrl) >> rss_ctrl_chan_shift & 0xF;
  const std::uint32_t tx_a = bar->read(a.dev_port, nic_reg_tx_chan) & 0xF;
  const std::uint32_t tx_b = bar->read(b.dev_port, nic_reg_tx_chan) & 0xF;

  EXPECT_EQ(rx_a & rx_b, 0u);
  EXPECT_EQ(tx_a & tx_b, 0u);
  EXPECT_EQ(static_cast<std::uint32_t>(std::popcount(rx_a)), get_channels(a).combined);
  EXPECT_EQ(static_cast<std::uint32_t>(std::popcount(rx_b)), get_channels(b).combined);
  EXPECT_EQ(static_cast<std::uint32_t>(std::popcount(tx_a)), get_channels(a).combined);
  EXPECT_EQ(static_cast<std::uint32_t>(std::popcount(tx_b)), get_channels(b).combined);
}

TEST_F(PairTest, ChannelPoolShared) {
  const Port& a = env().dut();
  const Port& b = env().far();
  const Channels ca = get_channels(a);
  const Channels cb = get_channels(b);
  const std::uint32_t free = ca.max_combined - ca.combined;
  const std::uint32_t total = ca.combined + cb.combined + free;

  EXPECT_EQ(cb.max_combined - cb.combined, free);
  expect_disjoint_chans();

  ASSERT_EQ(set_channels(a, 1), 0);
  EXPECT_EQ(get_channels(b).max_combined, total - 1);
  ASSERT_EQ(set_channels(b, total - 1), 0);
  EXPECT_EQ(get_channels(a).max_combined, 1u);
  EXPECT_EQ(set_channels(a, 2), EINVAL);

  ASSERT_TRUE(env().settle());
  EXPECT_EQ(frames_through(env().path(Direction::dut_to_far)), 32u);
  EXPECT_EQ(frames_through(env().path(Direction::far_to_dut)), 32u);
  expect_disjoint_chans();

  ASSERT_EQ(set_channels(b, 1), 0);
  ASSERT_EQ(set_channels(a, total - 1), 0);
  ASSERT_TRUE(env().settle());
  expect_disjoint_chans();
}

TEST_F(PairTest, ReconfigLeavesOtherPortAlone) {
  this->allow_missed();
  const Path path = env().path(Direction::dut_to_far);
  BackgroundStream background(path.tx, path.rx, {});
  sleep_for(std::chrono::milliseconds(500));
  const std::uint32_t far_changes = link_state(env().far()).carrier_changes;

  for (int i = 0; i < 5; i++) {
    ASSERT_EQ(set_rss(env().far(), default_reta(rx_rings(env().far())), {}), 0);
    Rule rule{.flow = make_flow(ip_proto_udp, "10.77.0.9", "10.77.0.2", 1000 + i, 2000), .ring = 0};
    ASSERT_EQ(add_rule(env().far(), rule), 0);
    ASSERT_EQ(del_rule(env().far(), rule.location), 0);
  }

  const std::uint64_t mark = background.bytes();
  sleep_for(std::chrono::milliseconds(1000));
  EXPECT_GT(background.bytes(), mark);
  const StreamResult result = background.stop();
  EXPECT_TRUE(result.ok) << result.error;
  EXPECT_TRUE(result.intact);
  EXPECT_EQ(link_state(env().far()).carrier_changes, far_changes)
      << "rss or ntuple writes bounced the link";
}

}  // namespace
}  // namespace hwtest
