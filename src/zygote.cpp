#include "zygote.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <optional>
#include <string_view>
#include <system_error>
#include <vector>

#include "effects.hpp"
#include "engine.hpp"
#include "heap.hpp"
#ifdef __linux__
#include <link.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#endif

namespace sj {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr unsigned max_jobs = 8, max_peers = 32;
constexpr std::size_t frame_limit = 1u << 20;
constexpr std::size_t event_limit = 4096, log_limit = 65536;
constexpr std::size_t history_limit = 512 * 1024;
constexpr auto io_limit = 5s;
constexpr auto default_timeout = 10s;

volatile sig_atomic_t stopping = 0;
volatile sig_atomic_t parent_pipe = -1;

// The launcher only waits for the dispatcher. After preloading, the
// dispatcher only pumps IPC. Release the CLI/compiler's clean file pages
// once at that transition. Worker code faults back on demand. Never touch
// writable data, relocated RELRO segments, shared libraries or JIT mappings.
void finish_startup() {
#ifdef __linux__
#ifdef __GLIBC__
  malloc_trim(0);
#endif
  dl_iterate_phdr(
      [](dl_phdr_info* image, size_t, void*) {
        if (*image->dlpi_name) return 1;
        auto page = sysconf(_SC_PAGESIZE);
        if (page <= 0) return 1;
        for (size_t i = 0; i < image->dlpi_phnum; ++i) {
          const auto& segment = image->dlpi_phdr[i];
          if (segment.p_type != PT_LOAD || (segment.p_flags & PF_W) ||
              !(segment.p_flags & PF_R))
            continue;
          auto base = image->dlpi_addr + segment.p_vaddr;
          auto first = (base + page - 1) / page * page;
          auto limit = (base + segment.p_filesz) / page * page;
          if (limit > first)
            madvise(reinterpret_cast<void*>(first), limit - first,
                    MADV_DONTNEED);
        }
        return 1;
      },
      nullptr);
#endif
}

void stop(int) {
  int saved = errno;
  stopping = 1;
  int fd = parent_pipe;
  parent_pipe = -1;
  if (fd >= 0)
    close(fd);  // Wake the dispatcher, including during a blocking waitpid.
  errno = saved;
}

void drop(int& fd) {
  if (fd >= 0) close(fd);
  fd = -1;
}

void check(int rc, const char* operation) {
  if (rc < 0)
    throw std::system_error(errno, std::generic_category(), operation);
}

bool nonblocking(int fd) {
  return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 &&
         fcntl(fd, F_SETFL, O_NONBLOCK) == 0;
}

sockaddr_un address(const std::string& path) {
  sockaddr_un addr{};
  if (path.empty() || path.size() >= sizeof(addr.sun_path) ||
      path.find('\0') != std::string::npos)
    throw std::invalid_argument("invalid Unix socket path");
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
#ifdef __APPLE__
  addr.sun_len = sizeof(addr);
#endif
  return addr;
}

struct Listener {
  int fd = -1;
  std::string path;
  struct stat bound{};

  void open_at(const std::string& name) {
    path = name;
    auto addr = address(path);
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    check(fd, "socket");
    if (!nonblocking(fd)) check(-1, "fcntl");
    mode_t old = umask(0077);
    int rc = bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    umask(old);
    check(
        rc,
        "bind");  // Never remove someone else's socket, even if it looks stale.
    check(lstat(path.c_str(), &bound), "lstat");
    check(chmod(path.c_str(), 0600), "chmod");
    // A fork can stall accept during a burst. Allow a bounded kernel
    // backlog without allocating additional Peer objects or workers.
    constexpr int backlog = std::min<int>(SOMAXCONN, 4 * max_peers);
    check(listen(fd, backlog), "listen");
  }
  ~Listener() {
    drop(fd);
    struct stat now{};
    if (S_ISSOCK(bound.st_mode) && !lstat(path.c_str(), &now) &&
        bound.st_dev == now.st_dev && bound.st_ino == now.st_ino)
      unlink(path.c_str());
  }
};

bool transfer(int fd, char* buf, std::size_t n, bool sending) {
  while (n) {
    auto k = sending ? write(fd, buf, n) : read(fd, buf, n);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0) return false;
    n -= k;
    buf += k;
  }
  return true;
}

std::string frame(std::string_view data) {
  auto len = htonl(static_cast<uint32_t>(data.size()));
  std::string bytes(reinterpret_cast<char*>(&len), sizeof(len));
  bytes.append(data);
  return bytes;
}

// A worker may only enter an operation after its intent is visible to status
// and cancel. A broken channel aborts the worker before any further operations.
void publish(std::string_view event) {
  if (event.size() > event_limit) _exit(125);
  std::string bytes = "@" + frame(event);
  char ack = 0;
  if (!transfer(ipc::group_channel, bytes.data(), bytes.size(), true) ||
      !transfer(ipc::group_channel, &ack, 1, false) || ack != '!')
    _exit(125);
}

// Async calls may interleave while blocked on I/O. Track all outstanding
// intents. A matching completion removes one occurrence, including duplicates.
struct EffectLog {
  EffectSeries series;
  std::string committed;
  std::vector<std::string> pending;
  size_t reserved = 0;

  bool record(std::string_view message) {
    try {
      Heap h(8 * event_limit);
      auto obj = json_parse(h, message);
      if (h.kind(obj) != Kind::Object || h.size(obj) != 3 ||
          h.kind(h.get(obj, "op")) != Kind::String ||
          h.kind(h.get(obj, "target")) != Kind::String)
        return false;
      auto state = h.as_string(h.get(obj, "state"));
      h.set(obj, "state", h.string("unknown"));
      auto key = json_stringify(h, obj);
      if (state == "started") {
        if (committed.size() + reserved + key.size() + 4 > log_limit)
          return false;
        reserved += key.size() + 4;
        pending.push_back(std::move(key));
      } else {
        auto it = std::find(pending.begin(), pending.end(), key);
        if ((state != "completed" && state != "unknown") || it == pending.end())
          return false;
        reserved -= it->size() + 4;
        pending.erase(it);
        series.append(committed, message);
      }
      return true;
    } catch (const std::exception&) {
      return false;
    }
  }
  std::string fields() const {
    std::string out = ",\"effects\":[" + committed;
    for (auto& key : pending) {
      if (out.back() != '[') out += ',';
      out += key;
    }
    return out + "]";
  }
};

// All fragments here are fixed protocol vocabulary or validated ASCII IDs.
std::string failure(std::string_view code, std::string_view message) {
  return "{\"ok\":false,\"error\":{\"code\":\"" + std::string(code) +
         "\",\"message\":\"" + std::string(message) + "\"}}";
}

std::string task_fields(const std::string& id, const std::string& state,
                        bool confirmed) {
  return ",\"id\":\"" + id + "\",\"state\":\"" + state +
         "\",\"confirmed\":" + (confirmed ? "true" : "false");
}

struct Header {
  std::string op, id;
  std::chrono::milliseconds timeout = default_timeout;
};

Header envelope(std::string_view json,
                std::optional<Engine::Decoded>& decoded) {
  // Most envelopes contain a small function call. Bound the decoding
  // workspace by the actual frame while preserving the large-frame cap.
  auto& h =
      decoded.emplace(std::min(16 * frame_limit, 4096 + 16 * json.size())).heap;
  auto obj = json_parse(h, json);
  decoded->object = obj;
  if (h.kind(obj) != Kind::Object || h.size(obj) > 32)
    throw std::invalid_argument("object required");
  // Reject ambiguous protocol fields. Application data stays byte-for-byte
  // intact.
  for (std::size_t i = 0; i < h.size(obj); ++i)
    for (std::size_t j = 0; j < i; ++j)
      if (h.as_string(h.key_at(obj, i)) == h.as_string(h.key_at(obj, j)))
        throw std::invalid_argument("duplicate field");
  auto text = [&](const char* key) {
    auto v = h.get(obj, key);
    if (h.kind(v) != Kind::String)
      throw std::invalid_argument("string required");
    return std::string(h.as_string(v));
  };
  Header result;
  result.op = text("op");
  if (h.has(obj, "id")) {
    result.id = text("id");
    if (result.id.empty() || result.id.size() > 64 ||
        result.id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOP"
                                    "QRSTUVWXYZ0123456789._-") !=
            std::string::npos)
      throw std::invalid_argument("invalid task ID");
  }
  if (h.has(obj, "timeout_ms")) {
    auto v = h.get(obj, "timeout_ms");
    if (h.kind(v) != Kind::Int || h.as_int(v) <= 0 || h.as_int(v) > 60000)
      throw std::invalid_argument("invalid timeout_ms");
    result.timeout = std::chrono::milliseconds(h.as_int(v));
  }
  return result;
}

rlim_t address_space() {
  const char* s = std::getenv("SJ_WORKER_AS_MIB");
  if (!s) return 0;
  auto end = s + std::strlen(s);
  uint64_t mib = 0;
  auto parsed = std::from_chars(s, end, mib);
  if (parsed.ec != std::errc{} || parsed.ptr != end || !mib ||
      mib > (std::numeric_limits<rlim_t>::max() >> 20))
    throw std::invalid_argument("invalid SJ_WORKER_AS_MIB");
  return static_cast<rlim_t>(mib << 20);
}

bool limit_worker(rlim_t budget) {
  if (!budget) return true;
#ifdef RLIMIT_AS
  rlimit limit{};
  if (getrlimit(RLIMIT_AS, &limit)) return false;
  limit.rlim_cur = limit.rlim_max = std::min(budget, limit.rlim_cur);
  return !setrlimit(RLIMIT_AS, &limit);
#else
  return false;
#endif
}

struct Peer {
  int socket = -1, worker = -1;
  pid_t pid = -1;
  std::vector<pid_t> tools;
  bool reaped = false;
  Clock::time_point deadline;
  // Only anonymous requests can wait for admission. A named request is
  // either immediately visible to status/cancel or rejected.
  uint64_t ticket = 0;
  Clock::time_point admit_until;
  std::string input, output, id, outcome, watching;
  EffectLog effects;
  std::size_t sent = 0;

  void reset() {
    drop(socket);
    drop(worker);
    *this = Peer{};
  }
  void answer(std::string data) {
    if (socket == -1) {
      reset();
      return;
    }
    input.clear();
    watching.clear();
    // Most local replies fit in one nonblocking write. Only construct
    // a contiguous frame for a short write or a slow reader.
    auto len = htonl(static_cast<uint32_t>(data.size()));
    iovec parts[] = {{&len, sizeof len}, {data.data(), data.size()}};
    auto n = writev(socket, parts, 2);
    if (n == static_cast<ssize_t>(sizeof len + data.size()) ||
        (n < 0 && errno != EAGAIN && errno != EINTR))
      return reset();
    output = frame(data);
    sent = n > 0 ? size_t(n) : 0;
    deadline = Clock::now() + io_limit;
  }
  // Stop all members before releasing the leader's PID. An exiting worker
  // is still waitable here, so its group cannot have been recycled.
  void terminate(const char* reason) {
    if (pid <= 0 || !outcome.empty()) return;
    outcome = reason;
    drop(worker);
    for (auto tool : tools) kill(-tool, SIGKILL);
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
  }
  void disconnect() {
    drop(socket);
    if (pid > 0)
      terminate("cancelled");
    else
      reset();
  }
};

struct Finished {
  std::string id, state, effects;
};

class Dispatcher {
  Listener listener;
  Engine engine;
  int owner;
  const pid_t dispatcher = getpid();
  rlim_t budget;
  // Grows only at the end of a poll iteration, after all references
  // into the previous poll set have expired.
  std::vector<Peer> peers;
  std::deque<Finished> history;
  std::size_t retained = 0;
  unsigned active = 0;
  uint64_t serial = 0, submitted = 0, sequence = 0;

  Peer* find(const std::string& id) {
    for (auto& other : peers)
      if (other.pid > 0 && other.id == id) return &other;
    return nullptr;
  }

  const Finished* recent(const std::string& id) const {
    for (const auto& item : history)
      if (item.id == id) return &item;
    return nullptr;
  }

  [[noreturn]] void execute(Peer& peer, int fd, pid_t parent,
                            const Engine::Decoded* decoded) {
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGHUP, SIG_DFL);
    if (setpgid(0, 0)) _exit(126);
#ifndef __linux__
    if (fcntl(fd, F_SETFD, FD_CLOEXEC)) _exit(126);
#endif
#ifdef __linux__
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 ||
        prctl(PR_SET_CHILD_SUBREAPER, 1) != 0)
      _exit(126);
#endif
    if (getppid() != parent) _exit(126);
    close(owner);
    drop(listener.fd);
    for (auto& other : peers) {
      // Do not dirty inherited peer storage in the worker.
      if (other.socket >= 0) close(other.socket);
      if (other.worker >= 0) close(other.worker);
    }
    ipc::group_channel = fd;
    ipc::on_effect = publish;
    try {
      std::string response =
          limit_worker(budget)
              ? engine.request(std::string_view(peer.input).substr(4), nullptr,
                               decoded)
              : failure("LIMIT", "Cannot apply worker memory limit");
      if (response.size() > frame_limit - 256)
        response = failure("OUTPUT_LIMIT", "Worker response exceeds IPC limit");
      else if (!valid_utf8(response))
        response = failure("E_UTF8", "Invalid UTF-8 in task output");
      _exit(transfer(fd, response.data(), response.size(), true) ? 0 : 1);
    } catch (...) {
      _exit(125);
    }
  }

  void launch(Peer& p, const Header& h, const Engine::Decoded& decoded) {
    auto now = Clock::now();
    p.deadline = now + h.timeout;
    if (active >= max_jobs) {
      // Keep the existing worker and peer caps. Bound queued input to
      // sixteen small frames and leave capacity for control messages.
      if (h.id.empty() && p.input.size() <= 16384 && h.timeout > 8ms &&
          std::count_if(peers.begin(), peers.end(), [](const Peer& q) {
            return q.ticket != 0;
          }) < max_peers / 2) {
        p.ticket = ++sequence;
        p.admit_until = now + 8ms;
      } else
        p.answer(failure("BUSY", "No free worker slots"));
      return;
    }
    start(p, h.id, &decoded);
  }

  void admit() {
    for (;;) {
      Peer* front = nullptr;
      for (auto& q : peers)
        if (q.ticket && (!front || q.ticket < front->ticket)) front = &q;
      if (!front) return;
      bool expired = Clock::now() >= front->admit_until;
      if (!expired && active >= max_jobs) return;
      front->ticket = 0;
      if (expired) {
        front->answer(failure("BUSY", "No free worker slots"));
        continue;
      }
      try {
        // Keep only the bounded wire frame while queued. Re-decode in
        // the child instead of retaining a heap per waiting client.
        start(*front, {}, nullptr);
      } catch (const std::exception&) {
        front->answer(failure("UNAVAILABLE", "Could not start task"));
      }
    }
  }

  void start(Peer& p, const std::string& id, const Engine::Decoded* decoded) {
    p.id = id;
    if (p.id.empty()) {
      do {
        p.id = "task-" + std::to_string(++serial);
      } while (find(p.id) || recent(p.id));
    } else if (find(p.id) || recent(p.id)) {
      p.answer(failure("DUPLICATE", "Task ID already used"));
      return;
    }
    int link[2];
#ifdef __linux__
    check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, link),
          "socketpair");
#else
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, link), "socketpair");
    if (!nonblocking(link[0])) {
      close(link[0]);
      close(link[1]);
      throw std::runtime_error("worker socket");
    }
#endif
    pid_t child = fork();
    if (child == 0) {
      close(link[0]);
      execute(p, link[1], dispatcher, decoded);
    }
    close(link[1]);
    if (child < 0) {
      close(link[0]);
      throw std::runtime_error("fork");
    }
    setpgid(child,
            child);  // Both sides set the group to close the cancellation race.
    p.pid = child;
    p.worker = link[0];
    p.input.clear();
    ++active;
    ++submitted;
  }

  void handle(Peer& p) {
    Header h;
    std::optional<Engine::Decoded> decoded;
    try {
      h = envelope(std::string_view(p.input).substr(4), decoded);
    } catch (const std::exception&) {
      p.answer(failure(
          "BAD_REQUEST",
          "Malformed JSON, duplicate field or invalid op, id or timeout_ms"));
      return;
    }
    if (h.op == "stats") {
      p.answer("{\"ok\":true,\"active\":" + std::to_string(active) +
               ",\"max_active\":" + std::to_string(max_jobs) +
               ",\"submitted\":" + std::to_string(submitted) +
               ",\"completed\":" + std::to_string(submitted - active) +
               ",\"retained\":" + std::to_string(history.size()) +
               ",\"retained_effect_bytes\":" + std::to_string(retained) +
               ",\"stats\":" + engine.stats() + "}");
    } else if (h.op == "run" || h.op == "call" || h.op == "check" ||
               h.op == "describe") {
      try {
        launch(p, h, *decoded);
      } catch (const std::exception&) {
        p.answer(failure("UNAVAILABLE", "Could not start task"));
      }
    } else if ((h.op == "status" || h.op == "cancel") && !h.id.empty()) {
      if (auto* job = find(h.id)) {
        if (h.op == "cancel") {
          job->terminate("cancelled");
          p.watching = h.id;
          p.deadline = Clock::now() + io_limit;
        } else {
          p.answer("{\"ok\":true" +
                   task_fields(h.id,
                               job->outcome.empty() ? "running" : "stopping",
                               false) +
                   job->effects.fields() + "}");
        }
      } else if (auto* item = recent(h.id)) {
        p.answer("{\"ok\":true" + task_fields(h.id, item->state, true) +
                 item->effects + "}");
      } else {
        p.answer(failure("NOT_FOUND", "No active or recent task with this ID"));
      }
    } else {
      p.answer(failure("BAD_REQUEST", "Unknown operation or missing task ID"));
    }
  }

  void peer_ready(Peer& p, short events) {
    if (events & (POLLERR | POLLHUP | POLLNVAL)) return p.disconnect();
    if (!p.output.empty()) {
      auto n =
          write(p.socket, p.output.data() + p.sent, p.output.size() - p.sent);
      if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
      if (n <= 0 || (p.sent += n) == p.output.size()) p.reset();
      return;
    }
    char buf[8192];
    auto n = read(p.socket, buf, sizeof(buf));
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n <= 0 || p.pid > 0 || p.ticket || !p.watching.empty())
      return p.disconnect();
    p.input.append(buf, n);
    if (p.input.size() < 4) return;
    uint32_t len;
    std::memcpy(&len, p.input.data(), 4);
    len = ntohl(len);
    if (len == 0 || len > frame_limit || p.input.size() > len + 4) {
      p.answer(failure("BAD_FRAME",
                       "Expect exactly one frame of 1 to 1048576 bytes"));
    } else if (p.input.size() == len + 4) {
      handle(p);
    }
  }

  void worker_ready(Peer& p) {
    char buf[16384];
    auto n = recv(p.worker, buf, sizeof(buf), MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n <= 0) {
      p.terminate(n == 0 ? "returned" : "failed");
    } else if (p.input.size() + n > frame_limit - 256) {
      p.terminate("failed");
    } else {
      p.input.append(buf, n);
      // The worker registers each subprocess group before it lets the
      // child exec. A negative ID retires a group after the worker has reaped
      // it.
      if (p.input.size() >= 1 + sizeof(pid_t) && p.input.front() == '+') {
        pid_t group;
        std::memcpy(&group, p.input.data() + 1, sizeof(group));
        if (group > 0 && p.tools.size() < 64)
          p.tools.push_back(group);
        else if (group < 0 && group != INT_MIN)
          std::erase(p.tools, -group);
        else
          return p.terminate("failed");
        p.input.erase(0, 1 + sizeof(pid_t));
        if (send(p.worker, "!", 1, MSG_DONTWAIT) != 1) p.terminate("failed");
      } else if (p.input.size() >= 5 && p.input.front() == '@') {
        uint32_t len;
        std::memcpy(&len, p.input.data() + 1, sizeof(len));
        len = ntohl(len);
        if (!len || len > event_limit) return p.terminate("failed");
        if (p.input.size() < 5 + len) return;
        if (!p.effects.record(std::string_view(p.input).substr(5, len)))
          return p.terminate("failed");
        p.input.erase(0, 5 + len);
        if (send(p.worker, "!", 1, MSG_DONTWAIT) != 1) p.terminate("failed");
      }
    }
  }

  static bool group_gone(pid_t group) {
    if (group <= 0) return true;
    while (waitpid(-group, nullptr, WNOHANG) > 0) {
    }
    return kill(-group, 0) < 0 && errno == ESRCH;
  }

  void reap(Peer& p) {
    // Socket EOF may precede process exit. Under contention, let the
    // poll loop watch the exiting child while other clients make progress.
    // A confirmed reply still requires waitpid and process-group cleanup.
    if (!p.reaped) {
      bool returned = p.outcome == "returned";
      bool block = returned;
#ifdef SYS_pidfd_open
      if (active > 1 || p.worker >= 0) block = false;
#endif
      auto waited = waitpid(p.pid, nullptr, block ? 0 : WNOHANG);
#ifdef SYS_pidfd_open
      if (!waited && returned && p.worker < 0) {
        // Reuse the now-closed result socket's poll slot. Already exited
        // workers need neither a new descriptor nor another poll cycle.
        p.worker = int(syscall(SYS_pidfd_open, p.pid, 0));
        if (p.worker < 0) waited = waitpid(p.pid, nullptr, 0);
      }
#endif
      if (waited == 0 || (waited < 0 && errno == EINTR)) return;
      if (waited < 0) check(-1, "waitpid");
      drop(p.worker);
      p.reaped = true;
    }
    if (!group_gone(p.pid) ||
        !std::all_of(p.tools.begin(), p.tools.end(), group_gone))
      return;
    p.pid = -1;
    --active;
    std::string state = p.outcome;
    std::string reply;
    if (state == "cancelled" || state == "timed_out") {
      reply = state == "cancelled"
                  ? failure("CANCELLED", "Task cancelled")
                  : failure("TIMEOUT", "Task deadline reached");
    } else if (state == "returned" && p.input.ends_with('}') &&
               (p.input.starts_with("{\"ok\":true") ||
                p.input.starts_with("{\"ok\":false"))) {
      state = p.input.starts_with("{\"ok\":true") ? "succeeded" : "failed";
      reply = std::move(p.input);
    } else {
      state = "failed";
      reply = failure("WORKER_EXIT", "Task ended without a complete result");
    }
    history.push_back({p.id, state, p.effects.fields()});
    retained += history.back().effects.size();
    while (history.size() > 128 || retained > history_limit) {
      retained -= history.front().effects.size();
      history.pop_front();
    }
    const auto& effects = history.back().effects;
    const auto fields = task_fields(p.id, state, true);
    std::string answer;
    for (auto& waiter : peers) {
      if (waiter.watching != p.id) continue;
      if (answer.empty())
        answer.append("{\"ok\":true")
            .append(fields)
            .append(effects)
            .append("}");
      waiter.answer(answer);
    }
    // Do not decode/re-encode the result through host numeric types.
    reply.pop_back();
    if (reply.find(",\"effects\":") == std::string::npos) reply += effects;
    reply.append(fields).push_back('}');
    p.answer(std::move(reply));
  }

  bool accept_peer(std::size_t slot) {
#ifdef __linux__
    int fd =
        accept4(listener.fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
    int fd = accept(listener.fd, nullptr, nullptr);
#endif
    if (fd < 0) {
      if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED)
        check(fd, "accept");
      return false;
    }
#ifndef __linux__
    if (!nonblocking(fd)) {
      close(fd);
      return false;
    }
#endif
    if (slot == peers.size()) peers.emplace_back();
    peers[slot].socket = fd;
    peers[slot].deadline = Clock::now() + io_limit;
    return true;
  }

 public:
  Dispatcher(int owner_fd, const std::string& root, const std::string& allow,
             const ModuleOptions& modules)
      : engine(root, allow, modules),
        owner(owner_fd),
        budget(address_space()) {}

  ~Dispatcher() {
    for (auto& p : peers) p.terminate("cancelled");
    for (auto& p : peers) {
      if (p.pid > 0) {
        if (!p.reaped)
          while (waitpid(p.pid, nullptr, 0) < 0 && errno == EINTR) {
          }
        p.tools.push_back(p.pid);
        for (pid_t group : p.tools)
          if (group > 0)
            while (waitpid(-group, nullptr, 0) > 0 || errno == EINTR) {
            }
      }
      p.reset();
    }
    drop(owner);
  }

  void run(const std::string& path, const std::string& preload) {
#ifdef __linux__
    check(prctl(PR_SET_CHILD_SUBREAPER, 1), "subreaper");
#endif
    if (!preload.empty()) engine.preload(preload);
    finish_startup();
    listener.open_at(path);
    while (!stopping) {
      // Keep the client socket open while the task is running so EOF
      // can cancel it. A slow reader never blocks unrelated tasks.
      std::array<pollfd, 2 + 2 * max_peers> fds;
      fds[0] = {owner, POLLIN, 0};
      auto now = Clock::now();
      auto next = now + 1s;
      for (auto& p : peers) {
        if (p.pid > 0) {
          if (p.deadline <= now) p.terminate("timed_out");
          if (!p.outcome.empty() && p.worker < 0) reap(p);
        } else if (p.socket >= 0 && !p.ticket && p.deadline <= now) {
          if (p.watching.empty())
            p.reset();
          else
            p.answer(failure("UNCONFIRMED", "Check task status again"));
        }
      }
      unsigned i = 2;
      auto slot = peers.size();
      for (auto& p : peers) {
        if (p.socket < 0 && p.pid < 0 && slot == peers.size())
          slot = (i - 2) / 2;
        if (p.ticket)
          next = std::min(next, active < max_jobs ? now : p.admit_until);
        else if (p.pid > 0 && !p.outcome.empty()) {
          if (p.worker < 0) next = std::min(next, now + 1ms);
        } else if (p.socket >= 0)
          next = std::min(next, p.deadline);
        short events = p.output.empty() ? POLLIN : POLLOUT;
        fds[i++] = {p.socket, events, 0};
        fds[i++] = {p.worker, POLLIN, 0};
      }
      // Apply backpressure in the listen queue. Accepting without a
      // free slot would close a connected client before it can send.
      fds[1] = {slot < max_peers ? listener.fd : -1, POLLIN, 0};
      auto timeout =
          std::chrono::ceil<std::chrono::milliseconds>(next - Clock::now())
              .count();
      auto rc = poll(fds.data(), i,
                     static_cast<int>(std::max<decltype(timeout)>(timeout, 0)));
      if (rc < 0 && errno == EINTR) continue;
      check(rc, "poll");
      if (fds[0].revents || stopping) return;
      // Process disconnects and finish ready workers before admitting
      // another batch. Never report BUSY for a slot already reclaimed.
      i = 2;
      for (auto& p : peers) {
        auto& client = fds[i++];
        auto child = fds[i++];
        if (p.pid <= 0) {
          if (p.ticket && client.revents) {
            peer_ready(p, client.revents);
            client.revents = 0;
          }
          continue;
        }
        if (p.socket >= 0 && client.revents) peer_ready(p, client.revents);
        client.revents = 0;
        if (!p.outcome.empty()) {
          if (p.worker >= 0 && child.revents) reap(p);
          continue;
        }
        if (p.worker >= 0 && p.deadline <= Clock::now())
          p.terminate("timed_out");
        if (p.worker >= 0 && child.revents) {
          worker_ready(p);
          // The last bytes and EOF frequently arrive together. Limit the
          // second read to hung-up sockets so large replies remain fair.
          if (p.worker >= 0 && (child.revents & POLLHUP)) worker_ready(p);
          if (p.outcome == "returned") reap(p);
        }
      }
      admit();
      i = 2;
      for (auto& p : peers) {
        auto events = fds[i].revents;
        i += 2;
        if (p.socket >= 0 && events) peer_ready(p, events);
      }
      // Fill free worker slots in a single poll cycle. Keep accepting
      // control messages even when all workers are busy. Never consume
      // more connections than we can track or skip the disconnect check.
      if (fds[1].revents & POLLIN) {
        unsigned budget = active < max_jobs ? max_jobs - active : 1;
        while (slot < max_peers && accept_peer(slot) && --budget) {
          do {
            ++slot;
          } while (slot < peers.size() &&
                   (peers[slot].socket >= 0 || peers[slot].pid >= 0));
        }
      }
    }
  }
};
}  // namespace

int serve(const std::string& socket_path, const std::string& preload,
          const std::string& root, const std::string& allow,
          const ModuleOptions& modules) {
  // A small launcher owns the write end. Its death, even from SIGKILL,
  // wakes the single-threaded preloading dispatcher on both Linux and macOS.
  signal(SIGPIPE, SIG_IGN);
  signal(SIGCHLD, SIG_DFL);
  signal(SIGTERM, stop);
  signal(SIGINT, stop);
  signal(SIGHUP, stop);
  int life[2];
  check(pipe(life), "pipe");
  pid_t dispatcher = fork();
  check(dispatcher, "fork");
  if (!dispatcher) {
    close(life[1]);
    try {
      Dispatcher(life[0], root, allow, modules).run(socket_path, preload);
      _exit(0);
    } catch (const std::exception& e) {
      std::fprintf(stderr, "sj --zygote: %s\n", e.what());
      _exit(2);
    }
  }
  close(life[0]);
  parent_pipe = life[1];
  finish_startup();
  if (stopping) stop(0);
  int status;
  pid_t rc;
  do {
    rc = waitpid(dispatcher, &status, 0);
  } while (rc < 0 && errno == EINTR);
  stop(0);
  check(rc, "waitpid");
  return WIFEXITED(status) ? WEXITSTATUS(status) : 2;
}

int client(const std::string& socket_path, const std::string& request_json) {
  if (request_json.empty() || request_json.size() > frame_limit)
    throw std::invalid_argument("IPC request must be 1 to 1048576 bytes");
  signal(SIGPIPE, SIG_IGN);
  auto addr = address(socket_path);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  check(fd, "socket");
  try {
    check(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)),
          "connect");
    auto bytes = frame(request_json);
    uint32_t n = 0;
    if (!transfer(fd, bytes.data(), bytes.size(), true) ||
        !transfer(fd, reinterpret_cast<char*>(&n), sizeof(n), false))
      throw std::runtime_error("IPC connection closed before reply");
    n = ntohl(n);
    if (!n || n > frame_limit)
      throw std::runtime_error("invalid IPC frame size");
    std::string reply(n, '\0');
    if (!transfer(fd, reply.data(), n, false))
      throw std::runtime_error("short IPC response");
    drop(fd);
    std::fwrite(reply.data(), 1, reply.size(), stdout);
    std::fputc('\n', stdout);
    return reply.starts_with("{\"ok\":true") ? 0 : 1;
  } catch (...) {
    drop(fd);
    throw;
  }
}
}  // namespace sj
