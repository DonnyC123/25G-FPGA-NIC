#include <linux/if_packet.h>

#include <algorithm>
#include <cstdio>
#include <future>
#include <set>
#include <tuple>

#include "build_mode.hpp"

namespace hwtest {
namespace {

using DatapathTest = HwTestP<Direction>;
using FilterTest = HwTestP<Direction>;
using LineRateTest = HwTestP<std::tuple<Direction, std::size_t>>;

inline constexpr std::size_t min_frame = 60;
inline constexpr std::uint64_t counter_noise = 64;

void expect_delivered(const Path& path, const std::vector<std::size_t>& sizes) {
  const MacAddr dst = port_mac(path.rx);
  const MacAddr src = port_mac(path.tx);
  std::vector<Bytes> sent;
  for (std::size_t i = 0; i < sizes.size(); i++)
    sent.push_back(test_frame(dst, src, sizes[i], static_cast<std::uint32_t>(i)));

  const std::vector<Bytes> got = transfer_frames(path, sent);
  ASSERT_EQ(got.size(), sent.size());
  for (std::size_t i = 0; i < got.size(); i++) {
    const std::optional<std::uint32_t> seq = test_frame_seq(got[i]);
    ASSERT_TRUE(seq && *seq < sent.size());
    EXPECT_EQ(*seq, i) << "out of order";
    const Bytes& want = sent[*seq];
    EXPECT_EQ(got[i].size(), std::max(want.size(), min_frame)) << want.size();
    EXPECT_TRUE(std::equal(want.begin(), want.end(), got[i].begin())) << want.size();
  }
}

bool settle_counters(const Port& port, const LinkStats& before, std::uint64_t packets) {
  return wait_until(std::chrono::milliseconds(3000), [&] {
    const LinkStats delta = link_stats(port) - before;
    return delta.rx_packets + delta.rx_missed_errors + delta.rx_dropped >= packets;
  });
}

std::size_t count_in(const std::vector<std::uint32_t>& seqs, std::uint32_t lo, std::uint32_t hi) {
  return static_cast<std::size_t>(
      std::ranges::count_if(seqs, [&](std::uint32_t seq) { return seq >= lo && seq < hi; }));
}

TEST_P(DatapathTest, SizeSweep) {
  std::vector<std::size_t> sizes;
  for (std::size_t len = test_hdr_len; len <= 130; len++) sizes.push_back(len);
  for (const std::size_t len :
       {255, 256, 257, 511, 512, 513, 1023, 1024, 1025, 1499, 1500, 1501, 1513, 1514})
    sizes.push_back(len);
  expect_delivered(env().path(GetParam()), sizes);
}

TEST_P(DatapathTest, JumboSweep) {
  const Path path = env().path(GetParam());
  ASSERT_EQ(set_mtu(path.tx, jumbo_mtu), 0);
  ASSERT_EQ(set_mtu(path.rx, jumbo_mtu), 0);
  ASSERT_TRUE(env().settle());

  expect_delivered(path, {1515, 2000, 2047, 2048, 2049, 3000, 4095, 4096, 4097, 6000, 8191, 8192,
                          9000, 9013, 9014});
}

TEST_P(DatapathTest, BurstInOrder) {
  const Path path = env().path(GetParam());
  constexpr std::uint32_t count = 50000;
  const MacAddr dst = port_mac(path.rx);
  const MacAddr src = port_mac(path.tx);
  const LinkStats before = link_stats(path.rx);
  const Fd rx = rx_socket(path.rx, test_ether_type);
  const Fd tx = tx_socket(path.tx);

  std::future<std::vector<std::uint32_t>> received = std::async(std::launch::async, [&] {
    std::vector<std::uint32_t> seqs;
    std::size_t corrupt = 0;
    while (seqs.size() < count) {
      const std::optional<Bytes> frame = recv_frame(rx, std::chrono::milliseconds(1000));
      if (!frame) break;
      const std::optional<std::uint32_t> seq = test_frame_seq(*frame);
      if (!seq || *frame != test_frame(dst, src, frame->size(), *seq))
        corrupt++;
      else
        seqs.push_back(*seq);
    }
    EXPECT_EQ(corrupt, 0u);
    return seqs;
  });

  for (std::uint32_t seq = 0; seq < count; seq++) send_frame(tx, test_frame(dst, src, 1514, seq));
  const std::vector<std::uint32_t> seqs = received.get();
  const std::uint64_t socket_dropped = socket_drops(rx);

  EXPECT_EQ(seqs.size() + socket_dropped, count);
  EXPECT_EQ(std::ranges::adjacent_find(seqs, std::greater_equal<>()), seqs.end())
      << "frames reordered or duplicated";
  ASSERT_TRUE(settle_counters(path.rx, before, count));
  const LinkStats delta = link_stats(path.rx) - before;
  EXPECT_GE(delta.rx_packets, count);
  EXPECT_EQ(delta.rx_missed_errors, 0u);
}

TEST_P(DatapathTest, CountersMatchTraffic) {
  const Path path = env().path(GetParam());
  constexpr std::uint32_t count = 1000;
  constexpr std::size_t len = 700;
  const LinkStats tx_before = link_stats(path.tx);
  const LinkStats rx_before = link_stats(path.rx);

  ASSERT_EQ(frames_through(path, count, len), count);
  ASSERT_TRUE(settle_counters(path.rx, rx_before, count));
  const LinkStats tx = link_stats(path.tx) - tx_before;
  const LinkStats rx = link_stats(path.rx) - rx_before;

  EXPECT_GE(tx.tx_packets, count);
  EXPECT_LE(tx.tx_packets, count + counter_noise);
  EXPECT_GE(rx.rx_packets, count);
  EXPECT_LE(rx.rx_packets, count + counter_noise);
  if (path.tx.eth_xdma) {
    EXPECT_GE(tx.tx_bytes, count * len);
    EXPECT_LE(tx.tx_bytes, count * len + counter_noise * 1514);
  }
  if (path.rx.eth_xdma) {
    EXPECT_GE(rx.rx_bytes, count * len);
    EXPECT_LE(rx.rx_bytes, count * len + counter_noise * 1514);
  }
}

TEST_P(FilterTest, UnicastFilter) {
  const Path path = env().path(GetParam());
  const MacAddr own = port_mac(path.rx);
  const MacAddr stranger = {0x02, 0x77, 0x00, 0x00, 0x00, 0x99};
  const MacAddr src = port_mac(path.tx);
  const LinkStats before = link_stats(path.rx);
  const Fd rx = rx_socket(path.rx, test_ether_type);
  const Fd tx = tx_socket(path.tx);

  for (std::uint32_t i = 0; i < 100; i++) {
    send_frame(tx, test_frame(stranger, src, 256, i));
    send_frame(tx, test_frame(own, src, 256, 1000 + i));
  }
  const std::vector<std::uint32_t> seqs = drain_seqs(rx);
  EXPECT_EQ(count_in(seqs, 0, 1000), 0u);
  EXPECT_EQ(count_in(seqs, 1000, 2000), 100u);
  const std::uint64_t filtered = (link_stats(path.rx) - before).rx_otherhost_dropped;
  EXPECT_GE(filtered, 100u);
  EXPECT_LE(filtered, 100u + counter_noise);

  const Fd promisc = membership(path.rx, PACKET_MR_PROMISC);
  for (std::uint32_t i = 0; i < 100; i++) send_frame(tx, test_frame(stranger, src, 256, 2000 + i));
  EXPECT_EQ(count_in(drain_seqs(rx), 2000, 3000), 100u);
}

TEST_P(FilterTest, MulticastHashFilter) {
  const Path path = env().path(GetParam());
  const MacAddr joined = {0x01, 0x00, 0x5e, 0x77, 0x00, 0x01};
  const MacAddr broadcast = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  const Fd join = membership(path.rx, PACKET_MR_MULTICAST, joined);

  std::set<std::uint32_t> buckets;
  for (const MacAddr& addr : mc_addrs(path.rx)) buckets.insert(mc_bucket(addr));
  std::optional<MacAddr> collide;
  std::optional<MacAddr> blocked;
  for (std::uint32_t i = 0; i < 0x10000 && (!collide || !blocked); i++) {
    const MacAddr addr = {
        0x01, 0x00, 0x5e, 0x78, static_cast<std::uint8_t>(i >> 8), static_cast<std::uint8_t>(i)};
    if (!collide && mc_bucket(addr) == mc_bucket(joined)) collide = addr;
    if (!blocked && !buckets.contains(mc_bucket(addr))) blocked = addr;
  }
  ASSERT_TRUE(collide && blocked);

  const MacAddr src = port_mac(path.tx);
  const LinkStats before = link_stats(path.rx);
  const Fd rx = rx_socket(path.rx, test_ether_type);
  const Fd tx = tx_socket(path.tx);
  for (std::uint32_t i = 0; i < 50; i++) {
    send_frame(tx, test_frame(joined, src, 128, i));
    send_frame(tx, test_frame(*collide, src, 128, 1000 + i));
    send_frame(tx, test_frame(*blocked, src, 128, 2000 + i));
    send_frame(tx, test_frame(broadcast, src, 128, 3000 + i));
  }
  const std::vector<std::uint32_t> seqs = drain_seqs(rx);
  EXPECT_EQ(count_in(seqs, 0, 1000), 50u) << "joined group";
  EXPECT_EQ(count_in(seqs, 1000, 2000), 50u) << "same hash bucket";
  EXPECT_EQ(count_in(seqs, 2000, 3000), 0u) << "unjoined bucket";
  EXPECT_EQ(count_in(seqs, 3000, 4000), 50u) << "broadcast";
  const std::uint64_t filtered = (link_stats(path.rx) - before).rx_otherhost_dropped;
  EXPECT_GE(filtered, 50u);
  EXPECT_LE(filtered, 50u + 8);

  const Fd allmulti = membership(path.rx, PACKET_MR_ALLMULTI);
  for (std::uint32_t i = 0; i < 50; i++) send_frame(tx, test_frame(*blocked, src, 128, 4000 + i));
  EXPECT_EQ(count_in(drain_seqs(rx), 4000, 5000), 50u) << "allmulti";
}

TEST_P(FilterTest, OversizeFrameDropped) {
  const Path path = env().path(GetParam());
  ASSERT_EQ(set_mtu(path.tx, jumbo_mtu), 0);
  ASSERT_TRUE(env().settle());

  const MacAddr dst = port_mac(path.rx);
  const MacAddr src = port_mac(path.tx);
  std::vector<Bytes> frames;
  for (std::uint32_t i = 0; i < 20; i++)
    frames.push_back(test_frame(dst, src, jumbo_mtu + eth_hdr_len, i));
  for (std::uint32_t i = 0; i < 20; i++) frames.push_back(test_frame(dst, src, 512, 100 + i));

  const LinkStats before = link_stats(path.rx);
  const Fd rx = rx_socket(path.rx, test_ether_type);
  const Fd tx = tx_socket(path.tx);
  for (const Bytes& frame : frames) send_frame(tx, frame);

  std::size_t oversize = 0;
  std::size_t normal = 0;
  while (const std::optional<Bytes> got = recv_frame(rx, std::chrono::milliseconds(500))) {
    const std::optional<std::uint32_t> seq = test_frame_seq(*got);
    if (!seq) continue;
    const std::size_t idx = *seq < 100 ? *seq : 20 + *seq - 100;
    ASSERT_LT(idx, frames.size());
    EXPECT_EQ(*got, frames[idx]) << "seq " << *seq << " corrupted";
    (*seq < 100 ? oversize : normal)++;
  }

  EXPECT_EQ(normal, 20u) << "ring stuck after oversize frames";
  if (oversize < 20) {
    EXPECT_GT((link_stats(path.rx) - before).rx_errors, 0u) << "oversize frames lost uncounted";
  }
}

TEST_P(LineRateTest, PktgenAccounted) {
  this->allow_missed();
  const auto [dir, len] = GetParam();
  const Path path = env().path(dir);
  constexpr std::uint64_t count = 2000000;

  const LinkStats before = link_stats(path.rx);
  const PktgenResult sent = pktgen(path.tx, port_mac(path.rx), len, count);
  ASSERT_EQ(sent.sent, count);
  EXPECT_EQ(sent.errors, 0u);
  ASSERT_TRUE(settle_counters(path.rx, before, count));

  const LinkStats delta = link_stats(path.rx) - before;
  const std::uint64_t accounted = delta.rx_packets + delta.rx_missed_errors + delta.rx_dropped +
                                  delta.rx_fifo_errors + delta.rx_over_errors;
  EXPECT_GE(accounted, count);
  EXPECT_LE(accounted, count + counter_noise);
  EXPECT_EQ(delta.rx_crc_errors, 0u);
  EXPECT_EQ(delta.rx_frame_errors, 0u);

  const double mpps = sent.seconds > 0 ? static_cast<double>(sent.sent) / sent.seconds / 1e6 : 0;
  const double delivered =
      100.0 * static_cast<double>(delta.rx_packets) / static_cast<double>(count);
  std::printf("%s -> %s %zu B: %.2f Mpps sent, %.3f%% delivered, %llu missed\n",
              path.tx.name.c_str(), path.rx.name.c_str(), len, mpps, delivered,
              static_cast<unsigned long long>(delta.rx_missed_errors));
  this->RecordProperty("mpps", std::to_string(mpps));
  this->RecordProperty("delivered_pct", std::to_string(delivered));
}

INSTANTIATE_TEST_SUITE_P(Hw, DatapathTest, testing::ValuesIn(directions), direction_name);
INSTANTIATE_TEST_SUITE_P(Hw, FilterTest, testing::ValuesIn(driver_rx_directions), direction_name);
INSTANTIATE_TEST_SUITE_P(Hw, LineRateTest,
                         testing::Combine(testing::ValuesIn(directions),
                                          testing::Values(std::size_t{60}, std::size_t{1514})),
                         [](const testing::TestParamInfo<LineRateTest::ParamType>& info) {
                           return direction_text(std::get<0>(info.param)) + "_" +
                                  std::to_string(std::get<1>(info.param));
                         });

}  // namespace
}  // namespace hwtest
