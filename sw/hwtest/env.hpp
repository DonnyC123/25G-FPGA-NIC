#pragma once

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "link.hpp"
#include "traffic.hpp"

namespace hwtest {

enum class Side { dut, far };
enum class Direction { dut_to_far, far_to_dut };

std::string side_name(const testing::TestParamInfo<Side>& info);
std::string direction_name(const testing::TestParamInfo<Direction>& info);

inline constexpr std::uint32_t nic_regs_port_stride = 0x400;
inline constexpr std::uint32_t nic_regs_version = 0x00010000;
inline constexpr std::uint32_t nic_reg_version = 0x000;
inline constexpr std::uint32_t nic_reg_tx_chan = 0x008;
inline constexpr std::uint32_t nic_reg_rss_ctrl = 0x010;
inline constexpr std::uint32_t nic_reg_rss_key = 0x014;
inline constexpr std::uint32_t nic_reg_reta = 0x03C;
inline constexpr std::uint32_t nic_reg_mac_lo = 0x04C;
inline constexpr std::uint32_t nic_reg_mac_hi = 0x050;
inline constexpr std::uint32_t nic_reg_mc_hash_lo = 0x054;
inline constexpr std::uint32_t nic_reg_mc_hash_hi = 0x058;
inline constexpr std::uint32_t nic_reg_filter = 0x05C;
inline constexpr std::uint32_t nic_reg_tx_state = 0x068;
inline constexpr std::uint32_t rss_ctrl_chan_shift = 8;
inline constexpr std::uint32_t reta_entry_bits = 2;

class UserBar {
 public:
  explicit UserBar(const std::string& pci);
  UserBar(const UserBar&) = delete;
  UserBar& operator=(const UserBar&) = delete;
  ~UserBar();

  std::uint32_t read(int dev_port, std::uint32_t off) const;
  std::string tx_state(int dev_port) const;

 private:
  void* _base = nullptr;
  std::size_t _size = 0;
};

struct Options {
  std::string dut;
  std::string far;
  std::string ko;
  double min_gbps = 10;
  bool allow_stale = false;
};

struct SavedLink {
  std::string name;
  std::uint32_t mtu = default_mtu;
  bool up = false;
  std::vector<std::string> addrs;
};

class TopologyEnv : public testing::Environment {
 public:
  TopologyEnv(Options options, bool pair);

  void SetUp() override;
  void TearDown() override;

  bool pair() const { return this->_pair; }
  const Options& options() const { return this->_options; }
  Port& port(Side side) { return side == Side::dut ? *this->_dut : *this->_far; }
  Port& dut() { return *this->_dut; }
  Port& far() { return *this->_far; }
  Port* idle() { return this->_idle.get(); }
  Path path(Direction dir);
  std::vector<Port*> ports();
  std::vector<Port*> driver_ports();
  const UserBar* bar() const { return this->_bar.get(); }
  const std::string& bar_error() const { return this->_bar_error; }

  void restore();
  void link_neighbors();
  bool settle();
  std::string describe();

 private:
  void check_module();
  void discover();
  void build_netns();
  void configure(Port& port);
  void capture_baseline(Port& port);
  void restore_port(Port& port);
  void teardown_netns();

  Options _options;
  bool _pair;
  std::unique_ptr<Port> _dut;
  std::unique_ptr<Port> _far;
  std::unique_ptr<Port> _idle;
  std::unique_ptr<UserBar> _bar;
  std::string _bar_error;
  std::vector<SavedLink> _saved;
};

TopologyEnv& env();
int run_tests(int argc, char** argv, bool pair);

class HwTest : public testing::Test {
 protected:
  void SetUp() override;
  void TearDown() override;

  void allow_missed() { this->_allow_missed = true; }

 private:
  Fd _kmsg;
  std::vector<std::pair<Port*, LinkState>> _start;
  bool _allow_missed = false;
};

template <typename Param>
class HwTestP : public HwTest, public testing::WithParamInterface<Param> {};

}  // namespace hwtest
