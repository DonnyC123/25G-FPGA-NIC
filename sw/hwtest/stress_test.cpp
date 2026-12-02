#include <linux/if_packet.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <random>

#include "build_mode.hpp"

namespace hwtest {
namespace {

using StressTest = HwTest;

inline constexpr std::chrono::seconds churn_time{60};
inline constexpr std::chrono::seconds recovery_time{130};

std::string chan_masks() {
  const UserBar* bar = env().bar();
  if (!bar) return "";
  char text[64];
  std::snprintf(text, sizeof(text), " (tx_chan 0x%x/0x%x)", bar->read(0, nic_reg_tx_chan),
                bar->read(1, nic_reg_tx_chan));
  return text;
}

std::string churn(const Port& port, int step, std::mt19937& gen) {
  switch (step % 6) {
    case 0: {
      for (const std::uint32_t location : rule_locations(port)) del_rule(port, location);
      EXPECT_EQ(reset_rss(port), 0);
      const std::uint32_t n =
          1 + static_cast<std::uint32_t>(gen() % get_channels(port).max_combined);
      EXPECT_EQ(set_channels(port, n), 0);
      return port.name + " channels " + std::to_string(n) + chan_masks();
    }
    case 1: {
      const std::uint32_t mtu = link_state(port).mtu == default_mtu ? jumbo_mtu : default_mtu;
      EXPECT_EQ(set_mtu(port, mtu), 0);
      return port.name + " mtu " + std::to_string(mtu);
    }
    case 2:
      EXPECT_EQ(set_up(port, false), 0);
      sleep_for(std::chrono::milliseconds(200));
      EXPECT_EQ(set_up(port, true), 0);
      return port.name + " down/up";
    case 3: {
      const std::uint32_t n = rx_rings(port);
      std::vector<std::uint32_t> reta(rss_reta_size);
      for (std::uint32_t& entry : reta) entry = static_cast<std::uint32_t>(gen() % n);
      EXPECT_EQ(set_rss(port, reta, {}), 0);
      return port.name + " random reta over " + std::to_string(n) + " queues";
    }
    case 4: {
      const Flow flow = make_flow(ip_proto_tcp, "10.77.0.2", "10.77.0.1",
                                  static_cast<std::uint16_t>(gen()), 5201);
      Rule rule{.flow = flow, .ring = static_cast<std::uint32_t>(gen() % rx_rings(port))};
      const int err = add_rule(port, rule);
      EXPECT_TRUE(!err || err == EBUSY) << err;
      return port.name + " ntuple rule to ring " + std::to_string(rule.ring);
    }
    default: {
      const Fd promisc = membership(port, PACKET_MR_PROMISC);
      sleep_for(std::chrono::milliseconds(100));
      return port.name + " promisc on/off";
    }
  }
}

std::vector<std::uint64_t> progress(const BackgroundStream& forward,
                                    const BackgroundStream& reverse) {
  std::vector<std::uint64_t> bytes = forward.conn_bytes();
  for (const std::uint64_t conn : reverse.conn_bytes()) bytes.push_back(conn);
  return bytes;
}

TEST_F(StressTest, ReconfigureUnderTraffic) {
  this->allow_missed();
  BackgroundStream forward(env().dut(), env().far(), {.streams = 2});
  BackgroundStream reverse(env().far(), env().dut(), {.streams = 2, .ip_v6 = true});
  const std::vector<std::string> names = {"dut->far tcp4 #0", "dut->far tcp4 #1",
                                          "far->dut tcp6 #0", "far->dut tcp6 #1"};
  const std::vector<Port*> ports = env().driver_ports();
  std::mt19937 gen(0x5EED);
  const auto deadline = std::chrono::steady_clock::now() + churn_time;

  std::vector<std::uint64_t> last = progress(forward, reverse);
  std::vector<int> stalled_at(names.size(), -1);
  std::vector<std::string> actions;

  for (int step = 0; std::chrono::steady_clock::now() < deadline; step++) {
    const Port& port = *ports[gen() % ports.size()];
    actions.push_back(churn(port, step, gen));
    ASSERT_TRUE(wait_carrier(env().dut()) && wait_carrier(env().far()))
        << "no carrier after step " << step << ": " << actions.back();
    sleep_for(std::chrono::milliseconds(300));

    const std::vector<std::uint64_t> now = progress(forward, reverse);
    for (std::size_t i = 0; i < names.size(); i++) {
      if (now[i] != last[i] && stalled_at[i] >= 0) {
        std::printf("%s stalled for steps %d..%d, starting after: %s\n", names[i].c_str(),
                    stalled_at[i], step, actions[stalled_at[i]].c_str());
        stalled_at[i] = -1;
      } else if (now[i] == last[i] && stalled_at[i] < 0) {
        stalled_at[i] = step;
      }
    }
    last = now;
  }

  for (std::size_t i = 0; i < names.size(); i++) {
    if (stalled_at[i] >= 0)
      std::printf("%s still stalled at the end, since step %d, starting after: %s\n",
                  names[i].c_str(), stalled_at[i], actions[stalled_at[i]].c_str());
  }
  std::string recent;
  for (std::size_t i = actions.size() > 5 ? actions.size() - 5 : 0; i < actions.size(); i++)
    recent += "\n  step " + std::to_string(i) + ": " + actions[i];
  recent += "\n  at restore:" + chan_masks();
  if (const UserBar* bar = env().bar()) {
    for (int p = 0; p < 2; p++)
      recent += "\n  port " + std::to_string(p) + " tx_state " + bar->tx_state(p);
  }
  env().restore();
  ASSERT_TRUE(env().settle()) << "link dead after restore; last churn steps:" << recent;
  const std::vector<std::uint64_t> mark = progress(forward, reverse);
  std::vector<bool> moved(names.size(), false);
  const auto start = std::chrono::steady_clock::now();
  wait_until(recovery_time, [&] {
    const std::vector<std::uint64_t> now = progress(forward, reverse);
    for (std::size_t i = 0; i < names.size(); i++) {
      if (moved[i] || now[i] == mark[i]) continue;
      moved[i] = true;
      std::printf("%s resumed %.1f s after restore\n", names[i].c_str(),
                  std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
    }
    return std::ranges::all_of(moved, [](bool m) { return m; });
  });

  std::vector<std::string> senders = forward.sender_state();
  for (const std::string& state : reverse.sender_state()) senders.push_back(state);
  for (std::size_t i = 0; i < names.size(); i++) {
    const std::string since = stalled_at[i] >= 0
                                  ? "stalled since step " + std::to_string(stalled_at[i]) +
                                        ", right after: " + actions[stalled_at[i]]
                                  : "was moving at the end of the churn";
    EXPECT_TRUE(moved[i]) << names[i] << " did not recover within " << recovery_time.count()
                          << " s of restore; " << since << "; sender " << senders[i];
  }

  const StreamResult forward_result = forward.stop();
  const StreamResult reverse_result = reverse.stop();
  EXPECT_TRUE(forward_result.ok) << forward_result.error;
  EXPECT_TRUE(forward_result.intact);
  EXPECT_TRUE(reverse_result.ok) << reverse_result.error;
  EXPECT_TRUE(reverse_result.intact);
}

}  // namespace
}  // namespace hwtest
