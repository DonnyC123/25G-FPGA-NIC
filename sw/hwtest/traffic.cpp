#include "traffic.hpp"

#include <arpa/inet.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <future>
#include <sstream>

namespace hwtest {

inline constexpr std::size_t max_frame = 65536;
inline constexpr int socket_buffer = 64 << 20;
inline constexpr std::chrono::seconds stream_stall{150};
inline constexpr std::chrono::milliseconds stop_grace{10000};

static Fd packet_socket(const Port& port, std::uint16_t proto) {
  Fd sock = in_netns(port.ns_fd.get(), [] {
    return Fd(check_error(socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, 0), "packet socket"));
  });

  sockaddr_ll addr{};
  addr.sll_family = AF_PACKET;
  addr.sll_protocol = htons(proto);
  addr.sll_ifindex = port_ifindex(port);
  check_error(bind(sock.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)),
              "bind packet " + port.name);
  return sock;
}

Fd tx_socket(const Port& port) { return packet_socket(port, 0); }

Fd rx_socket(const Port& port, std::uint16_t proto) {
  Fd sock = packet_socket(port, proto);
  const int one = 1;
  setsockopt(sock.get(), SOL_PACKET, PACKET_IGNORE_OUTGOING, &one, sizeof(one));
  setsockopt(sock.get(), SOL_SOCKET, SO_RCVBUFFORCE, &socket_buffer, sizeof(socket_buffer));
  return sock;
}

Fd membership(const Port& port, int type, const MacAddr& addr) {
  Fd sock = packet_socket(port, 0);
  packet_mreq mreq{};
  mreq.mr_ifindex = port_ifindex(port);
  mreq.mr_type = static_cast<unsigned short>(type);
  mreq.mr_alen = type == PACKET_MR_MULTICAST ? static_cast<unsigned short>(addr.size()) : 0;
  std::ranges::copy(addr, mreq.mr_address);
  check_error(setsockopt(sock.get(), SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mreq, sizeof(mreq)),
              "PACKET_ADD_MEMBERSHIP " + port.name);
  return sock;
}

void send_frame(const Fd& sock, std::span<const std::uint8_t> frame) {
  for (int tries = 0;; tries++) {
    if (send(sock.get(), frame.data(), frame.size(), 0) >= 0) return;
    if ((errno != ENOBUFS && errno != EAGAIN) || tries > 100000)
      throw SysError("send frame", errno);
    std::this_thread::sleep_for(std::chrono::microseconds(50));
  }
}

static std::optional<Bytes> recv_ready(const Fd& sock, Bytes& buf) {
  for (;;) {
    sockaddr_ll from{};
    socklen_t from_len = sizeof(from);
    const ssize_t len = recvfrom(sock.get(), buf.data(), buf.size(), MSG_DONTWAIT,
                                 reinterpret_cast<sockaddr*>(&from), &from_len);
    if (len < 0) return std::nullopt;
    if (from.sll_pkttype != PACKET_OUTGOING) return Bytes(buf.begin(), buf.begin() + len);
  }
}

std::optional<Bytes> recv_frame(const Fd& sock, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  Bytes buf(max_frame);

  for (;;) {
    std::optional<Bytes> frame = recv_ready(sock, buf);
    if (frame) return frame;

    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (left.count() <= 0) return std::nullopt;
    pollfd pfd{.fd = sock.get(), .events = POLLIN, .revents = 0};
    poll(&pfd, 1, static_cast<int>(left.count()));
  }
}

std::uint64_t socket_drops(const Fd& sock) {
  tpacket_stats stats{};
  socklen_t len = sizeof(stats);
  check_error(getsockopt(sock.get(), SOL_PACKET, PACKET_STATISTICS, &stats, &len),
              "PACKET_STATISTICS");
  return stats.tp_drops;
}

std::vector<std::uint32_t> drain_seqs(const Fd& sock, std::chrono::milliseconds quiet) {
  std::vector<std::uint32_t> seqs;
  while (std::optional<Bytes> frame = recv_frame(sock, quiet)) {
    const std::optional<std::uint32_t> seq = test_frame_seq(*frame);
    if (seq) seqs.push_back(*seq);
  }
  return seqs;
}

std::vector<Bytes> transfer_frames(const Path& path, const std::vector<Bytes>& frames,
                                   std::chrono::milliseconds timeout) {
  const Fd rx = rx_socket(path.rx, test_ether_type);
  const Fd tx = tx_socket(path.tx);

  std::future<std::vector<Bytes>> received = std::async(std::launch::async, [&] {
    std::vector<Bytes> got;
    while (got.size() < frames.size()) {
      std::optional<Bytes> frame = recv_frame(rx, timeout);
      if (!frame) break;
      got.push_back(std::move(*frame));
    }
    return got;
  });

  for (const Bytes& frame : frames) send_frame(tx, frame);
  return received.get();
}

MacAddr port_mac(const Port& port) { return link_state(port).mac; }

std::size_t frames_through(const Path& path, std::size_t count, std::size_t len) {
  const MacAddr dst = port_mac(path.rx);
  const MacAddr src = port_mac(path.tx);
  std::vector<Bytes> frames;

  for (std::uint32_t seq = 0; seq < count; seq++) frames.push_back(test_frame(dst, src, len, seq));

  std::size_t intact = 0;
  for (const Bytes& got : transfer_frames(path, frames)) {
    const std::optional<std::uint32_t> seq = test_frame_seq(got);
    if (seq && *seq < count && got == frames[*seq]) intact++;
  }
  return intact;
}

static socklen_t sock_addr(const std::string& ip, std::uint16_t port, sockaddr_storage& addr) {
  addr = {};
  if (ip.find(':') == std::string::npos) {
    sockaddr_in* in = reinterpret_cast<sockaddr_in*>(&addr);
    in->sin_family = AF_INET;
    in->sin_port = htons(port);
    inet_pton(AF_INET, ip.c_str(), &in->sin_addr);
    return sizeof(sockaddr_in);
  }

  sockaddr_in6* in6 = reinterpret_cast<sockaddr_in6*>(&addr);
  in6->sin6_family = AF_INET6;
  in6->sin6_port = htons(port);
  inet_pton(AF_INET6, ip.c_str(), &in6->sin6_addr);
  return sizeof(sockaddr_in6);
}

static Fd inet_socket(const Port& port, bool ip_v6, int type) {
  return in_netns(port.ns_fd.get(), [ip_v6, type] {
    return Fd(check_error(socket(ip_v6 ? AF_INET6 : AF_INET, type | SOCK_CLOEXEC, 0), "socket"));
  });
}

static void bind_to(const Fd& sock, const std::string& ip, std::uint16_t port) {
  sockaddr_storage addr{};
  const socklen_t len = sock_addr(ip, port, addr);
  check_error(bind(sock.get(), reinterpret_cast<const sockaddr*>(&addr), len), "bind " + ip);
}

std::uint16_t local_port(const Fd& sock) {
  sockaddr_storage addr{};
  socklen_t len = sizeof(addr);
  check_error(getsockname(sock.get(), reinterpret_cast<sockaddr*>(&addr), &len), "getsockname");
  if (addr.ss_family == AF_INET6)
    return ntohs(reinterpret_cast<const sockaddr_in6*>(&addr)->sin6_port);
  return ntohs(reinterpret_cast<const sockaddr_in*>(&addr)->sin_port);
}

Fd udp_socket(const Port& port, bool ip_v6, std::uint16_t local_port) {
  Fd sock = inet_socket(port, ip_v6, SOCK_DGRAM);
  setsockopt(sock.get(), SOL_SOCKET, SO_RCVBUFFORCE, &socket_buffer, sizeof(socket_buffer));
  bind_to(sock, ip_v6 ? port.ip6 : port.ip4, local_port);
  return sock;
}

void udp_send(const Fd& sock, const Port& to, bool ip_v6, std::uint16_t to_port,
              std::span<const std::uint8_t> payload) {
  sockaddr_storage addr{};
  const socklen_t len = sock_addr(ip_v6 ? to.ip6 : to.ip4, to_port, addr);
  check_error(sendto(sock.get(), payload.data(), payload.size(), 0,
                     reinterpret_cast<const sockaddr*>(&addr), len),
              "udp send");
}

std::optional<Bytes> udp_recv(const Fd& sock, std::chrono::milliseconds timeout) {
  pollfd pfd{.fd = sock.get(), .events = POLLIN, .revents = 0};
  if (poll(&pfd, 1, static_cast<int>(timeout.count())) <= 0) return std::nullopt;

  Bytes buf(max_frame);
  const ssize_t len = recv(sock.get(), buf.data(), buf.size(), MSG_DONTWAIT);
  if (len < 0) return std::nullopt;
  buf.resize(static_cast<std::size_t>(len));
  return buf;
}

static void set_timeout(const Fd& sock, int opt, std::chrono::seconds time) {
  const timeval tv{.tv_sec = time.count(), .tv_usec = 0};
  check_error(setsockopt(sock.get(), SOL_SOCKET, opt, &tv, sizeof(tv)), "socket timeout");
}

struct BackgroundStream::Conn {
  Fd tx;
  Fd rx;
  std::thread sender;
  std::thread receiver;
  std::atomic<std::uint64_t> sent = 0;
  std::atomic<std::uint64_t> received = 0;
  std::atomic<bool> tx_done = false;
  std::atomic<bool> rx_done = false;
  bool intact = true;
  std::string tx_error;
  std::string rx_error;
};

BackgroundStream::BackgroundStream(const Port& from, const Port& to, StreamOptions options)
    : _from(from), _options(options) {
  const std::string& to_ip = options.ip_v6 ? to.ip6 : to.ip4;
  const Fd listener = inet_socket(to, options.ip_v6, SOCK_STREAM);
  const int one = 1;
  setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  bind_to(listener, to_ip, 0);
  check_error(listen(listener.get(), options.streams), "listen");

  sockaddr_storage addr{};
  const socklen_t addr_len = sock_addr(to_ip, local_port(listener), addr);
  this->_retrans_start = snmp(from)["Tcp.RetransSegs"];

  for (int i = 0; i < options.streams; i++) {
    std::unique_ptr<Conn> conn = std::make_unique<Conn>();
    conn->tx = inet_socket(from, options.ip_v6, SOCK_STREAM);
    if (options.mss)
      check_error(
          setsockopt(conn->tx.get(), IPPROTO_TCP, TCP_MAXSEG, &options.mss, sizeof(options.mss)),
          "TCP_MAXSEG");
    set_timeout(conn->tx, SO_SNDTIMEO, stream_stall);
    check_error(connect(conn->tx.get(), reinterpret_cast<const sockaddr*>(&addr), addr_len),
                "connect " + to_ip);
    conn->rx = Fd(check_error(accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC), "accept"));
    set_timeout(conn->rx, SO_RCVTIMEO, stream_stall);
    this->_conns.push_back(std::move(conn));
  }

  this->_start = std::chrono::steady_clock::now();
  for (std::unique_ptr<Conn>& conn : this->_conns) {
    Conn* c = conn.get();

    c->sender = std::thread([this, c] {
      const std::size_t len = std::min(this->_options.write_size, pattern_chunk);
      std::uint64_t off = 0;
      while (!this->_stop) {
        const ssize_t n = send(c->tx.get(), pattern_at(off), len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
          c->tx_error = std::string("send: ") + std::strerror(errno);
          break;
        }
        off += static_cast<std::uint64_t>(n);
        c->sent = off;
      }
      shutdown(c->tx.get(), SHUT_WR);
      c->tx_done = true;
    });

    c->receiver = std::thread([this, c] {
      if (this->_options.rx_cpu >= 0) {
        try {
          pin_thread(this->_options.rx_cpu);
        } catch (const std::exception& e) {
          c->rx_error = e.what();
        }
      }

      Bytes buf(pattern_chunk);
      std::uint64_t off = 0;
      for (;;) {
        const ssize_t n = recv(c->rx.get(), buf.data(), buf.size(), 0);
        if (n == 0) break;
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
          c->rx_error = std::string("recv: ") + std::strerror(errno);
          break;
        }
        if (c->intact && std::memcmp(buf.data(), pattern_at(off), static_cast<std::size_t>(n)))
          c->intact = false;
        off += static_cast<std::uint64_t>(n);
        c->received = off;
      }
      c->rx_done = true;
    });
  }
}

BackgroundStream::~BackgroundStream() {
  try {
    this->stop();
  } catch (...) {
  }
}

std::uint64_t BackgroundStream::bytes() const {
  std::uint64_t total = 0;
  for (const std::unique_ptr<Conn>& conn : this->_conns) total += conn->received;
  return total;
}

std::vector<std::string> BackgroundStream::sender_state() const {
  std::vector<std::string> states;
  for (const std::unique_ptr<Conn>& conn : this->_conns) {
    tcp_info info{};
    socklen_t len = sizeof(info);
    if (getsockopt(conn->tx.get(), IPPROTO_TCP, TCP_INFO, &info, &len) < 0) {
      states.push_back(std::string("TCP_INFO: ") + std::strerror(errno));
      continue;
    }
    states.push_back(
        "state " + std::to_string(info.tcpi_state) + " rto " +
        std::to_string(info.tcpi_rto / 1000) + " ms backoff " + std::to_string(info.tcpi_backoff) +
        " retransmits " + std::to_string(info.tcpi_retransmits) + " total_retrans " +
        std::to_string(info.tcpi_total_retrans) + " unacked " + std::to_string(info.tcpi_unacked) +
        " last_ack " + std::to_string(info.tcpi_last_ack_recv) + " ms ago");
  }
  return states;
}

std::vector<std::uint64_t> BackgroundStream::conn_bytes() const {
  std::vector<std::uint64_t> bytes;
  for (const std::unique_ptr<Conn>& conn : this->_conns) bytes.push_back(conn->received);
  return bytes;
}

StreamResult BackgroundStream::stop() {
  StreamResult result;
  if (this->_stopped) return result;
  this->_stopped = true;

  result.bytes = this->bytes();
  result.seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - this->_start).count();
  this->_stop = true;

  std::vector<std::string> forced(this->_conns.size());
  const auto all_done = [&](std::atomic<bool> Conn::* done) {
    return std::ranges::all_of(this->_conns, [&](const auto& conn) { return ((*conn).*done).load(); });
  };
  wait_until(stop_grace, [&] { return all_done(&Conn::tx_done); });
  for (std::size_t i = 0; i < this->_conns.size(); i++) {
    if (this->_conns[i]->tx_done) continue;
    shutdown(this->_conns[i]->tx.get(), SHUT_RDWR);
    forced[i] = "sender still blocked at stop";
  }
  for (std::unique_ptr<Conn>& conn : this->_conns) conn->sender.join();

  wait_until(stop_grace, [&] { return all_done(&Conn::rx_done); });
  for (std::size_t i = 0; i < this->_conns.size(); i++) {
    if (this->_conns[i]->rx_done) continue;
    shutdown(this->_conns[i]->rx.get(), SHUT_RDWR);
    forced[i] += forced[i].empty() ? "" : "; ";
    forced[i] += "receiver got no FIN within " + std::to_string(stop_grace.count()) + " ms";
  }

  for (std::size_t i = 0; i < this->_conns.size(); i++) {
    std::unique_ptr<Conn>& conn = this->_conns[i];
    conn->receiver.join();
    if (!forced[i].empty()) conn->rx_error += (conn->rx_error.empty() ? "" : "; ") + forced[i];
    result.total_bytes += conn->received;
    result.intact = result.intact && conn->intact && conn->received == conn->sent;
    for (const std::string& error : {conn->tx_error, conn->rx_error}) {
      if (error.empty()) continue;
      result.ok = false;
      result.error += (result.error.empty() ? "" : "; ") + error;
    }
  }
  result.retrans = snmp(this->_from)["Tcp.RetransSegs"] - this->_retrans_start;
  return result;
}

StreamResult stream(const Port& from, const Port& to, const StreamOptions& options) {
  BackgroundStream background(from, to, options);
  std::this_thread::sleep_for(options.duration);
  return background.stop();
}

QueueTap::QueueTap(const Port& port, std::uint32_t queues) {
  static std::atomic<int> next_group = 0;
  const int group = (getpid() + next_group++) & 0xFFFF;
  const int arg = group | PACKET_FANOUT_QM << 16;

  for (std::uint32_t q = 0; q < queues; q++) {
    Fd sock = rx_socket(port, ETH_P_ALL);
    check_error(setsockopt(sock.get(), SOL_PACKET, PACKET_FANOUT, &arg, sizeof(arg)),
                "PACKET_FANOUT");
    this->_socks.push_back(std::move(sock));
  }
}

std::vector<Tapped> QueueTap::collect(const FrameMatch& match, std::size_t count,
                                      std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  const std::size_t n = this->_socks.size();
  std::vector<pollfd> fds;
  std::vector<Tapped> tapped;
  Bytes buf(max_frame);

  for (const Fd& sock : this->_socks)
    fds.push_back(pollfd{.fd = sock.get(), .events = POLLIN, .revents = 0});

  while (tapped.size() < count) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (left.count() <= 0) break;
    poll(fds.data(), fds.size(), static_cast<int>(left.count()));

    for (std::size_t i = 0; i < n; i++) {
      while (std::optional<Bytes> frame = recv_ready(this->_socks[i], buf)) {
        if (match(*frame))
          tapped.push_back(Tapped{
              .queue = static_cast<std::uint32_t>((i + n - 1) % n),
              .frame = std::move(*frame),
          });
      }
    }
  }
  return tapped;
}

Capture::Capture(const Port& port, FrameMatch match, std::size_t keep)
    : _sock(rx_socket(port, ETH_P_ALL)), _match(std::move(match)), _keep(keep) {
  this->_thread = std::thread([this] {
    Bytes buf(max_frame);
    pollfd pfd{.fd = this->_sock.get(), .events = POLLIN, .revents = 0};

    while (!this->_stop) {
      if (poll(&pfd, 1, 50) <= 0) continue;
      while (std::optional<Bytes> frame = recv_ready(this->_sock, buf)) {
        if (!this->_match(*frame)) continue;
        this->_seen++;
        if (this->_frames.size() < this->_keep) this->_frames.push_back(std::move(*frame));
      }
    }
  });
}

Capture::~Capture() {
  this->_stop = true;
  if (this->_thread.joinable()) this->_thread.join();
}

std::vector<Bytes> Capture::stop() {
  this->_stop = true;
  if (this->_thread.joinable()) this->_thread.join();
  return std::move(this->_frames);
}

PktgenResult pktgen(const Port& tx, const MacAddr& dst_mac, std::size_t frame_len,
                    std::uint64_t count) {
  shell("modprobe pktgen");
  const std::string dir = "/proc/net/pktgen/";
  const std::string thread = dir + "kpktgend_0";
  const std::string dev = dir + tx.name;
  std::ostringstream script;

  script << "set -e; echo rem_device_all > " << thread << "; echo add_device " << tx.name << " > "
         << thread << "; echo count " << count << " > " << dev << "; echo clone_skb 0 > " << dev
         << "; echo pkt_size " << frame_len << " > " << dev << "; echo delay 0 > " << dev
         << "; echo dst 10.77.0.250 > " << dev << "; echo dst_mac " << mac_text(dst_mac) << " > "
         << dev << "; echo start > " << dir << "pgctrl; cat " << dev << "; echo rem_device_all > "
         << thread;
  const std::vector<std::string> out = words(port_shell(tx, "sh -c '" + script.str() + "'"));

  PktgenResult result;
  for (std::size_t i = 0; i + 1 < out.size(); i++) {
    if (out[i] == "pkts-sofar:")
      result.sent = std::stoull(out[i + 1]);
    else if (out[i] == "errors:" && !result.errors)
      result.errors = std::stoull(out[i + 1]);
    else if (out[i] == "OK:")
      result.seconds = static_cast<double>(std::stoull(out[i + 1])) / 1e6;
  }
  return result;
}

}  // namespace hwtest
