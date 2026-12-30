#pragma once
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <utility>

#include "runtime.hpp"
namespace sj::tasks {
[[noreturn]] void fail(Text message);
struct FD {
  int fd = -1;
  FD() = default;
  FD(const FD&) = delete;
  FD& operator=(const FD&) = delete;
  explicit FD(int f) : fd(f) {}
  ~FD() { close_now(); }
  void close_now() {
    if (fd >= 0) ::close(std::exchange(fd, -1));
  }
  void setup() const {
    if (fd < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(fd, F_SETFL, O_NONBLOCK) < 0)
      fail("cannot configure nonblocking file descriptor");
  }
};
inline int millis(Clock::time_point wake) {
  if (wake == Clock::time_point::max()) return -1;
  auto ms =
      std::chrono::ceil<std::chrono::milliseconds>(wake - Clock::now()).count();
  return int(std::clamp<int64_t>(ms, 0, INT32_MAX));
}
struct Listener {
  FD file;
  short watch = 0;
  size_t next = 0;
  uint64_t generation = 0;
};

struct Network {
  Value call(Runtime& vm, Text name, Args args, bool current);

 private:
  struct Event {
    int id;
    uint64_t generation;
  };
  std::vector<std::unique_ptr<Listener>> sockets;
  std::vector<Event> events;
  std::vector<pollfd> poll_buffer;
  std::vector<Event> poll_ids;
  // Shared only during a synchronous recv and copy. A suspended
  // reader never retains a pointer into this scratch space.
  std::unique_ptr<char[]> scratch;
  size_t capacity = 0;
  size_t free_head = 0;
};
}  // namespace sj::tasks
