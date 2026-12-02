#pragma once

#include <sched.h>

#include <cerrno>
#include <chrono>
#include <functional>
#include <future>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace hwtest {

class SysError : public std::runtime_error {
 public:
  SysError(const std::string& what, int err);
  int err() const { return this->_err; }

 private:
  int _err;
};

template <typename T>
T check_error(T rv, const std::string& what) {
  if (rv < 0) throw SysError(what, errno);
  return rv;
}

class Fd {
 public:
  Fd() = default;
  explicit Fd(int fd) : _fd(fd) {}
  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;
  Fd(Fd&& other) noexcept : _fd(std::exchange(other._fd, -1)) {}
  Fd& operator=(Fd&& other) noexcept;
  ~Fd() { this->reset(); }

  int get() const { return this->_fd; }
  explicit operator bool() const { return this->_fd >= 0; }
  void reset();

 private:
  int _fd = -1;
};

class Defer {
 public:
  explicit Defer(std::function<void()> fn) : _fn(std::move(fn)) {}
  Defer(const Defer&) = delete;
  Defer& operator=(const Defer&) = delete;
  ~Defer() {
    if (this->_fn) this->_fn();
  }

 private:
  std::function<void()> _fn;
};

template <typename Fn>
std::invoke_result_t<Fn> in_netns(int ns_fd, Fn&& fn) {
  using Result = std::invoke_result_t<Fn>;
  if (ns_fd < 0) return fn();

  std::packaged_task<Result()> task([ns_fd, &fn] {
    check_error(setns(ns_fd, CLONE_NEWNET), "setns");
    return fn();
  });
  std::future<Result> result = task.get_future();
  std::thread(std::move(task)).join();
  return result.get();
}

struct ShellResult {
  int status = 0;
  std::string out;
};

ShellResult shell_status(const std::string& cmd);
std::string shell(const std::string& cmd);
std::string read_file(const std::string& path);
std::optional<std::string> try_read_file(const std::string& path);
void write_file(const std::string& path, const std::string& text);
std::string trim(std::string_view text);
std::vector<std::string> split(std::string_view text, char sep);
std::vector<std::string> words(std::string_view text);
bool wait_until(std::chrono::milliseconds timeout, const std::function<bool()>& cond);
void sleep_for(std::chrono::milliseconds time);
void pin_thread(int cpu);

}  // namespace hwtest
