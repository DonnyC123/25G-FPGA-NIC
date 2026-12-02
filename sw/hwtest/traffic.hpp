#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "link.hpp"

namespace hwtest {

struct Path {
  const Port& tx;
  const Port& rx;
};

using FrameMatch = std::function<bool(std::span<const std::uint8_t>)>;

Fd tx_socket(const Port& port);
Fd rx_socket(const Port& port, std::uint16_t proto);
Fd membership(const Port& port, int type, const MacAddr& addr = {});
void send_frame(const Fd& sock, std::span<const std::uint8_t> frame);
std::optional<Bytes> recv_frame(const Fd& sock, std::chrono::milliseconds timeout);
std::uint64_t socket_drops(const Fd& sock);
std::vector<std::uint32_t> drain_seqs(
    const Fd& sock, std::chrono::milliseconds quiet = std::chrono::milliseconds(500));

std::vector<Bytes> transfer_frames(
    const Path& path, const std::vector<Bytes>& frames,
    std::chrono::milliseconds timeout = std::chrono::milliseconds(2000));
std::size_t frames_through(const Path& path, std::size_t count = 32, std::size_t len = 512);
MacAddr port_mac(const Port& port);

Fd udp_socket(const Port& port, bool ip_v6, std::uint16_t local_port = 0);
std::uint16_t local_port(const Fd& sock);
void udp_send(const Fd& sock, const Port& to, bool ip_v6, std::uint16_t to_port,
              std::span<const std::uint8_t> payload);
std::optional<Bytes> udp_recv(const Fd& sock, std::chrono::milliseconds timeout);

struct StreamOptions {
  std::chrono::milliseconds duration{3000};
  int streams = 1;
  bool ip_v6 = false;
  int mss = 0;
  int rx_cpu = -1;
  std::size_t write_size = std::size_t{64} << 10;
};

struct StreamResult {
  std::uint64_t bytes = 0;
  std::uint64_t total_bytes = 0;
  double seconds = 0;
  bool intact = true;
  bool ok = true;
  std::string error;
  std::uint64_t retrans = 0;

  double gbps() const { return seconds > 0 ? static_cast<double>(bytes) * 8 / seconds / 1e9 : 0; }
};

class BackgroundStream {
 public:
  BackgroundStream(const Port& from, const Port& to, StreamOptions options);
  BackgroundStream(const BackgroundStream&) = delete;
  BackgroundStream& operator=(const BackgroundStream&) = delete;
  ~BackgroundStream();

  std::uint64_t bytes() const;
  std::vector<std::uint64_t> conn_bytes() const;
  std::vector<std::string> sender_state() const;
  StreamResult stop();

 private:
  struct Conn;

  const Port& _from;
  StreamOptions _options;
  std::vector<std::unique_ptr<Conn>> _conns;
  std::chrono::steady_clock::time_point _start;
  std::uint64_t _retrans_start = 0;
  std::atomic<bool> _stop = false;
  bool _stopped = false;
};

StreamResult stream(const Port& from, const Port& to, const StreamOptions& options);

struct Tapped {
  std::uint32_t queue = 0;
  Bytes frame;
};

class QueueTap {
 public:
  QueueTap(const Port& port, std::uint32_t queues);
  std::vector<Tapped> collect(const FrameMatch& match, std::size_t count,
                              std::chrono::milliseconds timeout);

 private:
  std::vector<Fd> _socks;
};

class Capture {
 public:
  Capture(const Port& port, FrameMatch match, std::size_t keep = 4096);
  Capture(const Capture&) = delete;
  Capture& operator=(const Capture&) = delete;
  ~Capture();

  std::vector<Bytes> stop();
  std::size_t seen() const { return this->_seen; }

 private:
  Fd _sock;
  FrameMatch _match;
  std::size_t _keep;
  std::vector<Bytes> _frames;
  std::atomic<std::size_t> _seen = 0;
  std::atomic<bool> _stop = false;
  std::thread _thread;
};

struct PktgenResult {
  std::uint64_t sent = 0;
  std::uint64_t errors = 0;
  double seconds = 0;
};

PktgenResult pktgen(const Port& tx, const MacAddr& dst_mac, std::size_t frame_len,
                    std::uint64_t count);

}  // namespace hwtest
