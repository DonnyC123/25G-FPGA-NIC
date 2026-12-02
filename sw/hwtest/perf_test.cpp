#include <cstdio>

#include "build_mode.hpp"

namespace hwtest {
namespace {

using PerfTest = HwTestP<Direction>;
using DuplexTest = HwTest;

inline constexpr std::chrono::milliseconds perf_time{5000};

void report(const char* name, const Path& path, const StreamResult& result) {
  std::printf("%s %s -> %s: %.2f Gb/s, %llu retransmits\n", name, path.tx.name.c_str(),
              path.rx.name.c_str(), result.gbps(), static_cast<unsigned long long>(result.retrans));
  testing::Test::RecordProperty(std::string(name) + "_gbps", std::to_string(result.gbps()));
}

void expect_stream(const StreamResult& result) {
  EXPECT_TRUE(result.ok) << result.error;
  EXPECT_TRUE(result.intact);
}

TEST_P(PerfTest, SingleStream) {
  this->allow_missed();
  const Path path = env().path(GetParam());
  const StreamResult result = stream(path.tx, path.rx, {.duration = perf_time});
  expect_stream(result);
  report("single", path, result);
  EXPECT_GE(result.gbps(), env().options().min_gbps);
}

TEST_P(PerfTest, FourStreams) {
  this->allow_missed();
  const Path path = env().path(GetParam());
  const StreamResult result = stream(path.tx, path.rx, {.duration = perf_time, .streams = 4});
  expect_stream(result);
  report("four", path, result);
  EXPECT_GE(result.gbps(), env().options().min_gbps);
}

TEST_P(PerfTest, JumboStream) {
  this->allow_missed();
  const Path path = env().path(GetParam());
  ASSERT_EQ(set_mtu(path.tx, jumbo_mtu), 0);
  ASSERT_EQ(set_mtu(path.rx, jumbo_mtu), 0);
  ASSERT_TRUE(env().settle());

  const StreamResult result = stream(path.tx, path.rx, {.duration = perf_time});
  expect_stream(result);
  report("jumbo", path, result);
  EXPECT_GE(result.gbps(), env().options().min_gbps);
}

TEST_F(DuplexTest, Bidirectional) {
  this->allow_missed();
  const Path forward = env().path(Direction::dut_to_far);
  const Path reverse = env().path(Direction::far_to_dut);
  BackgroundStream ahead(forward.tx, forward.rx, {.streams = 2});
  BackgroundStream back(reverse.tx, reverse.rx, {.streams = 2});
  sleep_for(perf_time);
  const StreamResult ahead_result = ahead.stop();
  const StreamResult back_result = back.stop();

  expect_stream(ahead_result);
  expect_stream(back_result);
  report("duplex", forward, ahead_result);
  report("duplex", reverse, back_result);
  EXPECT_GE(ahead_result.gbps() + back_result.gbps(), env().options().min_gbps);
}

INSTANTIATE_TEST_SUITE_P(Hw, PerfTest, testing::ValuesIn(directions), direction_name);

}  // namespace
}  // namespace hwtest
