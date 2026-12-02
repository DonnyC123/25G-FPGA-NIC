#include <algorithm>
#include <map>
#include <random>
#include <set>
#include <tuple>

#include "build_mode.hpp"

namespace hwtest {
namespace {

struct FlowKind {
  bool ip_v6 = false;
  std::uint8_t proto = ip_proto_udp;
};

const std::vector<FlowKind> flow_kinds = {
    {.ip_v6 = false, .proto = ip_proto_tcp},
    {.ip_v6 = false, .proto = ip_proto_udp},
    {.ip_v6 = true, .proto = ip_proto_tcp},
    {.ip_v6 = true, .proto = ip_proto_udp},
};

std::string kind_name(const FlowKind& kind) {
  return std::string(kind.proto == ip_proto_tcp ? "tcp" : "udp") + (kind.ip_v6 ? "6" : "4");
}

inline constexpr std::uint32_t steer_magic = 0x48575354;
inline constexpr std::size_t flow_count = 256;

Flow random_flow(std::mt19937& gen, const FlowKind& kind) {
  Flow flow{.ip_v6 = kind.ip_v6, .l4_proto = kind.proto};
  const std::size_t len = kind.ip_v6 ? 16 : 4;
  flow.src[0] = kind.ip_v6 ? 0xfd : 10;
  flow.dst[0] = kind.ip_v6 ? 0xfd : 10;
  flow.src[1] = 0x88;
  flow.dst[1] = 0x99;
  for (std::size_t i = 2; i < len; i++) {
    flow.src[i] = static_cast<std::uint8_t>(gen());
    flow.dst[i] = static_cast<std::uint8_t>(gen());
  }
  flow.sport = static_cast<std::uint16_t>(1024 + gen() % 60000);
  flow.dport = static_cast<std::uint16_t>(1024 + gen() % 60000);
  return flow;
}

std::optional<std::uint32_t> flow_index(std::span<const std::uint8_t> frame) {
  const std::optional<IpView> view = parse_ip(frame);
  if (!view) return std::nullopt;
  const std::size_t hdr = view->l4_proto == ip_proto_tcp ? 20 : 8;
  if (view->l4_len < hdr + 8 || load_be32(&frame[view->l4_off + hdr]) != steer_magic)
    return std::nullopt;
  return load_be32(&frame[view->l4_off + hdr + 4]);
}

std::map<std::uint32_t, std::uint32_t> queue_by_flow(const Path& path,
                                                     const std::vector<Flow>& flows,
                                                     std::uint32_t queues) {
  const MacAddr dst = port_mac(path.rx);
  const MacAddr src = port_mac(path.tx);
  QueueTap tap(path.rx, queues);
  const Fd tx = tx_socket(path.tx);

  for (std::uint32_t i = 0; i < flows.size(); i++) {
    Bytes payload(8);
    store_be32(&payload[0], steer_magic);
    store_be32(&payload[4], i);
    send_frame(tx, ip_frame(dst, src, flows[i], payload));
  }

  std::map<std::uint32_t, std::uint32_t> queues_seen;
  const FrameMatch match = [](std::span<const std::uint8_t> frame) {
    return flow_index(frame).has_value();
  };
  for (const Tapped& tapped : tap.collect(match, flows.size(), std::chrono::milliseconds(3000))) {
    const std::uint32_t idx = *flow_index(tapped.frame);
    const auto [it, fresh] = queues_seen.emplace(idx, tapped.queue);
    EXPECT_TRUE(fresh) << "flow " << idx << " seen twice";
  }
  return queues_seen;
}

std::uint32_t rss_queue(const Rss& rss, const Flow& flow) {
  return rss.reta[toeplitz(rss.key, rss_input(flow)) % rss_reta_size];
}

using SteeringTest = HwTestP<std::tuple<Direction, FlowKind>>;
using ArfsTest = HwTestP<Direction>;

TEST_P(SteeringTest, RssMatchesToeplitz) {
  const auto [dir, kind] = GetParam();
  const Path path = env().path(dir);
  const std::uint32_t n = rx_rings(path.rx);
  if (n < 2) GTEST_SKIP() << "needs 2 queues";

  std::mt19937 gen(0x5EED);
  for (int round = 0; round < 2; round++) {
    if (round) {
      std::vector<std::uint32_t> reta(rss_reta_size);
      Bytes key(rss_key_len);
      for (std::uint32_t& entry : reta) entry = static_cast<std::uint32_t>(gen() % n);
      for (std::uint8_t& byte : key) byte = static_cast<std::uint8_t>(gen());
      ASSERT_EQ(set_rss(path.rx, reta, key), 0);
    }

    const Rss rss = get_rss(path.rx);
    std::vector<Flow> flows;
    for (std::size_t i = 0; i < flow_count; i++) flows.push_back(random_flow(gen, kind));

    const std::map<std::uint32_t, std::uint32_t> queues = queue_by_flow(path, flows, n);
    EXPECT_EQ(queues.size(), flows.size()) << "round " << round;
    std::size_t wrong = 0;
    for (const auto& [idx, queue] : queues) {
      const std::uint32_t want = rss_queue(rss, flows[idx]);
      if (queue != want && wrong++ < 5)
        ADD_FAILURE() << "round " << round << " flow " << idx << " on queue " << queue
                      << ", Toeplitz says " << want;
    }
    EXPECT_EQ(wrong, 0u) << "round " << round;
  }
}

TEST_P(SteeringTest, NtupleOverridesRss) {
  const auto [dir, kind] = GetParam();
  const Path path = env().path(dir);
  const std::uint32_t n = rx_rings(path.rx);
  if (n < 2) GTEST_SKIP() << "needs 2 queues";

  const Rss rss = get_rss(path.rx);
  std::mt19937 gen(0xF10E);
  std::vector<Flow> flows;
  std::vector<std::uint32_t> by_rss;
  std::vector<std::uint32_t> by_rule;
  std::set<std::uint8_t> slots;

  while (flows.size() < 32) {
    const Flow flow = random_flow(gen, kind);
    if (!slots.insert(flow_slot(flow)).second) continue;
    const std::uint32_t queue = rss_queue(rss, flow);
    const std::uint32_t ring = (queue + 1 + static_cast<std::uint32_t>(gen() % (n - 1))) % n;
    Rule rule{.flow = flow, .ring = ring};
    ASSERT_EQ(add_rule(path.rx, rule), 0);
    flows.push_back(flow);
    by_rss.push_back(queue);
    by_rule.push_back(rule.ring);
  }

  const std::map<std::uint32_t, std::uint32_t> steered = queue_by_flow(path, flows, n);
  EXPECT_EQ(steered.size(), flows.size());
  for (const auto& [idx, queue] : steered)
    EXPECT_EQ(queue, by_rule[idx]) << "flow " << idx << " with a rule";

  for (const std::uint32_t location : rule_locations(path.rx))
    ASSERT_EQ(del_rule(path.rx, location), 0);

  const std::map<std::uint32_t, std::uint32_t> unsteered = queue_by_flow(path, flows, n);
  EXPECT_EQ(unsteered.size(), flows.size());
  for (const auto& [idx, queue] : unsteered)
    EXPECT_EQ(queue, by_rss[idx]) << "flow " << idx << " after its rule was deleted";
}

TEST_P(ArfsTest, FlowFollowsReceiverCpu) {
  const Path path = env().path(GetParam());
  const std::uint32_t n = rx_rings(path.rx);
  if (n < 2) GTEST_SKIP() << "needs 2 queues";

  std::vector<int> cpus;
  for (std::uint32_t q = 0; q < n; q++) {
    const std::optional<int> cpu = queue_irq_cpu(path.rx, q);
    if (!cpu) GTEST_SKIP() << "no irq named " << path.rx.name << "-rx-" << q;
    cpus.push_back(*cpu);
  }
  if (std::set<int>(cpus.begin(), cpus.end()).size() != n) GTEST_SKIP() << "rx queues share a cpu";

  const std::string entries_path = "/proc/sys/net/core/rps_sock_flow_entries";
  const std::string saved_entries = trim(read_file(entries_path));
  const auto flow_cnt = [&](int count) {
    for (std::uint32_t q = 0; q < n; q++)
      port_shell(path.rx, "sh -c 'echo " + std::to_string(count) + " > /sys/class/net/" +
                              path.rx.name + "/queues/rx-" + std::to_string(q) + "/rps_flow_cnt'");
  };
  const Defer restore([&] {
    try {
      flow_cnt(0);
      write_file(entries_path, saved_entries);
    } catch (...) {
    }
  });
  write_file(entries_path, "32768");
  flow_cnt(4096);

  for (const std::uint32_t target : {0u, n - 1}) {
    BackgroundStream background(path.tx, path.rx, {.rx_cpu = cpus[target]});
    sleep_for(std::chrono::milliseconds(1000));
    QueueTap tap(path.rx, n);
    const std::vector<Tapped> tapped =
        tap.collect(data_segments(path.tx, false), 2000, std::chrono::milliseconds(3000));
    const StreamResult result = background.stop();

    EXPECT_TRUE(result.ok) << result.error;
    EXPECT_TRUE(result.intact);
    ASSERT_FALSE(tapped.empty());
    const std::size_t on_target = static_cast<std::size_t>(
        std::ranges::count_if(tapped, [&](const Tapped& t) { return t.queue == target; }));
    EXPECT_GE(on_target * 10, tapped.size() * 9)
        << on_target << " of " << tapped.size() << " segments on queue " << target << " (cpu "
        << cpus[target] << ")";
  }
}

INSTANTIATE_TEST_SUITE_P(Hw, SteeringTest,
                         testing::Combine(testing::ValuesIn(driver_rx_directions),
                                          testing::ValuesIn(flow_kinds)),
                         [](const testing::TestParamInfo<SteeringTest::ParamType>& info) {
                           return direction_text(std::get<0>(info.param)) + "_" +
                                  kind_name(std::get<1>(info.param));
                         });

INSTANTIATE_TEST_SUITE_P(Hw, ArfsTest, testing::ValuesIn(driver_rx_directions), direction_name);

}  // namespace
}  // namespace hwtest
