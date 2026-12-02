#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "frame.hpp"
#include "sys.hpp"

namespace hwtest {

struct LinkStats {
  std::uint64_t rx_packets = 0;
  std::uint64_t tx_packets = 0;
  std::uint64_t rx_bytes = 0;
  std::uint64_t tx_bytes = 0;
  std::uint64_t rx_errors = 0;
  std::uint64_t tx_errors = 0;
  std::uint64_t rx_dropped = 0;
  std::uint64_t tx_dropped = 0;
  std::uint64_t multicast = 0;
  std::uint64_t collisions = 0;
  std::uint64_t rx_length_errors = 0;
  std::uint64_t rx_over_errors = 0;
  std::uint64_t rx_crc_errors = 0;
  std::uint64_t rx_frame_errors = 0;
  std::uint64_t rx_fifo_errors = 0;
  std::uint64_t rx_missed_errors = 0;
  std::uint64_t tx_aborted_errors = 0;
  std::uint64_t tx_carrier_errors = 0;
  std::uint64_t tx_fifo_errors = 0;
  std::uint64_t tx_heartbeat_errors = 0;
  std::uint64_t tx_window_errors = 0;
  std::uint64_t rx_compressed = 0;
  std::uint64_t tx_compressed = 0;
  std::uint64_t rx_nohandler = 0;
  std::uint64_t rx_otherhost_dropped = 0;
};

LinkStats operator-(const LinkStats& a, const LinkStats& b);

struct LinkState {
  bool up = false;
  bool carrier = false;
  std::uint32_t carrier_changes = 0;
  std::uint32_t mtu = 0;
  MacAddr mac{};
  LinkStats stats;
};

struct Baseline {
  std::uint32_t channels = 0;
  Bytes rss_key;
  MacAddr mac{};
  std::map<std::string, bool> features;
};

struct Port {
  std::string name;
  std::string ns;
  Fd ns_fd;
  Fd ctl;
  Fd rtnl;
  std::string ip4;
  std::string ip6;
  std::string pci;
  int dev_port = -1;
  bool eth_xdma = false;
  Baseline base;
};

inline constexpr std::uint32_t default_mtu = 1500;
inline constexpr std::uint32_t jumbo_mtu = 9000;
inline constexpr std::uint32_t rule_loc_any = 0xFFFFFFFF;
inline constexpr std::uint8_t rss_hash_top = 1 << 0;
inline constexpr std::uint8_t rss_hash_xor = 1 << 1;
inline constexpr std::chrono::milliseconds carrier_timeout{15000};

void port_open(Port& port);
std::string ns_cmd(const Port& port, const std::string& cmd);
std::string port_shell(const Port& port, const std::string& cmd);
ShellResult port_shell_status(const Port& port, const std::string& cmd);

std::string mac_text(const MacAddr& mac);
MacAddr parse_mac(const std::string& text);

int port_ifindex(const Port& port);
LinkState link_state(const Port& port);
LinkStats link_stats(const Port& port);
int set_up(const Port& port, bool up);
int set_mtu(const Port& port, std::uint32_t mtu);
int set_mac(const Port& port, const MacAddr& mac);
bool wait_carrier(const Port& port, std::chrono::milliseconds timeout = carrier_timeout);

struct Channels {
  std::uint32_t max_combined = 0;
  std::uint32_t combined = 0;
};

Channels get_channels(const Port& port);
int set_channels(const Port& port, std::uint32_t combined);
std::uint32_t rx_rings(const Port& port);

struct Rss {
  std::vector<std::uint32_t> reta;
  Bytes key;
  std::uint8_t hfunc = 0;
};

Rss get_rss(const Port& port);
int set_rss(const Port& port, std::span<const std::uint32_t> reta,
            std::span<const std::uint8_t> key, std::uint8_t hfunc = 0);
int reset_rss(const Port& port);
std::vector<std::uint32_t> default_reta(std::uint32_t queues);

struct Rule {
  Flow flow;
  std::uint32_t ring = 0;
  std::uint32_t location = rule_loc_any;
};

int add_rule(const Port& port, Rule& rule, bool exact = true);
int get_rule(const Port& port, std::uint32_t location, Rule& rule);
int del_rule(const Port& port, std::uint32_t location);
std::vector<std::uint32_t> rule_locations(const Port& port);

inline const std::vector<std::string> driver_features = {"rx",     "tx",     "sg", "tso",
                                                         "rxhash", "ntuple", "gro"};
std::map<std::string, bool> feature_states(const Port& port);
bool feature_on(const Port& port, const std::string& feature);
void set_feature(const Port& port, const std::string& feature, bool on);

std::map<std::string, std::uint64_t> snmp(const Port& port);
std::vector<MacAddr> mc_addrs(const Port& port);
std::optional<int> queue_irq_cpu(const Port& port, std::uint32_t queue);

}  // namespace hwtest
