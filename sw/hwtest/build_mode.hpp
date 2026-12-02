#pragma once

#include <string>
#include <vector>

#include "env.hpp"

namespace hwtest {

inline constexpr bool pair_build = HWTEST_PAIR;

inline const std::vector<Side> driver_sides =
    pair_build ? std::vector{Side::dut, Side::far} : std::vector{Side::dut};

inline const std::vector<Direction> directions = {Direction::dut_to_far, Direction::far_to_dut};

inline const std::vector<Direction> driver_rx_directions =
    pair_build ? std::vector{Direction::far_to_dut, Direction::dut_to_far}
               : std::vector{Direction::far_to_dut};

inline std::string direction_text(Direction dir) {
  return dir == Direction::dut_to_far ? "dut_to_far" : "far_to_dut";
}

inline Path into(Side side) {
  return env().path(side == Side::dut ? Direction::far_to_dut : Direction::dut_to_far);
}

inline Path out_of(Side side) {
  return env().path(side == Side::dut ? Direction::dut_to_far : Direction::far_to_dut);
}

inline Port& other(Side side) { return env().port(side == Side::dut ? Side::far : Side::dut); }

inline const std::string& ip_of(const Port& port, bool ip_v6) {
  return ip_v6 ? port.ip6 : port.ip4;
}

inline std::size_t tcp_header_len(std::span<const std::uint8_t> frame, const IpView& view) {
  return static_cast<std::size_t>(frame[view.l4_off + 12] >> 4) * 4;
}

inline FrameMatch data_segments(const Port& from, bool ip_v6) {
  const IpAddr src = ip_addr(ip_of(from, ip_v6));
  return [src](std::span<const std::uint8_t> frame) {
    const std::optional<IpView> view = parse_ip(frame);
    if (!view || view->l4_proto != ip_proto_tcp || view->src != src) return false;
    return view->l4_len > tcp_header_len(frame, *view);
  };
}

}  // namespace hwtest
