#include "frame.hpp"

#include <arpa/inet.h>

#include <algorithm>
#include <stdexcept>

namespace hwtest {

std::uint16_t load_be16(const std::uint8_t* p) {
  return static_cast<std::uint16_t>(p[0] << 8 | p[1]);
}

std::uint32_t load_be32(const std::uint8_t* p) {
  return static_cast<std::uint32_t>(p[0]) << 24 | static_cast<std::uint32_t>(p[1]) << 16 |
         static_cast<std::uint32_t>(p[2]) << 8 | p[3];
}

std::uint32_t load_le32(const std::uint8_t* p) {
  return static_cast<std::uint32_t>(p[3]) << 24 | static_cast<std::uint32_t>(p[2]) << 16 |
         static_cast<std::uint32_t>(p[1]) << 8 | p[0];
}

void store_be16(std::uint8_t* p, std::uint16_t v) {
  p[0] = static_cast<std::uint8_t>(v >> 8);
  p[1] = static_cast<std::uint8_t>(v);
}

void store_be32(std::uint8_t* p, std::uint32_t v) {
  store_be16(p, static_cast<std::uint16_t>(v >> 16));
  store_be16(p + 2, static_cast<std::uint16_t>(v));
}

IpAddr ip_addr(const std::string& text) {
  IpAddr addr{};
  const int family = text.find(':') == std::string::npos ? AF_INET : AF_INET6;
  if (inet_pton(family, text.c_str(), addr.data()) != 1)
    throw std::invalid_argument("bad ip address " + text);
  return addr;
}

Flow make_flow(std::uint8_t l4_proto, const std::string& src, const std::string& dst,
               std::uint16_t sport, std::uint16_t dport) {
  return Flow{
      .ip_v6 = src.find(':') != std::string::npos,
      .l4_proto = l4_proto,
      .src = ip_addr(src),
      .dst = ip_addr(dst),
      .sport = sport,
      .dport = dport,
  };
}

std::uint32_t csum_add(std::uint32_t sum, std::span<const std::uint8_t> data) {
  std::size_t i = 0;
  for (; i + 1 < data.size(); i += 2)
    sum += load_be16(&data[i]);
  if (i < data.size())
    sum += static_cast<std::uint32_t>(data[i]) << 8;
  while (sum >> 16)
    sum = (sum & 0xFFFF) + (sum >> 16);
  return sum;
}

std::uint16_t csum_fold(std::uint32_t sum) {
  while (sum >> 16)
    sum = (sum & 0xFFFF) + (sum >> 16);
  return static_cast<std::uint16_t>(~sum);
}

static std::size_t addr_len(bool ip_v6) {
  return ip_v6 ? 16 : 4;
}

static std::size_t l4_csum_off(std::uint8_t l4_proto) {
  return l4_proto == ip_proto_tcp ? 16 : 6;
}

static std::uint32_t pseudo_sum(bool ip_v6, const IpAddr& src, const IpAddr& dst,
                                std::uint8_t l4_proto, std::size_t l4_len) {
  const std::size_t len = addr_len(ip_v6);
  const std::uint32_t sum = csum_add(0, {src.data(), len});
  return csum_add(sum, {dst.data(), len}) + l4_proto + static_cast<std::uint32_t>(l4_len);
}

Bytes test_frame(const MacAddr& dst, const MacAddr& src, std::size_t len, std::uint32_t seq) {
  Bytes frame(std::max(len, test_hdr_len));
  std::ranges::copy(dst, frame.begin());
  std::ranges::copy(src, frame.begin() + 6);
  store_be16(&frame[12], test_ether_type);
  store_be32(&frame[eth_hdr_len], seq);
  for (std::size_t i = test_hdr_len; i < frame.size(); i++)
    frame[i] = static_cast<std::uint8_t>(seq * 31 + i);
  return frame;
}

std::optional<std::uint32_t> test_frame_seq(std::span<const std::uint8_t> frame) {
  if (frame.size() < test_hdr_len || load_be16(&frame[12]) != test_ether_type)
    return std::nullopt;
  return load_be32(&frame[eth_hdr_len]);
}

Bytes ip_frame(const MacAddr& dst, const MacAddr& src, const Flow& flow,
               std::span<const std::uint8_t> payload) {
  const bool tcp = flow.l4_proto == ip_proto_tcp;
  const std::size_t l3_len = flow.ip_v6 ? 40 : 20;
  const std::size_t l4_len = (tcp ? 20 : 8) + payload.size();
  const std::size_t alen = addr_len(flow.ip_v6);
  Bytes frame(eth_hdr_len + l3_len + l4_len);

  std::ranges::copy(dst, frame.begin());
  std::ranges::copy(src, frame.begin() + 6);
  store_be16(&frame[12], flow.ip_v6 ? ether_type_ipv6 : ether_type_ipv4);

  std::uint8_t* l3 = &frame[eth_hdr_len];
  if (flow.ip_v6) {
    store_be32(l3, 0x60000000);
    store_be16(l3 + 4, static_cast<std::uint16_t>(l4_len));
    l3[6] = flow.l4_proto;
    l3[7] = 64;
    std::copy_n(flow.src.begin(), alen, l3 + 8);
    std::copy_n(flow.dst.begin(), alen, l3 + 24);
  } else {
    l3[0] = 0x45;
    store_be16(l3 + 2, static_cast<std::uint16_t>(l3_len + l4_len));
    store_be16(l3 + 6, 0x4000);
    l3[8] = 64;
    l3[9] = flow.l4_proto;
    std::copy_n(flow.src.begin(), alen, l3 + 12);
    std::copy_n(flow.dst.begin(), alen, l3 + 16);
    store_be16(l3 + 10, csum_fold(csum_add(0, {l3, l3_len})));
  }

  std::uint8_t* l4 = l3 + l3_len;
  store_be16(l4, flow.sport);
  store_be16(l4 + 2, flow.dport);
  if (tcp) {
    store_be32(l4 + 4, 1);
    store_be32(l4 + 8, 1);
    l4[12] = 0x50;
    l4[13] = 0x18;
    store_be16(l4 + 14, 0xFFFF);
  } else {
    store_be16(l4 + 4, static_cast<std::uint16_t>(l4_len));
  }
  std::ranges::copy(payload, l4 + (tcp ? 20 : 8));

  const std::uint32_t sum = pseudo_sum(flow.ip_v6, flow.src, flow.dst, flow.l4_proto, l4_len);
  std::uint16_t csum = csum_fold(csum_add(sum, {l4, l4_len}));
  if (!tcp && !csum)
    csum = 0xFFFF;
  store_be16(l4 + l4_csum_off(flow.l4_proto), csum);
  return frame;
}

void corrupt_l4_csum(Bytes& frame) {
  const std::optional<IpView> view = parse_ip(frame);
  if (!view)
    throw std::invalid_argument("not an ip frame");

  std::uint8_t* field = &frame[view->l4_off + l4_csum_off(view->l4_proto)];
  std::uint16_t csum = load_be16(field) ^ 0x5A5A;
  if (!csum)
    csum = 0x1111;
  store_be16(field, csum);
}

std::optional<IpView> parse_ip(std::span<const std::uint8_t> frame) {
  if (frame.size() < eth_hdr_len + 20)
    return std::nullopt;

  const std::uint16_t type = load_be16(&frame[12]);
  const std::uint8_t* l3 = &frame[eth_hdr_len];
  const std::size_t avail = frame.size() - eth_hdr_len;
  IpView view{.l3_off = eth_hdr_len};
  std::size_t hdr_len = 0;

  if (type == ether_type_ipv4) {
    hdr_len = static_cast<std::size_t>(l3[0] & 0xF) * 4;
    view.l3_len = load_be16(l3 + 2);
    if (l3[0] >> 4 != 4 || hdr_len < 20 || view.l3_len < hdr_len || view.l3_len > avail)
      return std::nullopt;
    view.l4_proto = l3[9];
    view.ip_id = load_be16(l3 + 4);
    std::copy_n(l3 + 12, 4, view.src.begin());
    std::copy_n(l3 + 16, 4, view.dst.begin());
  } else if (type == ether_type_ipv6 && avail >= 40) {
    hdr_len = 40;
    view.ip_v6 = true;
    view.l3_len = hdr_len + load_be16(l3 + 4);
    if (view.l3_len > avail)
      return std::nullopt;
    view.l4_proto = l3[6];
    std::copy_n(l3 + 8, 16, view.src.begin());
    std::copy_n(l3 + 24, 16, view.dst.begin());
  } else {
    return std::nullopt;
  }

  view.l4_off = view.l3_off + hdr_len;
  view.l4_len = view.l3_len - hdr_len;
  const bool tcp = view.l4_proto == ip_proto_tcp && view.l4_len >= 20;
  const bool udp = view.l4_proto == ip_proto_udp && view.l4_len >= 8;
  if (tcp || udp) {
    view.sport = load_be16(&frame[view.l4_off]);
    view.dport = load_be16(&frame[view.l4_off + 2]);
  }
  return view;
}

bool ipv4_csum_ok(std::span<const std::uint8_t> frame, const IpView& view) {
  const std::size_t hdr_len = view.l4_off - view.l3_off;
  return !csum_fold(csum_add(0, frame.subspan(view.l3_off, hdr_len)));
}

bool l4_csum_ok(std::span<const std::uint8_t> frame, const IpView& view) {
  const std::span<const std::uint8_t> l4 = frame.subspan(view.l4_off, view.l4_len);
  if (view.l4_proto == ip_proto_udp && !load_be16(&l4[6]))
    return !view.ip_v6;

  const std::uint32_t sum = pseudo_sum(view.ip_v6, view.src, view.dst, view.l4_proto, l4.size());
  return !csum_fold(csum_add(sum, l4));
}

std::uint32_t toeplitz(std::span<const std::uint8_t> key, std::span<const std::uint8_t> data) {
  const std::size_t key_bits = key.size() * 8;
  std::uint32_t window = load_be32(key.data());
  std::uint32_t hash = 0;

  for (std::size_t i = 0; i < data.size() * 8; i++) {
    if ((data[i / 8] >> (7 - i % 8)) & 1)
      hash ^= window;
    const std::size_t next = i + 32;
    const std::uint32_t bit = next < key_bits ? (key[next / 8] >> (7 - next % 8)) & 1 : 0;
    window = window << 1 | bit;
  }
  return hash;
}

Bytes rss_input(const Flow& flow) {
  const std::size_t alen = addr_len(flow.ip_v6);
  Bytes data(flow.src.begin(), flow.src.begin() + alen);
  data.insert(data.end(), flow.dst.begin(), flow.dst.begin() + alen);
  if (flow.l4_proto == ip_proto_tcp) {
    data.resize(data.size() + 4);
    store_be16(&data[2 * alen], flow.sport);
    store_be16(&data[2 * alen + 2], flow.dport);
  }
  return data;
}

std::uint8_t flow_slot(const Flow& flow) {
  const std::size_t alen = addr_len(flow.ip_v6);
  std::uint8_t idx = flow.l4_proto;

  for (std::size_t i = 0; i < alen; i++)
    idx ^= flow.src[i] ^ flow.dst[i];
  return idx ^ static_cast<std::uint8_t>(flow.sport >> 8 ^ flow.sport ^ flow.dport >> 8 ^ flow.dport);
}

std::uint32_t ether_crc_le(const MacAddr& addr) {
  std::uint32_t crc = 0xFFFFFFFF;

  for (std::uint8_t octet : addr) {
    for (int bit = 0; bit < 8; bit++, octet >>= 1)
      crc = (crc >> 1) ^ (((crc ^ octet) & 1) ? 0xEDB88320 : 0);
  }
  return crc;
}

std::uint32_t mc_bucket(const MacAddr& addr) {
  return ether_crc_le(addr) >> 26;
}

const std::uint8_t* pattern_at(std::uint64_t off) {
  static const Bytes pattern = [] {
    Bytes bytes(pattern_period + pattern_chunk);
    for (std::size_t i = 0; i < bytes.size(); i++) {
      const std::size_t j = i % pattern_period;
      bytes[i] = static_cast<std::uint8_t>(j * 131 ^ j >> 5);
    }
    return bytes;
  }();
  return &pattern[off % pattern_period];
}

}  // namespace hwtest
