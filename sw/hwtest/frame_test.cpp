#include "frame.hpp"

#include <gtest/gtest.h>

namespace hwtest {
namespace {

constexpr std::array<std::uint8_t, rss_key_len> ms_key = {
    0x6d, 0x5a, 0x56, 0xda, 0x25, 0x5b, 0x0e, 0xc2, 0x41, 0x67, 0x25, 0x3d, 0x43, 0xa3,
    0x8f, 0xb0, 0xd0, 0xca, 0x2b, 0xcb, 0xae, 0x7b, 0x30, 0xb4, 0x77, 0xcb, 0x2d, 0xa3,
    0x80, 0x30, 0xf2, 0x0c, 0x6a, 0x42, 0xb7, 0x3b, 0xbe, 0xac, 0x01, 0xfa,
};

struct MsVector {
  const char* src;
  std::uint16_t sport;
  const char* dst;
  std::uint16_t dport;
  std::uint32_t l3_hash;
  std::uint32_t l4_hash;
};

constexpr std::array<MsVector, 8> ms_vectors = {{
    {"66.9.149.187", 2794, "161.142.100.80", 1766, 0x323E8FC2, 0x51CCC178},
    {"199.92.111.2", 14230, "65.69.140.83", 4739, 0xD718262A, 0xC626B0EA},
    {"24.19.198.95", 12898, "12.22.207.184", 38024, 0xD2D0A5DE, 0x5C2B394A},
    {"38.27.205.30", 48228, "209.142.163.6", 2217, 0x82989176, 0xAFC7327F},
    {"153.39.163.191", 44251, "202.188.127.2", 1303, 0x5D1809C5, 0x10E828A2},
    {"3ffe:2501:200:1fff::7", 2794, "3ffe:2501:200:3::1", 1766, 0x2CC18CD5, 0x40207D3D},
    {"3ffe:501:8::260:97ff:fe40:efab", 14230, "ff02::1", 4739, 0x0F0C461C, 0xDDE51BBF},
    {"3ffe:1900:4545:3:200:f8ff:fe21:67cf", 44251, "fe80::200:f8ff:fe21:67cf", 38024, 0x4B61E985,
     0x02D1FEEF},
}};

TEST(Toeplitz, MicrosoftVectors) {
  for (const MsVector& v : ms_vectors) {
    const Flow udp = make_flow(ip_proto_udp, v.src, v.dst, v.sport, v.dport);
    const Flow tcp = make_flow(ip_proto_tcp, v.src, v.dst, v.sport, v.dport);
    EXPECT_EQ(toeplitz(ms_key, rss_input(udp)), v.l3_hash) << v.src;
    EXPECT_EQ(toeplitz(ms_key, rss_input(tcp)), v.l4_hash) << v.src;
  }
}

TEST(Frame, IpFrameChecksumsValid) {
  const MacAddr mac = {0x02, 0, 0, 0, 0, 1};
  const Bytes payload(333, 0xA5);
  for (const char* src : {"10.77.0.2", "fd77::2"}) {
    const char* dst = src[0] == '1' ? "10.77.0.1" : "fd77::1";
    for (const std::uint8_t proto : {ip_proto_udp, ip_proto_tcp}) {
      Bytes frame = ip_frame(mac, mac, make_flow(proto, src, dst, 1234, 5678), payload);
      const std::optional<IpView> view = parse_ip(frame);
      ASSERT_TRUE(view);
      EXPECT_TRUE(view->ip_v6 || ipv4_csum_ok(frame, *view));
      EXPECT_TRUE(l4_csum_ok(frame, *view));
      corrupt_l4_csum(frame);
      EXPECT_FALSE(l4_csum_ok(frame, *view));
    }
  }
}

TEST(Frame, FlowSlotIgnoresPortSwap) {
  const Flow flow = make_flow(ip_proto_udp, "10.77.0.2", "10.77.0.1", 4000, 5000);
  Flow swapped = flow;
  std::swap(swapped.sport, swapped.dport);
  EXPECT_EQ(flow_slot(flow), flow_slot(swapped));
}

}  // namespace
}  // namespace hwtest
