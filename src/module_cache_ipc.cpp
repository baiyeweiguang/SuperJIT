#include "module_cache_ipc.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <list>
#include <utility>

#include "heap.hpp"
#include "imports.hpp"
#include "module_cache.hpp"

namespace sj {
namespace {
using std::string;
using Text = std::string_view;
using Clock = std::chrono::steady_clock;
using artifact::Miss;
using namespace std::chrono_literals;

// The daemon receives source bytes only. It never opens a caller-selected
// filename or accepts caller-supplied bytecode. Frames use native byte order.
constexpr uint32_t magic = 0x534a4301;
constexpr size_t source_limit = 4u << 20;
constexpr size_t path_limit = 4096;
volatile sig_atomic_t stop = 0;
void request_stop(int) { stop = 1; }

sockaddr_un address(const string& path) {
  sockaddr_un addr{};
  if (path.size() >= sizeof(addr.sun_path) || path.empty()) throw Miss{};
  addr.sun_family = AF_UNIX;
#ifdef __APPLE__
  addr.sun_len = sizeof(addr);
#endif
  std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
  return addr;
}

struct Channel {
  int fd;
  Clock::time_point until = Clock::now() + 500ms;
  explicit Channel(int fd) : fd(fd) {}
  Channel(const Channel&) = delete;
  Channel& operator=(const Channel&) = delete;
  ~Channel() {
    if (fd >= 0) close(fd);
  }

  void setup() {
    if (fd < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) ||
        fcntl(fd, F_SETFL, O_NONBLOCK))
      throw Miss{};
#ifdef SO_NOSIGPIPE
    int yes = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof yes))
      throw Miss{};
#endif
  }
  void authenticate() const {
#ifdef __linux__
    ucred peer{};
    socklen_t size = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) ||
        size != sizeof(peer) || peer.uid != geteuid())
      throw Miss{};
#else
    uid_t uid;
    gid_t gid;
    if (getpeereid(fd, &uid, &gid) || uid != geteuid()) throw Miss{};
#endif
  }
  void ready(short events) const {
    pollfd p{fd, events, 0};
    for (;;) {
      auto left =
          std::chrono::ceil<std::chrono::milliseconds>(until - Clock::now())
              .count();
      if (stop || left <= 0) throw Miss{};
      int r = poll(&p, 1, static_cast<int>(left));
      if (r < 0 && errno == EINTR) continue;
      if (r <= 0 || !(p.revents & events)) throw Miss{};
      return;
    }
  }
  void send_all(Text data) const {
    while (!data.empty()) {
      ready(POLLOUT);
#ifdef MSG_NOSIGNAL
      constexpr int flags = MSG_NOSIGNAL;
#else
      constexpr int flags = 0;
#endif
      auto n = send(fd, data.data(), data.size(), flags);
      if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
      if (n <= 0) throw Miss{};
      data.remove_prefix(n);
    }
  }
  void read_all(char* out, size_t bytes) const {
    while (bytes) {
      ready(POLLIN);
      auto n = recv(fd, out, bytes, 0);
      if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
      if (n <= 0) throw Miss{};
      bytes -= n;
      out += n;
    }
  }
  void header(uint32_t a, uint32_t b) const {
    uint32_t data[] = {magic, a, b};
    send_all(Text(reinterpret_cast<const char*>(data), sizeof data));
  }
  std::pair<uint32_t, uint32_t> header() const {
    uint32_t data[3];
    read_all(reinterpret_cast<char*>(data), sizeof data);
    if (data[0] != magic) throw Miss{};
    return {data[1], data[2]};
  }
};

struct Entry {
  string path, source, bytes;
  size_t size() const {
    return path.capacity() + source.capacity() + bytes.capacity();
  }
};
struct Store {
  std::list<Entry> entries;
  size_t used = 0, hits = 0, misses = 0, evictions = 0;
  const size_t budget;
  explicit Store(size_t budget) : budget(budget) {}
  string stats() const {
    return "{\"entries\":" + std::to_string(entries.size()) +
           ",\"bytes\":" + std::to_string(used) +
           ",\"max_bytes\":" + std::to_string(budget) +
           ",\"hits\":" + std::to_string(hits) +
           ",\"misses\":" + std::to_string(misses) +
           ",\"evictions\":" + std::to_string(evictions) + "}";
  }
  void serve(const Channel& c) {
    c.authenticate();
    auto [p, n] = c.header();
    if (!p && !n) {
      auto json = stats();
      c.header(2, json.size());
      c.send_all(json);
      return;
    }
    if (!p || p > path_limit || n > source_limit) throw Miss{};
    string path(p, '\0'), source(n, '\0');
    c.read_all(path.data(), p);
    c.read_all(source.data(), n);
    if (path.find('\0') != string::npos || !valid_utf8(source)) throw Miss{};
    for (auto it = entries.begin(); it != entries.end(); ++it) {
      if (it->path != path) continue;
      if (it->source == source) {
        entries.splice(entries.begin(), entries, it);
        ++hits;
        c.header(1, entries.front().bytes.size());
        c.send_all(entries.front().bytes);
        return;
      }
      used -= it->size();
      entries.erase(it);
      break;
    }
    ++misses;
    auto module = compile(source, path);
    auto bytes = artifact::encode(source, module);
    c.header(0, bytes.size());
    c.send_all(bytes);
    Entry result{std::move(path), std::move(source), std::move(bytes)};
    if (result.size() > budget) return;
    entries.push_front(std::move(result));
    used += entries.front().size();
    while (used > budget || entries.size() > 256) {
      ++evictions;
      used -= entries.back().size();
      entries.pop_back();
    }
  }
};
void connect_cache(Channel& c, const string& endpoint) {
  struct stat st{};
  if (lstat(endpoint.c_str(), &st) || !S_ISSOCK(st.st_mode) ||
      st.st_uid != geteuid() || (st.st_mode & 0077))
    throw Miss{};
  auto addr = address(endpoint);
  c.setup();
  if (connect(c.fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) {
    if (errno != EINPROGRESS) throw Miss{};
    c.ready(POLLOUT);
    int error = 0;
    socklen_t len = sizeof error;
    if (getsockopt(c.fd, SOL_SOCKET, SO_ERROR, &error, &len) || error)
      throw Miss{};
  }
  c.authenticate();
}
}  // namespace
string cache_stats(const string& endpoint) try {
  Channel c(socket(AF_UNIX, SOCK_STREAM, 0));
  connect_cache(c, endpoint);
  c.header(0, 0);
  auto [tag, n] = c.header();
  if (tag != 2 || !n || n > 4096) throw Miss{};
  string reply(n, '\0');
  c.read_all(reply.data(), n);
  return reply;
} catch (const Miss&) {
  throw Error("E_CACHE_SOCKET", "cannot query module cache");
}

string artifact::fetch(const string& endpoint, const string& path, Text source,
                       bool& hit) {
  if (path.empty() || path.size() > path_limit || source.size() > source_limit)
    throw Miss{};
  Channel c(socket(AF_UNIX, SOCK_STREAM, 0));
  connect_cache(c, endpoint);
  c.header(path.size(), source.size());
  c.send_all(path);
  c.send_all(source);
  auto [cached, n] = c.header();
  if (cached > 1 || n < 24 || n > limit) throw Miss{};
  string bytes(n, '\0');
  c.read_all(bytes.data(), n);
  hit = cached;
  return bytes;
}

int cache_daemon(const string& endpoint, size_t max_bytes) try {
  struct stat dir{};
  if (lstat(parent(endpoint).c_str(), &dir) || !S_ISDIR(dir.st_mode) ||
      dir.st_uid != geteuid() || (dir.st_mode & 0077))
    throw Error("E_CACHE_DIR", "cache socket needs a private directory (0700)");
  auto addr = address(endpoint);
  Channel listener(socket(AF_UNIX, SOCK_STREAM, 0));
  listener.setup();
  struct sigaction action{};
  action.sa_handler = request_stop;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGTERM, &action, nullptr) ||
      sigaction(SIGINT, &action, nullptr))
    throw Miss{};
  umask(0077);
  if (bind(listener.fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr))
    throw Error("E_CACHE_SOCKET", "cannot bind private cache socket");
  struct Cleanup {
    const string& endpoint;
    struct stat bound{};
    ~Cleanup() {
      struct stat now{};
      if (lstat(endpoint.c_str(), &now) == 0 && now.st_dev == bound.st_dev &&
          now.st_ino == bound.st_ino)
        unlink(endpoint.c_str());
    }
  } cleanup{endpoint};
  if (lstat(endpoint.c_str(), &cleanup.bound) ||
      chmod(endpoint.c_str(), 0600) || listen(listener.fd, 64))
    throw Miss{};
  Store cache(max_bytes);
  while (!stop) {
    pollfd p{listener.fd, POLLIN, 0};
    int r = poll(&p, 1, 250);
    if (r == 0 || (r < 0 && errno == EINTR)) continue;
    if (r < 0 || !(p.revents & POLLIN)) throw Miss{};
    Channel c(accept(listener.fd, nullptr, nullptr));
    if (c.fd < 0) {
      if (errno == EAGAIN || errno == EINTR || errno == ECONNABORTED) continue;
      throw Miss{};
    }
    try {
      c.setup();
      cache.serve(c);
    } catch (const Miss&) {
      // A stale, disconnected or invalid client never invalidates other
      // entries.
    } catch (const Error&) {
      // The local compiler reports the diagnostic with its own source context.
    }
  }
  return 0;
} catch (const Miss&) {
  throw Error("E_CACHE_SOCKET", "cache socket unavailable");
}
}  // namespace sj
