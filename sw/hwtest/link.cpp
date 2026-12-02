#include "link.hpp"

#include <arpa/inet.h>
#include <linux/ethtool.h>
#include <linux/rtnetlink.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace hwtest {

inline constexpr std::size_t link_stats_count = sizeof(LinkStats) / sizeof(std::uint64_t);
static_assert(link_stats_count == 25);

LinkStats operator-(const LinkStats& a, const LinkStats& b) {
  std::array<std::uint64_t, link_stats_count> x{};
  std::array<std::uint64_t, link_stats_count> y{};
  std::memcpy(x.data(), &a, sizeof(a));
  std::memcpy(y.data(), &b, sizeof(b));
  for (std::size_t i = 0; i < link_stats_count; i++) x[i] -= y[i];

  LinkStats delta;
  std::memcpy(static_cast<void*>(&delta), x.data(), sizeof(delta));
  return delta;
}

void port_open(Port& port) {
  port.ctl = in_netns(port.ns_fd.get(), [] {
    return Fd(check_error(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), "ctl socket"));
  });
  port.rtnl = in_netns(port.ns_fd.get(), [] {
    return Fd(
        check_error(socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE), "rtnl socket"));
  });
}

std::string ns_cmd(const Port& port, const std::string& cmd) {
  return port.ns.empty() ? cmd : "ip netns exec " + port.ns + " " + cmd;
}

std::string port_shell(const Port& port, const std::string& cmd) {
  return shell(ns_cmd(port, cmd));
}

ShellResult port_shell_status(const Port& port, const std::string& cmd) {
  return shell_status(ns_cmd(port, cmd));
}

std::string mac_text(const MacAddr& mac) {
  std::array<char, 18> text{};
  std::snprintf(text.data(), text.size(), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2],
                mac[3], mac[4], mac[5]);
  return text.data();
}

MacAddr parse_mac(const std::string& text) {
  std::string hex;
  for (const char c : text) {
    if (c != ':') hex += c;
  }
  if (hex.size() != 12) throw std::invalid_argument("bad mac " + text);

  MacAddr mac{};
  for (std::size_t i = 0; i < mac.size(); i++)
    mac[i] = static_cast<std::uint8_t>(std::stoul(hex.substr(i * 2, 2), nullptr, 16));
  return mac;
}

static ifreq make_ifreq(const Port& port) {
  ifreq ifr{};
  std::strncpy(ifr.ifr_name, port.name.c_str(), IFNAMSIZ - 1);
  return ifr;
}

static int ifreq_ioctl(const Port& port, unsigned long request, ifreq& ifr) {
  return ioctl(port.ctl.get(), request, &ifr) < 0 ? errno : 0;
}

int port_ifindex(const Port& port) {
  ifreq ifr = make_ifreq(port);
  const int err = ifreq_ioctl(port, SIOCGIFINDEX, ifr);
  if (err) throw SysError("ifindex " + port.name, err);
  return ifr.ifr_ifindex;
}

LinkState link_state(const Port& port) {
  static std::atomic<std::uint32_t> seq = 0;
  struct {
    nlmsghdr hdr;
    ifinfomsg ifi;
  } req{};
  req.hdr.nlmsg_len = NLMSG_LENGTH(sizeof(ifinfomsg));
  req.hdr.nlmsg_type = RTM_GETLINK;
  req.hdr.nlmsg_flags = NLM_F_REQUEST;
  req.hdr.nlmsg_seq = ++seq;
  req.ifi.ifi_family = AF_UNSPEC;
  req.ifi.ifi_index = port_ifindex(port);
  check_error(send(port.rtnl.get(), &req, req.hdr.nlmsg_len, 0), "rtnl send");

  std::vector<std::uint64_t> buf(8192);
  for (;;) {
    const ssize_t len =
        check_error(recv(port.rtnl.get(), buf.data(), buf.size() * sizeof(buf[0]), 0), "rtnl recv");
    int remain = static_cast<int>(len);

    for (nlmsghdr* nh = reinterpret_cast<nlmsghdr*>(buf.data()); NLMSG_OK(nh, remain);
         nh = NLMSG_NEXT(nh, remain)) {
      if (nh->nlmsg_seq != req.hdr.nlmsg_seq) continue;
      if (nh->nlmsg_type == NLMSG_ERROR) {
        const nlmsgerr* err = static_cast<const nlmsgerr*>(NLMSG_DATA(nh));
        throw SysError("RTM_GETLINK " + port.name, -err->error);
      }
      if (nh->nlmsg_type != RTM_NEWLINK) continue;

      const ifinfomsg* ifi = static_cast<const ifinfomsg*>(NLMSG_DATA(nh));
      LinkState state{.up = (ifi->ifi_flags & IFF_UP) != 0};
      int attr_len = static_cast<int>(IFLA_PAYLOAD(nh));

      for (rtattr* rta = IFLA_RTA(ifi); RTA_OK(rta, attr_len); rta = RTA_NEXT(rta, attr_len)) {
        const void* data = RTA_DATA(rta);
        const std::size_t data_len = RTA_PAYLOAD(rta);
        if (rta->rta_type == IFLA_MTU)
          std::memcpy(&state.mtu, data, sizeof(state.mtu));
        else if (rta->rta_type == IFLA_CARRIER)
          state.carrier = *static_cast<const std::uint8_t*>(data) != 0;
        else if (rta->rta_type == IFLA_CARRIER_CHANGES)
          std::memcpy(&state.carrier_changes, data, sizeof(state.carrier_changes));
        else if (rta->rta_type == IFLA_ADDRESS && data_len == state.mac.size())
          std::memcpy(state.mac.data(), data, state.mac.size());
        else if (rta->rta_type == IFLA_STATS64)
          std::memcpy(static_cast<void*>(&state.stats), data,
                      std::min(data_len, sizeof(state.stats)));
      }
      return state;
    }
  }
}

LinkStats link_stats(const Port& port) { return link_state(port).stats; }

int set_up(const Port& port, bool up) {
  ifreq ifr = make_ifreq(port);
  const int err = ifreq_ioctl(port, SIOCGIFFLAGS, ifr);
  if (err) return err;

  ifr.ifr_flags = static_cast<short>(up ? ifr.ifr_flags | IFF_UP : ifr.ifr_flags & ~IFF_UP);
  return ifreq_ioctl(port, SIOCSIFFLAGS, ifr);
}

int set_mtu(const Port& port, std::uint32_t mtu) {
  ifreq ifr = make_ifreq(port);
  ifr.ifr_mtu = static_cast<int>(mtu);
  return ifreq_ioctl(port, SIOCSIFMTU, ifr);
}

int set_mac(const Port& port, const MacAddr& mac) {
  ifreq ifr = make_ifreq(port);
  ifr.ifr_hwaddr.sa_family = ARPHRD_ETHER;
  std::memcpy(ifr.ifr_hwaddr.sa_data, mac.data(), mac.size());
  return ifreq_ioctl(port, SIOCSIFHWADDR, ifr);
}

bool wait_carrier(const Port& port, std::chrono::milliseconds timeout) {
  return wait_until(timeout, [&] { return link_state(port).carrier; });
}

static int ethtool_ioctl(const Port& port, void* data) {
  ifreq ifr = make_ifreq(port);
  ifr.ifr_data = static_cast<char*>(data);
  return ifreq_ioctl(port, SIOCETHTOOL, ifr);
}

static void check_ethtool(const Port& port, void* data, const std::string& what) {
  const int err = ethtool_ioctl(port, data);
  if (err) throw SysError(what + " " + port.name, err);
}

Channels get_channels(const Port& port) {
  ethtool_channels ch{.cmd = ETHTOOL_GCHANNELS};
  check_ethtool(port, &ch, "ETHTOOL_GCHANNELS");
  return Channels{.max_combined = ch.max_combined, .combined = ch.combined_count};
}

int set_channels(const Port& port, std::uint32_t combined) {
  ethtool_channels ch{.cmd = ETHTOOL_SCHANNELS};
  ch.combined_count = combined;
  return ethtool_ioctl(port, &ch);
}

std::uint32_t rx_rings(const Port& port) {
  ethtool_rxnfc info{.cmd = ETHTOOL_GRXRINGS};
  check_ethtool(port, &info, "ETHTOOL_GRXRINGS");
  return static_cast<std::uint32_t>(info.data);
}

static std::vector<std::uint32_t> rxfh_buf(std::size_t indir_size, std::size_t key_size) {
  const std::size_t bytes = sizeof(ethtool_rxfh) + indir_size * sizeof(std::uint32_t) + key_size;
  return std::vector<std::uint32_t>((bytes + 3) / 4);
}

Rss get_rss(const Port& port) {
  std::vector<std::uint32_t> buf = rxfh_buf(0, 0);
  ethtool_rxfh* rxfh = reinterpret_cast<ethtool_rxfh*>(buf.data());
  rxfh->cmd = ETHTOOL_GRSSH;
  check_ethtool(port, rxfh, "ETHTOOL_GRSSH");

  const std::uint32_t indir_size = rxfh->indir_size;
  const std::uint32_t key_size = rxfh->key_size;
  buf = rxfh_buf(indir_size, key_size);
  rxfh = reinterpret_cast<ethtool_rxfh*>(buf.data());
  rxfh->cmd = ETHTOOL_GRSSH;
  rxfh->indir_size = indir_size;
  rxfh->key_size = key_size;
  check_ethtool(port, rxfh, "ETHTOOL_GRSSH");

  const std::uint32_t* indir = rxfh->rss_config;
  const std::uint8_t* key = reinterpret_cast<const std::uint8_t*>(indir + indir_size);
  return Rss{
      .reta = std::vector<std::uint32_t>(indir, indir + indir_size),
      .key = Bytes(key, key + key_size),
      .hfunc = rxfh->hfunc,
  };
}

int set_rss(const Port& port, std::span<const std::uint32_t> reta,
            std::span<const std::uint8_t> key, std::uint8_t hfunc) {
  std::vector<std::uint32_t> buf = rxfh_buf(reta.size(), key.size());
  ethtool_rxfh* rxfh = reinterpret_cast<ethtool_rxfh*>(buf.data());
  rxfh->cmd = ETHTOOL_SRSSH;
  rxfh->indir_size =
      reta.empty() ? ETH_RXFH_INDIR_NO_CHANGE : static_cast<std::uint32_t>(reta.size());
  rxfh->key_size = static_cast<std::uint32_t>(key.size());
  rxfh->hfunc = hfunc;
  std::ranges::copy(reta, rxfh->rss_config);
  std::ranges::copy(key, reinterpret_cast<std::uint8_t*>(rxfh->rss_config + reta.size()));
  return ethtool_ioctl(port, rxfh);
}

int reset_rss(const Port& port) {
  std::vector<std::uint32_t> buf = rxfh_buf(0, 0);
  ethtool_rxfh* rxfh = reinterpret_cast<ethtool_rxfh*>(buf.data());
  rxfh->cmd = ETHTOOL_SRSSH;
  return ethtool_ioctl(port, rxfh);
}

std::vector<std::uint32_t> default_reta(std::uint32_t queues) {
  std::vector<std::uint32_t> reta(rss_reta_size);
  for (std::size_t i = 0; i < reta.size(); i++) reta[i] = static_cast<std::uint32_t>(i % queues);
  return reta;
}

static ethtool_rx_flow_spec flow_spec(const Rule& rule, bool exact) {
  const Flow& flow = rule.flow;
  const bool tcp = flow.l4_proto == ip_proto_tcp;
  const std::uint16_t sport_mask = exact ? 0xFFFF : 0xFF00;
  ethtool_rx_flow_spec fs{};

  if (flow.ip_v6) {
    fs.flow_type = tcp ? TCP_V6_FLOW : UDP_V6_FLOW;
    ethtool_tcpip6_spec& h = fs.h_u.tcp_ip6_spec;
    ethtool_tcpip6_spec& m = fs.m_u.tcp_ip6_spec;
    std::memcpy(h.ip6src, flow.src.data(), sizeof(h.ip6src));
    std::memcpy(h.ip6dst, flow.dst.data(), sizeof(h.ip6dst));
    h.psrc = htons(flow.sport);
    h.pdst = htons(flow.dport);
    std::memset(m.ip6src, 0xFF, sizeof(m.ip6src));
    std::memset(m.ip6dst, 0xFF, sizeof(m.ip6dst));
    m.psrc = htons(sport_mask);
    m.pdst = 0xFFFF;
  } else {
    fs.flow_type = tcp ? TCP_V4_FLOW : UDP_V4_FLOW;
    ethtool_tcpip4_spec& h = fs.h_u.tcp_ip4_spec;
    ethtool_tcpip4_spec& m = fs.m_u.tcp_ip4_spec;
    std::memcpy(&h.ip4src, flow.src.data(), sizeof(h.ip4src));
    std::memcpy(&h.ip4dst, flow.dst.data(), sizeof(h.ip4dst));
    h.psrc = htons(flow.sport);
    h.pdst = htons(flow.dport);
    m.ip4src = 0xFFFFFFFF;
    m.ip4dst = 0xFFFFFFFF;
    m.psrc = htons(sport_mask);
    m.pdst = 0xFFFF;
  }
  fs.ring_cookie = rule.ring;
  fs.location = rule.location;
  return fs;
}

static Rule rule_from_spec(const ethtool_rx_flow_spec& fs) {
  const std::uint32_t type = fs.flow_type;
  Rule rule{
      .ring = static_cast<std::uint32_t>(fs.ring_cookie),
      .location = fs.location,
  };
  rule.flow.ip_v6 = type == TCP_V6_FLOW || type == UDP_V6_FLOW;
  rule.flow.l4_proto = type == TCP_V4_FLOW || type == TCP_V6_FLOW ? ip_proto_tcp : ip_proto_udp;

  if (rule.flow.ip_v6) {
    const ethtool_tcpip6_spec& h = fs.h_u.tcp_ip6_spec;
    std::memcpy(rule.flow.src.data(), h.ip6src, sizeof(h.ip6src));
    std::memcpy(rule.flow.dst.data(), h.ip6dst, sizeof(h.ip6dst));
    rule.flow.sport = ntohs(h.psrc);
    rule.flow.dport = ntohs(h.pdst);
  } else {
    const ethtool_tcpip4_spec& h = fs.h_u.tcp_ip4_spec;
    std::memcpy(rule.flow.src.data(), &h.ip4src, sizeof(h.ip4src));
    std::memcpy(rule.flow.dst.data(), &h.ip4dst, sizeof(h.ip4dst));
    rule.flow.sport = ntohs(h.psrc);
    rule.flow.dport = ntohs(h.pdst);
  }
  return rule;
}

int add_rule(const Port& port, Rule& rule, bool exact) {
  ethtool_rxnfc info{.cmd = ETHTOOL_SRXCLSRLINS};
  info.fs = flow_spec(rule, exact);
  const int err = ethtool_ioctl(port, &info);
  if (!err) rule.location = info.fs.location;
  return err;
}

int get_rule(const Port& port, std::uint32_t location, Rule& rule) {
  ethtool_rxnfc info{.cmd = ETHTOOL_GRXCLSRULE};
  info.fs.location = location;
  const int err = ethtool_ioctl(port, &info);
  if (!err) rule = rule_from_spec(info.fs);
  return err;
}

int del_rule(const Port& port, std::uint32_t location) {
  ethtool_rxnfc info{.cmd = ETHTOOL_SRXCLSRLDEL};
  info.fs.location = location;
  return ethtool_ioctl(port, &info);
}

std::vector<std::uint32_t> rule_locations(const Port& port) {
  ethtool_rxnfc count{.cmd = ETHTOOL_GRXCLSRLCNT};
  check_ethtool(port, &count, "ETHTOOL_GRXCLSRLCNT");
  if (!count.rule_cnt) return {};

  const std::size_t bytes = sizeof(ethtool_rxnfc) + count.rule_cnt * sizeof(std::uint32_t);
  std::vector<std::uint64_t> buf((bytes + 7) / 8);
  ethtool_rxnfc* info = reinterpret_cast<ethtool_rxnfc*>(buf.data());
  info->cmd = ETHTOOL_GRXCLSRLALL;
  info->rule_cnt = count.rule_cnt;
  check_ethtool(port, info, "ETHTOOL_GRXCLSRLALL");
  return std::vector<std::uint32_t>(info->rule_locs, info->rule_locs + info->rule_cnt);
}

static const std::string& feature_long_name(const std::string& feature) {
  static const std::map<std::string, std::string> names = {
      {"rx", "rx-checksumming"},
      {"tx", "tx-checksumming"},
      {"sg", "scatter-gather"},
      {"tso", "tcp-segmentation-offload"},
      {"gso", "generic-segmentation-offload"},
      {"gro", "generic-receive-offload"},
      {"rxhash", "receive-hashing"},
      {"ntuple", "ntuple-filters"},
  };
  return names.at(feature);
}

std::map<std::string, bool> feature_states(const Port& port) {
  std::map<std::string, bool> long_states;
  std::map<std::string, bool> states;

  for (const std::string& line : split(port_shell(port, "ethtool -k " + port.name), '\n')) {
    const std::vector<std::string> parts = words(line);
    if (parts.size() >= 2 && parts[0].ends_with(":"))
      long_states[parts[0].substr(0, parts[0].size() - 1)] = parts[1] == "on";
  }
  for (const std::string& feature : driver_features) {
    const auto it = long_states.find(feature_long_name(feature));
    if (it != long_states.end()) states[feature] = it->second;
  }
  return states;
}

bool feature_on(const Port& port, const std::string& feature) {
  const std::map<std::string, bool> states = feature_states(port);
  const auto it = states.find(feature);
  if (it == states.end()) throw std::runtime_error("unknown feature " + feature);
  return it->second;
}

void set_feature(const Port& port, const std::string& feature, bool on) {
  port_shell(port, "ethtool -K " + port.name + " " + feature + (on ? " on" : " off"));
}

std::map<std::string, std::uint64_t> snmp(const Port& port) {
  return in_netns(port.ns_fd.get(), [] {
    std::map<std::string, std::uint64_t> counters;
    const std::vector<std::string> lines = split(read_file("/proc/thread-self/net/snmp"), '\n');

    for (std::size_t i = 0; i + 1 < lines.size(); i += 2) {
      const std::vector<std::string> keys = words(lines[i]);
      const std::vector<std::string> values = words(lines[i + 1]);
      if (keys.empty() || values.size() != keys.size()) continue;
      const std::string group = keys[0].substr(0, keys[0].size() - 1);
      for (std::size_t k = 1; k < keys.size(); k++)
        counters[group + "." + keys[k]] = std::stoull(values[k]);
    }

    for (const std::string& line : split(read_file("/proc/thread-self/net/snmp6"), '\n')) {
      const std::vector<std::string> parts = words(line);
      if (parts.size() == 2) counters[parts[0]] = std::stoull(parts[1]);
    }
    return counters;
  });
}

std::vector<MacAddr> mc_addrs(const Port& port) {
  const std::string text =
      in_netns(port.ns_fd.get(), [] { return read_file("/proc/thread-self/net/dev_mcast"); });
  std::vector<MacAddr> addrs;

  for (const std::string& line : split(text, '\n')) {
    const std::vector<std::string> parts = words(line);
    if (parts.size() == 5 && parts[1] == port.name) addrs.push_back(parse_mac(parts[4]));
  }
  return addrs;
}

std::optional<int> queue_irq_cpu(const Port& port, std::uint32_t queue) {
  const std::string irq_name = port.name + "-rx-" + std::to_string(queue);

  for (const std::string& line : split(read_file("/proc/interrupts"), '\n')) {
    const std::vector<std::string> parts = words(line);
    if (parts.size() < 2 || parts.back() != irq_name) continue;

    const std::string irq = parts[0].substr(0, parts[0].find(':'));
    const std::optional<std::string> cpus =
        try_read_file("/proc/irq/" + irq + "/effective_affinity_list");
    if (!cpus || trim(*cpus).empty()) return std::nullopt;
    return std::stoi(trim(*cpus));
  }
  return std::nullopt;
}

}  // namespace hwtest
