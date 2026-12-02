#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace hwtest {

using Bytes = std::vector<std::uint8_t>;
using MacAddr = std::array<std::uint8_t, 6>;
using IpAddr = std::array<std::uint8_t, 16>;

inline constexpr std::uint16_t test_ether_type = 0x88B5;
inline constexpr std::uint16_t ether_type_ipv4 = 0x0800;
inline constexpr std::uint16_t ether_type_ipv6 = 0x86DD;
inline constexpr std::uint8_t ip_proto_tcp = 6;
inline constexpr std::uint8_t ip_proto_udp = 17;
inline constexpr std::size_t eth_hdr_len = 14;
inline constexpr std::size_t test_hdr_len = eth_hdr_len + 4;
inline constexpr std::size_t rss_reta_size = 64;
inline constexpr std::size_t rss_key_len = 40;
inline constexpr std::size_t flow_entries = 256;

struct Flow {
  bool ip_v6 = false;
  std::uint8_t l4_proto = ip_proto_udp;
  IpAddr src{};
  IpAddr dst{};
  std::uint16_t sport = 0;
  std::uint16_t dport = 0;

  friend bool operator==(const Flow&, const Flow&) = default;
};

struct IpView {
  bool ip_v6 = false;
  std::uint8_t l4_proto = 0;
  std::size_t l3_off = 0;
  std::size_t l3_len = 0;
  std::size_t l4_off = 0;
  std::size_t l4_len = 0;
  IpAddr src{};
  IpAddr dst{};
  std::uint16_t sport = 0;
  std::uint16_t dport = 0;
  std::uint16_t ip_id = 0;
};

std::uint16_t load_be16(const std::uint8_t* p);
std::uint32_t load_be32(const std::uint8_t* p);
std::uint32_t load_le32(const std::uint8_t* p);
void store_be16(std::uint8_t* p, std::uint16_t v);
void store_be32(std::uint8_t* p, std::uint32_t v);

IpAddr ip_addr(const std::string& text);
Flow make_flow(std::uint8_t l4_proto, const std::string& src, const std::string& dst,
               std::uint16_t sport, std::uint16_t dport);

std::uint32_t csum_add(std::uint32_t sum, std::span<const std::uint8_t> data);
std::uint16_t csum_fold(std::uint32_t sum);

Bytes test_frame(const MacAddr& dst, const MacAddr& src, std::size_t len, std::uint32_t seq);
std::optional<std::uint32_t> test_frame_seq(std::span<const std::uint8_t> frame);
Bytes ip_frame(const MacAddr& dst, const MacAddr& src, const Flow& flow,
               std::span<const std::uint8_t> payload);
void corrupt_l4_csum(Bytes& frame);

std::optional<IpView> parse_ip(std::span<const std::uint8_t> frame);
bool ipv4_csum_ok(std::span<const std::uint8_t> frame, const IpView& view);
bool l4_csum_ok(std::span<const std::uint8_t> frame, const IpView& view);

std::uint32_t toeplitz(std::span<const std::uint8_t> key, std::span<const std::uint8_t> data);
Bytes rss_input(const Flow& flow);
std::uint8_t flow_slot(const Flow& flow);
std::uint32_t ether_crc_le(const MacAddr& addr);
std::uint32_t mc_bucket(const MacAddr& addr);

inline constexpr std::size_t pattern_period = 65521;
inline constexpr std::size_t pattern_chunk = std::size_t{256} << 10;
const std::uint8_t* pattern_at(std::uint64_t off);

}  // namespace hwtest
