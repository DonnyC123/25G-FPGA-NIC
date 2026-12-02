#include "sys.hpp"

#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

namespace hwtest {

SysError::SysError(const std::string& what, int err)
    : std::runtime_error(what + ": " + std::strerror(err)), _err(err) {}

Fd& Fd::operator=(Fd&& other) noexcept {
  if (this != &other) {
    this->reset();
    this->_fd = std::exchange(other._fd, -1);
  }
  return *this;
}

void Fd::reset() {
  if (this->_fd >= 0) close(this->_fd);
  this->_fd = -1;
}

ShellResult shell_status(const std::string& cmd) {
  FILE* pipe = popen((cmd + " 2>&1").c_str(), "r");
  if (!pipe) throw SysError("popen " + cmd, errno);

  ShellResult result;
  std::array<char, 4096> buf{};
  std::size_t n = 0;
  while ((n = std::fread(buf.data(), 1, buf.size(), pipe)) > 0) result.out.append(buf.data(), n);

  const int status = pclose(pipe);
  result.status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return result;
}

std::string shell(const std::string& cmd) {
  ShellResult result = shell_status(cmd);
  if (result.status)
    throw std::runtime_error(cmd + " exited " + std::to_string(result.status) + ": " + result.out);
  return result.out;
}

std::optional<std::string> try_read_file(const std::string& path) {
  std::ifstream file(path);
  if (!file) return std::nullopt;

  std::ostringstream text;
  text << file.rdbuf();
  if (file.bad()) return std::nullopt;
  return text.str();
}

std::string read_file(const std::string& path) {
  std::optional<std::string> text = try_read_file(path);
  if (!text) throw SysError("read " + path, errno);
  return *text;
}

void write_file(const std::string& path, const std::string& text) {
  std::ofstream file(path);
  file << text;
  file.close();
  if (!file) throw SysError("write " + path, errno);
}

std::string trim(std::string_view text) {
  const std::size_t begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string_view::npos) return "";
  const std::size_t end = text.find_last_not_of(" \t\r\n");
  return std::string(text.substr(begin, end - begin + 1));
}

std::vector<std::string> split(std::string_view text, char sep) {
  std::vector<std::string> parts;
  std::size_t begin = 0;

  for (std::size_t end; (end = text.find(sep, begin)) != std::string_view::npos; begin = end + 1)
    parts.emplace_back(text.substr(begin, end - begin));
  parts.emplace_back(text.substr(begin));
  return parts;
}

std::vector<std::string> words(std::string_view text) {
  std::vector<std::string> parts;
  std::istringstream stream{std::string(text)};

  for (std::string word; stream >> word;) parts.push_back(word);
  return parts;
}

bool wait_until(std::chrono::milliseconds timeout, const std::function<bool()>& cond) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;

  while (!cond()) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return true;
}

void sleep_for(std::chrono::milliseconds time) { std::this_thread::sleep_for(time); }

void pin_thread(int cpu) {
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  const int rv = pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
  if (rv) throw SysError("pin to cpu " + std::to_string(cpu), rv);
}

}  // namespace hwtest
