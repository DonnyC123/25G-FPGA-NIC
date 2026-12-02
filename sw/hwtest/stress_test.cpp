#include <linux/if_packet.h>

#include <cerrno>
#include <random>

#include "build_mode.hpp"

namespace hwtest {
namespace {

using StressTest = HwTest;

inline constexpr std::chrono::seconds churn_time{60};

void churn(const Port& port, int step, std::mt19937& gen) {
  switch (step % 6) {
    case 0: {
      for (const std::uint32_t location : rule_locations(port)) del_rule(port, location);
      ASSERT_EQ(reset_rss(port), 0);
      const Channels ch = get_channels(port);
      ASSERT_EQ(set_channels(port, 1 + static_cast<std::uint32_t>(gen() % ch.max_combined)), 0);
      break;
    }
    case 1:
      ASSERT_EQ(set_mtu(port, link_state(port).mtu == default_mtu ? jumbo_mtu : default_mtu), 0);
      break;
    case 2:
      ASSERT_EQ(set_up(port, false), 0);
      sleep_for(std::chrono::milliseconds(200));
      ASSERT_EQ(set_up(port, true), 0);
      break;
    case 3: {
      const std::uint32_t n = rx_rings(port);
      std::vector<std::uint32_t> reta(rss_reta_size);
      for (std::uint32_t& entry : reta) entry = static_cast<std::uint32_t>(gen() % n);
      ASSERT_EQ(set_rss(port, reta, {}), 0);
      break;
    }
    case 4: {
      const Flow flow = make_flow(ip_proto_tcp, "10.77.0.2", "10.77.0.1",
                                  static_cast<std::uint16_t>(gen()), 5201);
      Rule rule{.flow = flow, .ring = static_cast<std::uint32_t>(gen() % rx_rings(port))};
      const int err = add_rule(port, rule);
      EXPECT_TRUE(!err || err == EBUSY) << err;
      break;
    }
    case 5: {
      const Fd promisc = membership(port, PACKET_MR_PROMISC);
      sleep_for(std::chrono::milliseconds(100));
      break;
    }
  }
}

TEST_F(StressTest, ReconfigureUnderTraffic) {
  this->allow_missed();
  BackgroundStream forward(env().dut(), env().far(), {.streams = 2});
  BackgroundStream reverse(env().far(), env().dut(), {.streams = 2, .ip_v6 = true});
  const std::vector<Port*> ports = env().driver_ports();
  std::mt19937 gen(0x5EED);
  const auto deadline = std::chrono::steady_clock::now() + churn_time;

  for (int step = 0; std::chrono::steady_clock::now() < deadline; step++) {
    const Port& port = *ports[gen() % ports.size()];
    churn(port, step, gen);
    if (testing::Test::HasFatalFailure()) return;
    ASSERT_TRUE(wait_carrier(env().dut()) && wait_carrier(env().far())) << "step " << step;
    sleep_for(std::chrono::milliseconds(300));
  }

  env().restore();
  ASSERT_TRUE(env().settle());
  const std::uint64_t mark = forward.bytes() + reverse.bytes();
  sleep_for(std::chrono::milliseconds(3000));
  EXPECT_GT(forward.bytes() + reverse.bytes(), mark) << "traffic did not recover";

  const StreamResult forward_result = forward.stop();
  const StreamResult reverse_result = reverse.stop();
  EXPECT_TRUE(forward_result.ok) << forward_result.error;
  EXPECT_TRUE(forward_result.intact);
  EXPECT_TRUE(reverse_result.ok) << reverse_result.error;
  EXPECT_TRUE(reverse_result.intact);
}

}  // namespace
}  // namespace hwtest
