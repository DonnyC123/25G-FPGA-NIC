#include <cstdio>
#include <map>
#include <tuple>

#include "build_mode.hpp"

namespace hwtest {
namespace {

struct TcpCase {
  bool ip_v6 = false;
  bool tso = true;
  std::uint32_t mtu = default_mtu;
  int mss = 0;
};

const std::vector<TcpCase> tcp_cases = {
    {.ip_v6 = false, .tso = false},
    {.ip_v6 = false, .tso = true},
    {.ip_v6 = false, .tso = true, .mss = 88},
    {.ip_v6 = false, .tso = true, .mss = 536},
    {.ip_v6 = false, .tso = true, .mtu = jumbo_mtu},
    {.ip_v6 = true, .tso = false},
    {.ip_v6 = true, .tso = true},
    {.ip_v6 = true, .tso = true, .mtu = jumbo_mtu},
};

std::string tcp_case_name(const TcpCase& c) {
  std::string name = c.ip_v6 ? "tcp6" : "tcp4";
  name += c.tso ? "_tso" : "_csum";
  name += "_mtu" + std::to_string(c.mtu);
  if (c.mss) name += "_mss" + std::to_string(c.mss);
  return name;
}

using TxUdpTest = HwTestP<std::tuple<Direction, bool>>;
using TcpOffloadTest = HwTestP<std::tuple<Direction, TcpCase>>;
using RxChecksumTest = HwTestP<std::tuple<Direction, bool, std::uint8_t>>;

TEST_P(TxUdpTest, ChecksumsValid) {
  const auto [dir, ip_v6] = GetParam();
  const Path path = env().path(dir);
  if (!path.tx.eth_xdma) GTEST_SKIP() << "sender is not eth_xdma";

  const Fd rx = udp_socket(path.rx, ip_v6);
  const Fd tx = udp_socket(path.tx, ip_v6);
  const std::uint16_t dport = local_port(rx);
  const IpAddr src = ip_addr(ip_of(path.tx, ip_v6));
  const std::string csum_errors = ip_v6 ? "Udp6InCsumErrors" : "Udp.InCsumErrors";
  const std::uint64_t errors_before = snmp(path.rx).at(csum_errors);

  std::vector<std::size_t> sizes;
  for (std::size_t len = 0; len <= 80; len++) sizes.push_back(len);
  for (const std::size_t len : {127, 128, 129, 255, 256, 511, 512, 1000, 1400})
    sizes.push_back(len);
  sizes.push_back(default_mtu - (ip_v6 ? 48 : 28));

  Capture capture(path.rx, [src, dport](std::span<const std::uint8_t> frame) {
    const std::optional<IpView> view = parse_ip(frame);
    return view && view->l4_proto == ip_proto_udp && view->src == src && view->dport == dport;
  });
  for (std::size_t i = 0; i < sizes.size(); i++) {
    const std::uint8_t* data = pattern_at(i * 977);
    const Bytes payload(data, data + sizes[i]);
    udp_send(tx, path.rx, ip_v6, dport, payload);
    const std::optional<Bytes> got = udp_recv(rx, std::chrono::milliseconds(1000));
    ASSERT_TRUE(got) << sizes[i];
    EXPECT_EQ(*got, payload) << sizes[i];
  }

  const std::vector<Bytes> frames = capture.stop();
  EXPECT_EQ(frames.size(), sizes.size());
  for (const Bytes& frame : frames) {
    const std::optional<IpView> view = parse_ip(frame);
    ASSERT_TRUE(view);
    EXPECT_TRUE(l4_csum_ok(frame, *view)) << "udp length " << view->l4_len;
    EXPECT_TRUE(view->ip_v6 || ipv4_csum_ok(frame, *view)) << "udp length " << view->l4_len;
  }
  EXPECT_EQ(snmp(path.rx).at(csum_errors), errors_before);
}

TEST_P(TcpOffloadTest, SegmentsValidAndStreamIntact) {
  const auto [dir, c] = GetParam();
  const Path path = env().path(dir);
  if (!path.tx.eth_xdma) GTEST_SKIP() << "sender is not eth_xdma";

  if (c.mtu != default_mtu) {
    ASSERT_EQ(set_mtu(path.tx, c.mtu), 0);
    ASSERT_EQ(set_mtu(path.rx, c.mtu), 0);
  }
  set_feature(path.tx, "tso", c.tso);
  set_feature(path.rx, "gro", false);
  ASSERT_TRUE(env().settle());

  const std::uint64_t errors_before = snmp(path.rx).at("Tcp.InCsumErrors");
  Capture capture(path.rx, data_segments(path.tx, c.ip_v6));
  const StreamResult result =
      stream(path.tx, path.rx,
             {.duration = std::chrono::milliseconds(2000), .ip_v6 = c.ip_v6, .mss = c.mss});
  const std::vector<Bytes> frames = capture.stop();

  EXPECT_TRUE(result.ok) << result.error;
  EXPECT_TRUE(result.intact);
  ASSERT_FALSE(frames.empty());

  std::size_t bad_l4 = 0;
  std::size_t bad_l3 = 0;
  std::size_t oversize = 0;
  std::size_t over_mss = 0;
  for (const Bytes& frame : frames) {
    const IpView view = *parse_ip(frame);
    if (!l4_csum_ok(frame, view)) bad_l4++;
    if (!view.ip_v6 && !ipv4_csum_ok(frame, view)) bad_l3++;
    if (frame.size() > eth_hdr_len + c.mtu) oversize++;
    if (c.mss && view.l4_len - tcp_header_len(frame, view) > static_cast<std::size_t>(c.mss))
      over_mss++;
  }
  EXPECT_EQ(bad_l4, 0u);
  EXPECT_EQ(bad_l3, 0u);
  EXPECT_EQ(oversize, 0u);
  EXPECT_EQ(over_mss, 0u);
  EXPECT_EQ(snmp(path.rx).at("Tcp.InCsumErrors"), errors_before);
  std::printf("%s %s -> %s: %.2f Gb/s, %zu of %zu segments checked\n", tcp_case_name(c).c_str(),
              path.tx.name.c_str(), path.rx.name.c_str(), result.gbps(), frames.size(),
              capture.seen());
}

TEST_P(RxChecksumTest, BadChecksumsCounted) {
  const auto [dir, ip_v6, proto] = GetParam();
  const Path path = env().path(dir);
  const bool udp = proto == ip_proto_udp;
  const Fd sock = udp ? udp_socket(path.rx, ip_v6) : Fd();
  const std::uint16_t dport = udp ? local_port(sock) : 9;
  const auto csum_errors = [&](const std::map<std::string, std::uint64_t>& counters) {
    if (!udp) return counters.at("Tcp.InCsumErrors");
    return counters.at("Udp.InCsumErrors") + (ip_v6 ? counters.at("Udp6InCsumErrors") : 0);
  };
  const std::string good_key = udp ? (ip_v6 ? "Udp6InDatagrams" : "Udp.InDatagrams") : "Tcp.InSegs";

  const std::vector<std::size_t> lens = {0,  1,  2,  3,  5,   6,   17,   18,
                                         45, 46, 63, 64, 100, 511, 1000, 1400};
  const Flow flow = make_flow(proto, ip_of(path.tx, ip_v6), ip_of(path.rx, ip_v6), 33333, dport);
  const MacAddr dst = port_mac(path.rx);
  const MacAddr src = port_mac(path.tx);
  const std::map<std::string, std::uint64_t> before = snmp(path.rx);
  const LinkStats link_before = link_stats(path.rx);
  const Fd tx = tx_socket(path.tx);

  for (std::size_t i = 0; i < lens.size(); i++) {
    const std::uint8_t* data = pattern_at(i * 131);
    const Bytes good = ip_frame(dst, src, flow, Bytes(data, data + lens[i]));
    Bytes bad = good;
    corrupt_l4_csum(bad);
    send_frame(tx, good);
    send_frame(tx, bad);
  }

  for (std::size_t i = 0; udp && i < lens.size(); i++) {
    const std::optional<Bytes> got = udp_recv(sock, std::chrono::milliseconds(1000));
    ASSERT_TRUE(got) << "good datagram " << lens[i] << " not delivered";
    EXPECT_EQ(got->size(), lens[i]);
  }
  EXPECT_FALSE(udp && udp_recv(sock, std::chrono::milliseconds(200))) << "bad datagram delivered";

  wait_until(std::chrono::milliseconds(2000),
             [&] { return csum_errors(snmp(path.rx)) - csum_errors(before) >= lens.size(); });
  const std::map<std::string, std::uint64_t> after = snmp(path.rx);
  EXPECT_EQ(csum_errors(after) - csum_errors(before), lens.size());
  EXPECT_GE(after.at(good_key) - before.at(good_key), lens.size());
  EXPECT_EQ((link_stats(path.rx) - link_before).rx_errors, 0u);
}

INSTANTIATE_TEST_SUITE_P(Hw, TxUdpTest,
                         testing::Combine(testing::ValuesIn(directions), testing::Bool()),
                         [](const testing::TestParamInfo<TxUdpTest::ParamType>& info) {
                           return direction_text(std::get<0>(info.param)) +
                                  (std::get<1>(info.param) ? "_udp6" : "_udp4");
                         });

INSTANTIATE_TEST_SUITE_P(Hw, TcpOffloadTest,
                         testing::Combine(testing::ValuesIn(directions),
                                          testing::ValuesIn(tcp_cases)),
                         [](const testing::TestParamInfo<TcpOffloadTest::ParamType>& info) {
                           return direction_text(std::get<0>(info.param)) + "_" +
                                  tcp_case_name(std::get<1>(info.param));
                         });

INSTANTIATE_TEST_SUITE_P(Hw, RxChecksumTest,
                         testing::Combine(testing::ValuesIn(driver_rx_directions), testing::Bool(),
                                          testing::Values(ip_proto_udp, ip_proto_tcp)),
                         [](const testing::TestParamInfo<RxChecksumTest::ParamType>& info) {
                           const bool tcp = std::get<2>(info.param) == ip_proto_tcp;
                           return direction_text(std::get<0>(info.param)) +
                                  (tcp ? "_tcp" : "_udp") + (std::get<1>(info.param) ? "6" : "4");
                         });

}  // namespace
}  // namespace hwtest
