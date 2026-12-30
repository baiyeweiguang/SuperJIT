#include "net.hpp"

#include <netinet/in.h>
#include <sys/socket.h>

#include <cerrno>
namespace sj::tasks {
Value Network::call(Runtime& vm, Text n, Args a, bool current) {
  auto& h = vm.h;
  vm.authorize("net");
  auto store = [&](int fd) -> Value {
    if (fd < 0) return {};
    FD owned(fd);
#ifdef SO_NOSIGPIPE
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
    // Handles are request-local slot numbers. Bound simultaneously open
    // handles, not the number of connections over the life of a service.
    size_t id = free_head;
    if (id) {
      free_head = sockets[id - 1]->next;
    } else {
      if (sockets.size() >= 1024) fail("socket handle limit");
      sockets.push_back(std::make_unique<Listener>());
      id = sockets.size();
    }
    auto& slot = *sockets[id - 1];
    slot.watch = 0;
    ++slot.generation;
    slot.file.fd = std::exchange(owned.fd, -1);
    return h.integer(id);
  };
  auto wait_fd = [&](int fd, short events) {
    pollfd p{fd, events, 0};
    for (;;) {
      vm.tick();
      int rc = vm.cooperative_poll(&p, 1, millis(vm.opt.deadline));
      if (rc < 0 && errno == EINTR) continue;
      if (rc < 0 || (p.revents & POLLNVAL)) fail("invalid socket");
      if (rc) return;
    }
  };
  if (n == "tcp_listen" || n == "tcp_connect") {
    auto port = h.as_uint(a[0]);
    if (port > 65535) fail("invalid loopback port");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(uint16_t(port));
#if defined(__linux__)
    FD fd(socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (fd.fd < 0) return {};
#else
    FD fd(socket(AF_INET, SOCK_STREAM, 0));
    if (fd.fd < 0) return {};
    fd.setup();
#endif
    auto* sa = reinterpret_cast<const sockaddr*>(&addr);
    if (n == "tcp_listen") {
      int yes = 1;
      setsockopt(fd.fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
      if (bind(fd.fd, sa, sizeof(addr)) || listen(fd.fd, SOMAXCONN)) return {};
    } else if (connect(fd.fd, sa, sizeof(addr)) < 0) {
      if (errno != EINPROGRESS) return {};
      // Event loops must be able to accept while connections are pending.
      // Fibers can suspend here and present a connected socket on resume.
      if (!current) return store(std::exchange(fd.fd, -1));
      wait_fd(fd.fd, POLLOUT);
      int err = 0;
      socklen_t len = sizeof(err);
      if (getsockopt(fd.fd, SOL_SOCKET, SO_ERROR, &err, &len) || err) return {};
    }
    return store(std::exchange(fd.fd, -1));
  }
  if (n == "net_wait") {
    // Keep active fds local across a cooperative suspension. Other
    // waiters can borrow only buffers returned by a completed poll.
    std::vector<pollfd> descriptors;
    std::vector<Event> ids;
    descriptors.swap(poll_buffer);
    ids.swap(poll_ids);
    descriptors.clear();
    ids.clear();
    for (size_t k = 0; k < sockets.size(); k++) {
      auto& watched = *sockets[k];
      if (watched.file.fd < 0 || !watched.watch) continue;
      descriptors.push_back({watched.file.fd, watched.watch, 0});
      ids.push_back({int(k) + 1, watched.generation});
    }
    auto ms = std::clamp<int64_t>(h.as_int(a[0]), 0, INT32_MAX);
    auto stop =
        std::min(Clock::now() + std::chrono::milliseconds(ms), vm.opt.deadline);
    int rc;
    do {
      vm.tick();
      rc = vm.cooperative_poll(descriptors.data(), descriptors.size(),
                               millis(stop));
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) fail("network poll failed");
    events.clear();
    for (size_t k = 0; k < ids.size(); k++) {
      auto& d = descriptors[k];
      const auto& slot = *sockets[ids[k].id - 1];
      if (!d.revents || slot.file.fd != d.fd ||
          slot.generation != ids[k].generation)
        continue;
      int mask = ((d.revents & (POLLIN | POLLHUP | POLLERR)) ? 1 : 0) |
                 ((d.revents & POLLOUT) ? 2 : 0);
      events.push_back({(ids[k].id << 2) | mask, ids[k].generation});
    }
    descriptors.swap(poll_buffer);
    ids.swap(poll_ids);
    return h.integer(events.size());
  }
  if (n == "net_ready") {
    auto idx = h.as_int(a[0]);
    if (idx < 0 || size_t(idx) >= events.size()) return h.integer(-1);
    const auto& event = events[idx];
    const auto& slot = *sockets[(event.id >> 2) - 1];
    return h.integer(slot.generation == event.generation && slot.file.fd >= 0
                         ? event.id
                         : -1);
  }
  auto i = h.as_uint(a[0]) - 1;
  if (i >= sockets.size()) fail("foreign socket");
  auto& listener = *sockets[i];
  int fd = listener.file.fd;
  auto generation = listener.generation;
  if (fd < 0) fail("socket already closed");
  if (n == "net_watch") {
    auto mask = h.as_uint(a[1]);
    if (mask > 3) fail("invalid event mask");
    listener.watch =
        short(((mask & 1) ? POLLIN : 0) | ((mask & 2) ? POLLOUT : 0));
    return {};
  }
  if (n == "sock_error") {
    int error = 0;
    socklen_t size = sizeof(error);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0) error = errno;
    return h.integer(error);
  }
  if (n == "sock_close") {
    listener.file.close_now();
    listener.next = free_head;
    free_head = i + 1;
    vm.socket_closed(fd);
    return {};
  }
  if (n == "sock_port") {
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len))
      fail("cannot inspect socket");
    return h.integer(ntohs(addr.sin_port));
  }
  auto block = [&](short events) {
    if (errno == EINTR) return;
    if (errno != EAGAIN && errno != EWOULDBLOCK)
      fail("socket operation failed");
    wait_fd(fd, events);
    if (listener.file.fd != fd || listener.generation != generation)
      fail("socket closed during wait");
  };
  if (n == "sock_accept") {
    for (;;) {
#if defined(__linux__)
      int client = accept4(fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (client >= 0) return store(client);
#else
      FD client(accept(fd, nullptr, nullptr));
      if (client.fd >= 0) {
        client.setup();
        return store(std::exchange(client.fd, -1));
      }
#endif
      if (!current && (errno == EAGAIN || errno == EWOULDBLOCK)) return {};
      block(POLLIN);
    }
  }
  if (n == "sock_read") {
    auto limit = a.size() == 2 ? h.as_uint(a[1])
                               : std::min<size_t>(65536, vm.opt.max_output);
    if (limit > vm.opt.max_output) fail("read size exceeds output limit");
    std::unique_ptr<char[]> large;
    if (limit > 65536) {
      large = std::make_unique_for_overwrite<char[]>(limit);
    } else if (!scratch || limit > capacity) {
      scratch = std::make_unique_for_overwrite<char[]>(limit);
      capacity = limit;
    }
    for (;;) {
      auto* buf = large ? large.get() : scratch.get();
      auto r = recv(fd, buf, limit, 0);
      if (r >= 0) return h.string(Text(buf, size_t(r)));
      if (!current && (errno == EAGAIN || errno == EWOULDBLOCK)) return {};
      block(POLLIN);
    }
  }
  auto bytes = h.as_string(a[1]);
  auto len = bytes.size();
  while (!bytes.empty()) {
    vm.effect("sock_write", "loopback", "started");
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    auto r = send(fd, bytes.data(), bytes.size(), flags);
    int saved = errno;
    vm.effect("sock_write", "loopback", r > 0 ? "completed" : "unknown");
    if (!current && r < 0 && (saved == EAGAIN || saved == EWOULDBLOCK))
      return {};
    if (r < 0) {
      errno = saved;
      block(POLLOUT);
    } else if (!r)
      fail("socket closed during write");
    else
      return h.integer(r);
  }
  return h.integer(len);
}

}  // namespace sj::tasks
