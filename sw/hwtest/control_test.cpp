#include <linux/ethtool.h>
#include <linux/if_packet.h>

#include <bit>
#include <cerrno>
#include <map>
#include <random>
#include <set>

#include "build_mode.hpp"

namespace hwtest {
namespace {

using Topology = HwTest;
using ControlTest = HwTestP<Side>;

std::uint64_t bar_mc_hash(const UserBar& bar, int dev_port) {
  return bar.read(dev_port, nic_reg_mc_hash_lo) |
         static_cast<std::uint64_t>(bar.read(dev_port, nic_reg_mc_hash_hi)) << 32;
}

void expect_bar_rss(const Port& port, const Rss& rss) {
  const UserBar* bar = env().bar();
  if (!bar) return;

  std::map<std::uint32_t, std::uint32_t> chan_of;
  for (std::size_t i = 0; i < rss_reta_size; i++) {
    const std::uint32_t per_word = 32 / reta_entry_bits;
    const std::uint32_t word = bar->read(port.dev_port, nic_reg_reta + i / per_word * 4);
    const std::uint32_t chan = word >> (i % per_word * reta_entry_bits) & 3;
    const auto [it, fresh] = chan_of.emplace(rss.reta[i], chan);
    EXPECT_EQ(it->second, chan) << "reta entry " << i;
  }

  const std::uint32_t mask =
      bar->read(port.dev_port, nic_reg_rss_ctrl) >> rss_ctrl_chan_shift & 0xF;
  std::set<std::uint32_t> chans;
  for (const auto& [queue, chan] : chan_of) {
    chans.insert(chan);
    EXPECT_TRUE(mask >> chan & 1) << "queue " << queue << " chan " << chan;
  }
  EXPECT_EQ(chans.size(), chan_of.size());
  EXPECT_EQ(static_cast<std::uint32_t>(std::popcount(mask)), rx_rings(port));

  for (std::size_t w = 0; w < rss_key_len / 4; w++)
    EXPECT_EQ(bar->read(port.dev_port, nic_reg_rss_key + w * 4), load_be32(&rss.key[w * 4])) << w;
}

TEST_F(Topology, PcieLinkGen3x8) {
  const std::string dev = "/sys/bus/pci/devices/" + env().dut().pci + "/";
  EXPECT_TRUE(trim(read_file(dev + "current_link_speed")).starts_with("8.0 GT/s"));
  EXPECT_EQ(trim(read_file(dev + "current_link_width")), "8");
}

TEST_F(Topology, BarVersion) {
  const UserBar* bar = env().bar();
  if (!bar) GTEST_SKIP() << env().bar_error();
  EXPECT_EQ(bar->read(0, nic_reg_version), nic_regs_version);
  EXPECT_EQ(bar->read(1, nic_reg_version), nic_regs_version);
}

TEST_P(ControlTest, MacReachesHw) {
  const Port& port = env().port(GetParam());
  const Path in = into(GetParam());
  const MacAddr old_mac = port_mac(port);
  const MacAddr mac = {0x02, 0x77, 0, 0, 0, static_cast<std::uint8_t>(0x10 + port.dev_port)};

  ASSERT_EQ(set_mac(port, mac), 0);
  EXPECT_EQ(port_mac(port), mac);
  if (const UserBar* bar = env().bar()) {
    EXPECT_EQ(bar->read(port.dev_port, nic_reg_mac_lo), load_le32(mac.data()));
    EXPECT_EQ(bar->read(port.dev_port, nic_reg_mac_hi),
              static_cast<std::uint32_t>(mac[5] << 8 | mac[4]));
  }

  const Fd rx = rx_socket(port, test_ether_type);
  const Fd tx = tx_socket(in.tx);
  const MacAddr src = port_mac(in.tx);
  send_frame(tx, test_frame(mac, src, 128, 1));
  send_frame(tx, test_frame(old_mac, src, 128, 2));
  EXPECT_EQ(drain_seqs(rx), std::vector<std::uint32_t>{1});
}

TEST_P(ControlTest, MtuLimits) {
  const Port& port = env().port(GetParam());

  EXPECT_EQ(set_mtu(port, jumbo_mtu + 1), EINVAL);
  EXPECT_EQ(set_mtu(port, 67), EINVAL);
  for (const std::uint32_t mtu : {68u, jumbo_mtu, default_mtu}) {
    ASSERT_EQ(set_mtu(port, mtu), 0) << mtu;
    EXPECT_EQ(link_state(port).mtu, mtu);
    ASSERT_TRUE(wait_carrier(port)) << mtu;
  }

  ASSERT_EQ(set_up(port, false), 0);
  ASSERT_EQ(set_mtu(port, jumbo_mtu), 0);
  ASSERT_EQ(set_up(port, true), 0);
  ASSERT_TRUE(wait_carrier(port));
  EXPECT_EQ(link_state(port).mtu, jumbo_mtu);
}

TEST_P(ControlTest, ChannelsRange) {
  const Port& port = env().port(GetParam());
  const Channels ch = get_channels(port);

  ASSERT_GE(ch.combined, 1u);
  ASSERT_GE(ch.max_combined, ch.combined);
  EXPECT_EQ(rx_rings(port), ch.combined);
  EXPECT_EQ(set_channels(port, ch.max_combined + 1), EINVAL);
  EXPECT_EQ(set_channels(port, 0), EINVAL);

  for (std::uint32_t n = 1; n <= ch.max_combined; n++) {
    ASSERT_EQ(set_channels(port, n), 0) << n;
    EXPECT_EQ(get_channels(port).combined, n);
    EXPECT_EQ(rx_rings(port), n);
    EXPECT_EQ(get_rss(port).reta, default_reta(n));
    ASSERT_TRUE(env().settle()) << n;
    EXPECT_EQ(frames_through(into(GetParam())), 32u) << n;
    EXPECT_EQ(frames_through(out_of(GetParam())), 32u) << n;
  }
}

TEST_P(ControlTest, ChannelsKeepRetaAndRulesValid) {
  const Port& port = env().port(GetParam());
  if (rx_rings(port) < 2) GTEST_SKIP() << "needs 2 queues";

  const std::vector<std::uint32_t> reta(rss_reta_size, 1);
  ASSERT_EQ(set_rss(port, reta, {}), 0);
  EXPECT_EQ(set_channels(port, 1), EINVAL);
  ASSERT_EQ(reset_rss(port), 0);

  Rule rule{
      .flow = make_flow(ip_proto_udp, other(GetParam()).ip4, port.ip4, 4000, 5000),
      .ring = 1,
  };
  ASSERT_EQ(add_rule(port, rule), 0);
  EXPECT_EQ(set_channels(port, 1), EINVAL);
  ASSERT_EQ(del_rule(port, rule.location), 0);
  EXPECT_EQ(set_channels(port, 1), 0);
}

TEST_P(ControlTest, RssReadbackAndHw) {
  const Port& port = env().port(GetParam());
  const std::uint32_t n = rx_rings(port);
  std::mt19937 gen(0x5EED + port.dev_port);
  std::vector<std::uint32_t> reta(rss_reta_size);
  Bytes key(rss_key_len);
  for (std::uint32_t& entry : reta) entry = static_cast<std::uint32_t>(gen() % n);
  for (std::uint8_t& byte : key) byte = static_cast<std::uint8_t>(gen());

  ASSERT_EQ(set_rss(port, reta, key), 0);
  const Rss rss = get_rss(port);
  EXPECT_EQ(rss.reta, reta);
  EXPECT_EQ(rss.key, key);
  EXPECT_EQ(rss.hfunc, ETH_RSS_HASH_TOP);
  expect_bar_rss(port, rss);

  EXPECT_EQ(set_rss(port, {}, {}, ETH_RSS_HASH_XOR), EOPNOTSUPP);
  EXPECT_EQ(set_rss(port, std::vector<std::uint32_t>(rss_reta_size, n), {}), EINVAL);

  ASSERT_EQ(reset_rss(port), 0);
  const Rss reset = get_rss(port);
  EXPECT_EQ(reset.reta, default_reta(n));
  EXPECT_EQ(reset.key, key);
  expect_bar_rss(port, reset);
}

TEST_P(ControlTest, NtupleRuleTable) {
  const Port& port = env().port(GetParam());
  const std::uint32_t n = rx_rings(port);
  if (n < 2) GTEST_SKIP() << "needs 2 queues";

  Rule rule{
      .flow = make_flow(ip_proto_tcp, other(GetParam()).ip4, port.ip4, 40000, 5201),
      .ring = 1,
  };
  ASSERT_EQ(add_rule(port, rule), 0);
  EXPECT_EQ(rule.location, flow_slot(rule.flow));
  EXPECT_EQ(rule_locations(port), std::vector<std::uint32_t>{rule.location});

  Rule got;
  ASSERT_EQ(get_rule(port, rule.location, got), 0);
  EXPECT_TRUE(got.flow == rule.flow);
  EXPECT_EQ(got.ring, 1u);

  Rule same = rule;
  same.ring = 0;
  same.location = rule_loc_any;
  EXPECT_EQ(add_rule(port, same), 0);
  ASSERT_EQ(get_rule(port, rule.location, got), 0);
  EXPECT_EQ(got.ring, 0u);

  Rule swapped = rule;
  std::swap(swapped.flow.src, swapped.flow.dst);
  swapped.location = rule_loc_any;
  ASSERT_EQ(flow_slot(swapped.flow), rule.location);
  EXPECT_EQ(add_rule(port, swapped), EBUSY);

  Rule misplaced = rule;
  misplaced.flow.dport = 5202;
  ASSERT_NE(flow_slot(misplaced.flow), rule.location);
  EXPECT_EQ(add_rule(port, misplaced), EINVAL);

  Rule bad_ring = rule;
  bad_ring.ring = n;
  bad_ring.location = rule_loc_any;
  EXPECT_EQ(add_rule(port, bad_ring), EINVAL);

  Rule partial = rule;
  partial.flow.dport = 6000;
  partial.location = rule_loc_any;
  EXPECT_EQ(add_rule(port, partial, false), EOPNOTSUPP);

  ASSERT_EQ(set_up(port, false), 0);
  ASSERT_EQ(set_up(port, true), 0);
  EXPECT_EQ(rule_locations(port), std::vector<std::uint32_t>{rule.location});

  ASSERT_EQ(del_rule(port, rule.location), 0);
  EXPECT_EQ(get_rule(port, rule.location, got), ENOENT);
  EXPECT_EQ(del_rule(port, rule.location), ENOENT);
  EXPECT_TRUE(rule_locations(port).empty());

  rule.location = rule_loc_any;
  ASSERT_EQ(add_rule(port, rule), 0);
  set_feature(port, "ntuple", false);
  EXPECT_TRUE(rule_locations(port).empty());
  rule.location = rule_loc_any;
  EXPECT_EQ(add_rule(port, rule), EOPNOTSUPP);
}

TEST_P(ControlTest, UpDownLoop) {
  const Port& port = env().port(GetParam());

  for (int i = 0; i < 20; i++) {
    ASSERT_EQ(set_up(port, false), 0);
    EXPECT_FALSE(link_state(port).carrier);
    ASSERT_EQ(set_up(port, true), 0);
    ASSERT_TRUE(wait_carrier(port)) << i;
  }
  ASSERT_TRUE(env().settle());
  EXPECT_EQ(frames_through(into(GetParam())), 32u);
  EXPECT_EQ(frames_through(out_of(GetParam())), 32u);
}

TEST_P(ControlTest, RxModeReachesHw) {
  const UserBar* bar = env().bar();
  if (!bar) GTEST_SKIP() << env().bar_error();
  const Port& port = env().port(GetParam());

  EXPECT_EQ(bar->read(port.dev_port, nic_reg_filter) & 3, 0u);
  {
    const Fd promisc = membership(port, PACKET_MR_PROMISC);
    EXPECT_EQ(bar->read(port.dev_port, nic_reg_filter) & 3, 1u);
  }
  {
    const Fd allmulti = membership(port, PACKET_MR_ALLMULTI);
    EXPECT_EQ(bar->read(port.dev_port, nic_reg_filter) & 3, 2u);
  }
  EXPECT_EQ(bar->read(port.dev_port, nic_reg_filter) & 3, 0u);

  const MacAddr group = {0x01, 0x00, 0x5e, 0x77, 0x00, 0x01};
  const Fd join = membership(port, PACKET_MR_MULTICAST, group);
  std::uint64_t expected = 0;
  for (const MacAddr& addr : mc_addrs(port)) expected |= std::uint64_t{1} << mc_bucket(addr);
  EXPECT_EQ(bar_mc_hash(*bar, port.dev_port), expected);
  EXPECT_TRUE(expected >> mc_bucket(group) & 1);
}

INSTANTIATE_TEST_SUITE_P(Hw, ControlTest, testing::ValuesIn(driver_sides), side_name);

}  // namespace
}  // namespace hwtest
