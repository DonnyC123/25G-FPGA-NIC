#include "env.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>

namespace hwtest {

namespace fs = std::filesystem;

inline constexpr const char* dut_ns = "nic_hwtest_dut";
inline constexpr const char* far_ns = "nic_hwtest_far";

static TopologyEnv* g_env = nullptr;

TopologyEnv& env() { return *g_env; }

std::string side_name(const testing::TestParamInfo<Side>& info) {
  return info.param == Side::dut ? "dut" : "far";
}

std::string direction_name(const testing::TestParamInfo<Direction>& info) {
  return info.param == Direction::dut_to_far ? "dut_to_far" : "far_to_dut";
}

static std::optional<std::pair<std::uint64_t, std::uint64_t>> first_mem_bar(const std::string& pci,
                                                                            int& index) {
  const std::vector<std::string> lines =
      split(read_file("/sys/bus/pci/devices/" + pci + "/resource"), '\n');

  for (index = 0; index < 6 && index < static_cast<int>(lines.size()); index++) {
    const std::vector<std::string> parts = words(lines[index]);
    if (parts.size() < 3) continue;
    const std::uint64_t start = std::stoull(parts[0], nullptr, 16);
    const std::uint64_t end = std::stoull(parts[1], nullptr, 16);
    const std::uint64_t flags = std::stoull(parts[2], nullptr, 16);
    if (start && (flags & 0x200)) return std::pair{start, end};
  }
  return std::nullopt;
}

UserBar::UserBar(const std::string& pci) {
  int index = 0;
  const std::optional<std::pair<std::uint64_t, std::uint64_t>> range = first_mem_bar(pci, index);
  if (!range) throw std::runtime_error(pci + " has no memory BAR");

  const std::string path = "/sys/bus/pci/devices/" + pci + "/resource" + std::to_string(index);
  const Fd fd(open(path.c_str(), O_RDONLY | O_CLOEXEC));
  if (!fd) throw SysError("open " + path, errno);

  const std::size_t size = range->second - range->first + 1;
  void* base = mmap(nullptr, size, PROT_READ, MAP_SHARED, fd.get(), 0);
  if (base == MAP_FAILED)
    throw SysError("mmap " + path + " (boot with iomem=relaxed to allow it)", errno);
  this->_base = base;
  this->_size = size;

  if (size < 2 * nic_regs_port_stride || this->read(0, nic_reg_version) != nic_regs_version)
    throw std::runtime_error(path + " is not the nic_regs BAR");
}

UserBar::~UserBar() {
  if (this->_base) munmap(this->_base, this->_size);
}

std::uint32_t UserBar::read(int dev_port, std::uint32_t off) const {
  const std::size_t at = static_cast<std::size_t>(dev_port) * nic_regs_port_stride + off;
  if (at + sizeof(std::uint32_t) > this->_size)
    throw std::out_of_range("bar offset " + std::to_string(at));
  const volatile std::uint32_t* reg = reinterpret_cast<const volatile std::uint32_t*>(
      static_cast<const std::uint8_t*>(this->_base) + at);
  return *reg;
}

std::string UserBar::tx_state(int dev_port) const {
  const std::uint32_t word = this->read(dev_port, nic_reg_tx_state);
  std::array<char, 96> text{};
  std::snprintf(text.data(), text.size(),
                "lock 0x%x h2c_valid 0x%x h2c_ready 0x%x out_valid %u out_ready %u", word & 0xF,
                word >> 4 & 0xF, word >> 8 & 0xF, word >> 12 & 1, word >> 13 & 1);
  return text.data();
}

TopologyEnv::TopologyEnv(Options options, bool pair) : _options(std::move(options)), _pair(pair) {}

Path TopologyEnv::path(Direction dir) {
  if (dir == Direction::dut_to_far) return Path{.tx = *this->_dut, .rx = *this->_far};
  return Path{.tx = *this->_far, .rx = *this->_dut};
}

std::vector<Port*> TopologyEnv::ports() { return {this->_dut.get(), this->_far.get()}; }

std::vector<Port*> TopologyEnv::driver_ports() {
  std::vector<Port*> ports;
  for (Port* port : this->ports()) {
    if (port->eth_xdma) ports.push_back(port);
  }
  return ports;
}

static bool is_eth_xdma(const fs::path& dev) {
  std::error_code ec;
  const fs::path module = fs::read_symlink(dev / "device" / "driver" / "module", ec);
  return !ec && module.filename() == "eth_xdma";
}

static bool sys_carrier(const std::string& name) {
  const std::optional<std::string> carrier = try_read_file("/sys/class/net/" + name + "/carrier");
  return carrier && trim(*carrier) == "1";
}

static SavedLink save_link(const std::string& name) {
  const std::string sys = "/sys/class/net/" + name + "/";
  SavedLink saved{
      .name = name,
      .mtu = static_cast<std::uint32_t>(std::stoul(trim(read_file(sys + "mtu")))),
      .up = (std::stoul(trim(read_file(sys + "flags")), nullptr, 16) & 1) != 0,
  };

  for (const std::string& line : split(shell("ip -o addr show dev " + name), '\n')) {
    const std::vector<std::string> parts = words(line);
    if (parts.size() < 4) continue;
    if (parts[2] == "inet" ||
        (parts[2] == "inet6" && line.find("scope global") != std::string::npos))
      saved.addrs.push_back(parts[3]);
  }
  return saved;
}

void TopologyEnv::SetUp() {
  try {
    if (geteuid())
      throw std::runtime_error("needs root: bazel run --run_under=sudo //sw/hwtest:<target>");
    this->check_module();
    this->discover();
    this->build_netns();
  } catch (const std::exception& e) {
    GTEST_FAIL() << e.what();
  }
}

void TopologyEnv::TearDown() {
  try {
    if (this->_dut && this->_far && this->_dut->ctl && this->_far->ctl) this->restore();
  } catch (const std::exception& e) {
    ADD_FAILURE() << "restore: " << e.what();
  }
  this->teardown_netns();
}

void TopologyEnv::check_module() {
  if (!fs::exists("/sys/module/eth_xdma"))
    throw std::runtime_error("eth_xdma is not loaded: bazel run //sw/driver:install");
  if (this->_options.ko.empty() || this->_options.allow_stale) return;
  if (!fs::exists(this->_options.ko)) {
    std::fprintf(stderr, "warning: %s not found, not checking the loaded module\n",
                 this->_options.ko.c_str());
    return;
  }

  const std::string built = trim(shell("modinfo -F srcversion " + this->_options.ko));
  const std::string loaded = trim(read_file("/sys/module/eth_xdma/srcversion"));
  if (built != loaded)
    throw std::runtime_error("loaded eth_xdma (" + loaded + ") is not this build (" + built +
                             "): bazel run //sw/driver:install, or pass --allow-stale-module");
}

void TopologyEnv::discover() {
  bool stale = false;
  for (const char* ns : {dut_ns, far_ns}) {
    if (fs::exists(std::string("/run/netns/") + ns)) {
      shell_status(std::string("ip netns del ") + ns);
      stale = true;
    }
  }
  if (stale) sleep_for(std::chrono::milliseconds(2000));

  std::vector<std::unique_ptr<Port>> xdma;
  for (const fs::directory_entry& entry : fs::directory_iterator("/sys/class/net")) {
    if (!is_eth_xdma(entry.path())) continue;
    std::unique_ptr<Port> port = std::make_unique<Port>();
    port->name = entry.path().filename();
    port->eth_xdma = true;
    port->dev_port = std::stoi(trim(read_file(entry.path() / "dev_port")));
    port->pci = fs::read_symlink(entry.path() / "device").filename();
    xdma.push_back(std::move(port));
  }
  std::ranges::sort(xdma, {}, [](const std::unique_ptr<Port>& port) { return port->dev_port; });
  if (xdma.empty()) throw std::runtime_error("no eth_xdma interfaces");

  const auto take = [&](const std::string& name) {
    const auto it = std::ranges::find_if(
        xdma, [&](const std::unique_ptr<Port>& port) { return port->name == name; });
    if (it == xdma.end()) throw std::runtime_error(name + " is not an eth_xdma interface");
    std::unique_ptr<Port> port = std::move(*it);
    xdma.erase(it);
    return port;
  };

  if (this->_pair) {
    if (xdma.size() < 2)
      throw std::runtime_error("the pair suite needs both FPGA ports, cabled to each other");
    this->_dut = take(this->_options.dut.empty() ? xdma[0]->name : this->_options.dut);
    this->_far = take(this->_options.far.empty() ? xdma[0]->name : this->_options.far);
    return;
  }

  if (this->_options.far.empty())
    throw std::runtime_error("the peer suite needs --far=<interface of the other 25G card>");
  if (!fs::exists("/sys/class/net/" + this->_options.far))
    throw std::runtime_error("no interface " + this->_options.far);
  if (is_eth_xdma("/sys/class/net/" + this->_options.far))
    throw std::runtime_error(this->_options.far + " is an FPGA port: use nic_hw_pair");

  std::string dut = this->_options.dut;
  if (dut.empty()) {
    for (const std::unique_ptr<Port>& port : xdma)
      shell_status("ip link set dev " + port->name + " up");
    shell_status("ip link set dev " + this->_options.far + " up");
    std::vector<std::string> linked;
    wait_until(std::chrono::milliseconds(5000), [&] {
      linked.clear();
      for (const std::unique_ptr<Port>& port : xdma) {
        if (sys_carrier(port->name)) linked.push_back(port->name);
      }
      return !linked.empty();
    });
    if (linked.size() != 1)
      throw std::runtime_error(std::to_string(linked.size()) +
                               " FPGA ports have carrier: pass --dut=<cabled port>");
    dut = linked[0];
  }

  this->_dut = take(dut);
  if (!xdma.empty()) this->_idle = std::move(xdma[0]);

  this->_far = std::make_unique<Port>();
  this->_far->name = this->_options.far;
  std::error_code ec;
  this->_far->pci =
      fs::read_symlink("/sys/class/net/" + this->_options.far + "/device", ec).filename();
}

void TopologyEnv::build_netns() {
  this->_saved = {save_link(this->_dut->name), save_link(this->_far->name)};

  const std::array<Port*, 2> ports = {this->_dut.get(), this->_far.get()};
  const std::array<const char*, 2> names = {dut_ns, far_ns};
  for (std::size_t i = 0; i < ports.size(); i++) {
    Port& port = *ports[i];
    const std::string conf = "net.ipv6.conf.default.";
    shell(std::string("ip netns add ") + names[i]);
    shell(std::string("ip netns exec ") + names[i] + " sysctl -qw " + conf +
          "keep_addr_on_down=1 " + conf + "accept_ra=0 " + conf + "router_solicitations=0 " + conf +
          "accept_dad=0");
    shell("ip link set dev " + port.name + " netns " + names[i]);
    port.ns = names[i];
    port.ns_fd = Fd(open(("/run/netns/" + port.ns).c_str(), O_RDONLY | O_CLOEXEC));
    if (!port.ns_fd) throw SysError("open netns " + port.ns, errno);
    port.ip4 = i ? "10.77.0.2" : "10.77.0.1";
    port.ip6 = i ? "fd77::2" : "fd77::1";
    port_open(port);
    this->configure(port);
  }
  if (this->_idle) port_open(*this->_idle);

  for (Port* port : this->ports()) {
    if (!wait_carrier(*port))
      throw std::runtime_error("no carrier on " + port->name + ": check the cable");
  }
  this->link_neighbors();

  for (Port* port : this->ports()) this->capture_baseline(*port);

  try {
    this->_bar = std::make_unique<UserBar>(this->_dut->pci);
  } catch (const std::exception& e) {
    this->_bar_error = e.what();
  }

  if (!this->settle())
    throw std::runtime_error(
        "ports have carrier but frames do not pass, so the datapath is likely wedged; "
        "recover with: ip netns del " +
        std::string(dut_ns) + " " + far_ns + "; rmmod eth_xdma; echo 1 > /sys/bus/pci/devices/" +
        this->_dut->pci + "/reset; bazel run //sw/driver:install");
}

void TopologyEnv::configure(Port& port) {
  port_shell(port, "ip link set lo up");
  port_shell(port, "ip link set dev " + port.name + " mtu " + std::to_string(default_mtu) + " up");
}

void TopologyEnv::link_neighbors() {
  const auto add = [](const Port& at, const Port& peer) {
    port_shell(at, "ip addr replace " + at.ip4 + "/24 dev " + at.name);
    port_shell(at, "ip addr replace " + at.ip6 + "/64 dev " + at.name + " nodad");
    const std::string mac = mac_text(port_mac(peer));
    for (const std::string& ip : {peer.ip4, peer.ip6})
      port_shell_status(
          at, "ip neigh replace " + ip + " lladdr " + mac + " dev " + at.name + " nud permanent");
  };
  add(*this->_dut, *this->_far);
  add(*this->_far, *this->_dut);
}

bool TopologyEnv::settle() {
  for (Port* port : this->ports()) {
    if (!wait_carrier(*port)) {
      std::fprintf(stderr, "settle: no carrier on %s\n%s", port->name.c_str(),
                   this->describe().c_str());
      return false;
    }
  }
  for (const Direction dir : {Direction::dut_to_far, Direction::far_to_dut}) {
    const Path path = this->path(dir);
    if (!wait_until(std::chrono::milliseconds(10000),
                    [&] { return frames_through(path, 8) == 8; })) {
      std::fprintf(stderr, "settle: frames %s -> %s not getting through\n%s", path.tx.name.c_str(),
                   path.rx.name.c_str(), this->describe().c_str());
      return false;
    }
  }
  return true;
}

std::string TopologyEnv::describe() {
  std::string text;
  for (Port* port : this->ports()) {
    const LinkState state = link_state(*port);
    const LinkStats& s = state.stats;
    text += "  " + port->name + ": up " + std::to_string(state.up) + " carrier " +
            std::to_string(state.carrier) + " mtu " + std::to_string(state.mtu) + " rx " +
            std::to_string(s.rx_packets) + " tx " + std::to_string(s.tx_packets) + " missed " +
            std::to_string(s.rx_missed_errors) + " rx_err " + std::to_string(s.rx_errors) +
            " rx_drop " + std::to_string(s.rx_dropped) + " tx_drop " + std::to_string(s.tx_dropped);
    if (port->eth_xdma) {
      text += " queues " + std::to_string(get_channels(*port).combined);
      if (this->_bar) {
        std::array<char, 64> regs{};
        std::snprintf(regs.data(), regs.size(), " rss_ctrl 0x%08x tx_chan 0x%08x",
                      this->_bar->read(port->dev_port, nic_reg_rss_ctrl),
                      this->_bar->read(port->dev_port, nic_reg_tx_chan));
        text += regs.data();
        text += " tx_state " + this->_bar->tx_state(port->dev_port);
      }
    }
    text += "\n";
  }
  return text;
}

void TopologyEnv::capture_baseline(Port& port) {
  if (!port.eth_xdma) {
    const std::map<std::string, bool> states = feature_states(port);
    if (states.contains("gro")) port.base.features["gro"] = states.at("gro");
    return;
  }

  port.base.channels = get_channels(port).combined;
  reset_rss(port);
  port.base.rss_key = get_rss(port).key;
  port.base.mac = port_mac(port);
  for (const std::string& feature : driver_features) port.base.features[feature] = true;
}

static void require(int err, const std::string& what) {
  if (err) throw SysError(what, err);
}

void TopologyEnv::restore_port(Port& port) {
  const std::map<std::string, bool> states = feature_states(port);
  for (const auto& [feature, on] : port.base.features) {
    if (states.contains(feature) && states.at(feature) != on) set_feature(port, feature, on);
  }

  const LinkState state = link_state(port);
  if (state.mtu != default_mtu) require(set_mtu(port, default_mtu), "restore mtu " + port.name);

  if (port.eth_xdma) {
    if (get_channels(port).combined != port.base.channels)
      require(set_channels(port, port.base.channels), "restore channels " + port.name);
    if (get_rss(port).key != port.base.rss_key)
      require(set_rss(port, {}, port.base.rss_key), "restore rss key " + port.name);
    if (state.mac != port.base.mac)
      require(set_mac(port, port.base.mac), "restore mac " + port.name);
  }

  if (!link_state(port).up) require(set_up(port, true), "restore up " + port.name);
}

void TopologyEnv::restore() {
  for (Port* port : this->driver_ports()) {
    for (const std::uint32_t location : rule_locations(*port)) del_rule(*port, location);
    require(reset_rss(*port), "reset rss " + port->name);
  }
  for (Port* port : this->driver_ports()) {
    if (get_channels(*port).combined > port->base.channels)
      require(set_channels(*port, port->base.channels), "restore channels " + port->name);
  }
  for (Port* port : this->ports()) this->restore_port(*port);
  for (Port* port : this->ports()) {
    if (!wait_carrier(*port))
      throw std::runtime_error("no carrier on " + port->name + " after restore");
  }
  this->link_neighbors();
}

void TopologyEnv::teardown_netns() {
  this->_bar.reset();
  for (const std::unique_ptr<Port>* port : {&this->_dut, &this->_far, &this->_idle}) {
    if (!*port) continue;
    (*port)->ctl.reset();
    (*port)->rtnl.reset();
    (*port)->ns_fd.reset();
  }
  for (const std::unique_ptr<Port>* port : {&this->_dut, &this->_far}) {
    if (*port && !(*port)->ns.empty())
      shell_status("ip -n " + (*port)->ns + " link set dev " + (*port)->name + " netns 1");
  }
  for (const char* ns : {dut_ns, far_ns}) {
    if (fs::exists(std::string("/run/netns/") + ns))
      shell_status(std::string("ip netns del ") + ns);
  }

  for (const SavedLink& saved : this->_saved) {
    const bool back = wait_until(std::chrono::milliseconds(10000),
                                 [&] { return fs::exists("/sys/class/net/" + saved.name); });
    if (!back) {
      std::fprintf(stderr, "warning: %s did not return to the root netns\n", saved.name.c_str());
      continue;
    }
    shell_status("ip link set dev " + saved.name + " mtu " + std::to_string(saved.mtu));
    for (const std::string& addr : saved.addrs)
      shell_status("ip addr add " + addr + " dev " + saved.name);
    if (saved.up) shell_status("ip link set dev " + saved.name + " up");
  }
  this->_saved.clear();
}

static bool kmsg_flagged(int level, const std::string& msg, const std::vector<std::string>& names) {
  for (const char* marker : {"WARNING:", "BUG:", "Oops", "NETDEV WATCHDOG", "Call Trace",
                             "watchdog:", "hung_task", "DMAR:", "AER:"}) {
    if (msg.find(marker) != std::string::npos) return true;
  }
  if (level > 4) return false;
  for (const char* expected : {"mtu greater than device maximum", "mtu less than device minimum"}) {
    if (msg.find(expected) != std::string::npos) return false;
  }
  if (msg.find("xdma") != std::string::npos) return true;
  return std::ranges::any_of(
      names, [&](const std::string& name) { return msg.find(name) != std::string::npos; });
}

static std::vector<std::string> kmsg_lines(const Fd& kmsg, const std::vector<std::string>& names) {
  std::vector<std::string> lines;
  std::array<char, 8192> buf{};

  for (;;) {
    const ssize_t len = read(kmsg.get(), buf.data(), buf.size());
    if (len < 0 && errno == EPIPE) continue;
    if (len <= 0) break;

    const std::string record(buf.data(), static_cast<std::size_t>(len));
    const std::size_t semi = record.find(';');
    if (semi == std::string::npos) continue;
    const int level = std::stoi(record.substr(0, record.find(','))) & 7;
    const std::string msg = record.substr(semi + 1, record.find('\n', semi) - semi - 1);
    if (kmsg_flagged(level, msg, names)) lines.push_back(msg);
  }
  return lines;
}

void HwTest::SetUp() {
  this->_kmsg = Fd(open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC));
  if (this->_kmsg) lseek(this->_kmsg.get(), 0, SEEK_END);
  for (Port* port : env().ports()) this->_start.emplace_back(port, link_state(*port));
}

void HwTest::TearDown() {
  std::vector<std::pair<Port*, LinkState>> end;
  for (Port* port : env().ports()) end.emplace_back(port, link_state(*port));

  try {
    env().restore();
  } catch (const std::exception& e) {
    ADD_FAILURE() << "restore: " << e.what();
  }

  bool stable = true;
  for (std::size_t i = 0; i < end.size(); i++)
    stable = stable && end[i].second.carrier_changes == this->_start[i].second.carrier_changes;

  for (std::size_t i = 0; i < end.size(); i++) {
    const Port& port = *end[i].first;
    const LinkStats delta = end[i].second.stats - this->_start[i].second.stats;
    if (!port.eth_xdma) continue;
    EXPECT_EQ(delta.tx_errors, 0u) << port.name;
    if (!stable) continue;
    EXPECT_EQ(delta.rx_crc_errors, 0u) << port.name;
    EXPECT_EQ(delta.rx_frame_errors, 0u) << port.name;
    if (!this->_allow_missed) {
      EXPECT_EQ(delta.rx_missed_errors, 0u) << port.name;
    }
  }

  std::vector<std::string> names;
  for (Port* port : env().ports()) names.push_back(port->name);
  if (env().idle()) names.push_back(env().idle()->name);
  if (this->_kmsg) {
    for (const std::string& line : kmsg_lines(this->_kmsg, names))
      ADD_FAILURE() << "kernel: " << line;
  }
}

static bool flag_value(const std::string& arg, const std::string& flag, std::string& value) {
  if (!arg.starts_with(flag)) return false;
  value = arg.substr(flag.size());
  return true;
}

int run_tests(int argc, char** argv, bool pair) {
  testing::InitGoogleTest(&argc, argv);
  Options options;
  std::string min_gbps;

  for (int i = 1; i < argc; i++) {
    const std::string arg = argv[i];
    if (flag_value(arg, "--dut=", options.dut) || flag_value(arg, "--far=", options.far) ||
        flag_value(arg, "--ko=", options.ko) || flag_value(arg, "--min-gbps=", min_gbps))
      continue;
    if (arg == "--allow-stale-module") {
      options.allow_stale = true;
      continue;
    }
    std::fprintf(stderr,
                 "unknown flag %s\nflags: --dut=IF --far=IF --ko=PATH --min-gbps=N "
                 "--allow-stale-module\n",
                 argv[i]);
    return 2;
  }
  if (!min_gbps.empty()) options.min_gbps = std::stod(min_gbps);

  g_env = new TopologyEnv(std::move(options), pair);
  testing::AddGlobalTestEnvironment(g_env);
  return RUN_ALL_TESTS();
}

}  // namespace hwtest
