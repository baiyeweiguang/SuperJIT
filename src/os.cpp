#include "extras.hpp"
#include "imports.hpp"
#include "runtime.hpp"
#include "zygote.hpp"
#ifdef __APPLE__
#include <crt_externs.h>
#else
extern char** environ;
#endif

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>

namespace sj {
namespace {
using namespace std::chrono_literals;
using std::string;

[[noreturn]] void failed(const char* message) {
  throw Issue("E_PROCESS", message);
}

struct Stream {
  int fd[2]{-1, -1};
  explicit Stream(bool duplex = false) {
#ifdef __linux__
    if ((duplex ? socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fd)
                : pipe2(fd, O_CLOEXEC)) < 0)
      failed("cannot create process pipes");
#else
    if ((duplex ? socketpair(AF_UNIX, SOCK_STREAM, 0, fd) : pipe(fd)) < 0)
      failed("cannot create process pipes");
    for (int f : fd)
      if (fcntl(f, F_SETFD, FD_CLOEXEC) < 0) {
        shut(0);
        shut(1);
        failed("cannot set close on exec");
      }
#endif
  }
  ~Stream() {
    shut(0);
    shut(1);
  }
  void shut(int side) {
    if (fd[side] >= 0) close(fd[side]);
    fd[side] = -1;
  }
};

ssize_t send_bytes(int fd, const char* data, std::size_t size) {
#ifdef MSG_NOSIGNAL
  return send(fd, data, size, MSG_NOSIGNAL);
#else
  return send(fd, data, size, 0);
#endif
}

// No tool may start until the dispatcher can cancel its whole process group.
// Only the worker uses this channel. Standalone VMs have no dispatcher.
bool notify(pid_t group) {
  if (ipc::group_channel == -1) return true;
  char msg[1 + sizeof(group)] = {'+'}, ack;
  std::memcpy(msg + 1, &group, sizeof(group));
  if (send_bytes(ipc::group_channel, msg, sizeof(msg)) != sizeof(msg))
    return false;
  ssize_t n;
  do {
    n = read(ipc::group_channel, &ack, 1);
  } while (n < 0 && errno == EINTR);
  return n == 1 && ack == '!';
}

struct Child {
  pid_t pid;
  bool registered = false;
  int exit_fd = -2;
  int watch_exit() {
#ifdef SYS_pidfd_open
    if (exit_fd == -2) exit_fd = int(syscall(SYS_pidfd_open, pid, 0));
#endif
    return exit_fd;
  }
  // On errors, including an exception from the VM's budget check, finish
  // cleanup before permitting another request on this worker's channel.
  int finish() {
    int status = -1;
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    while (waitpid(-pid, nullptr, 0) > 0 || errno == EINTR) {
    }
    if (exit_fd >= 0) close(exit_fd);
    if (registered) notify(-pid);
    pid = -1;
    return status;
  }
  ~Child() {
    if (pid > 0) finish();
  }
};

struct Invocation {
  std::vector<string> args, paths;
  std::vector<char*> argv;
  std::vector<string> environment;
  std::vector<char*> envp;
  string directory, input;
  Clock::time_point deadline;
};

Invocation parse_args(Runtime& vm, Args a, bool user_command) {
  auto& heap = vm.h;
  Invocation spec;
  spec.directory = vm.current_dir();
  auto text = [&](Value v) {
    if (heap.kind(v) != Kind::String) failed("expected a string");
    return heap.as_string(v);
  };
  auto arg = [&](Value v) {
    auto s = text(v);
    if (s.find('\0') != Text::npos) failed("NUL in process argument");
    spec.args.emplace_back(s);
  };
  if (a.empty() || a.size() > 3)
    failed("expected program, optional args and options");
  arg(a[0]);
  if (spec.args[0].empty()) failed("empty program name");
  std::size_t pos = 1;
  if (pos < a.size() && heap.kind(a[pos]) == Kind::Array) {
    Value array = a[pos++];
    if (heap.size(array) > 4096) failed("too many arguments");
    auto count = heap.size(array);
    spec.args.reserve(count + 1);
    for (std::size_t i = 0; i < count; ++i) arg(heap.at(array, i));
  }
  if (pos == 1 && user_command && vm.cfg.permits("shell")) {
    spec.args = {"/bin/sh", "-c", spec.args[0]};
  }
  int64_t timeout = 30000;
  if (pos < a.size()) {
    Value opts = a[pos++];
    if (heap.kind(opts) == Kind::Object) {
      if (heap.has(opts, "stdin")) spec.input = text(heap.get(opts, "stdin"));
      if (heap.has(opts, "timeout_ms"))
        timeout = heap.as_int(heap.get(opts, "timeout_ms"));
      if (heap.has(opts, "cwd"))
        spec.directory =
            vm.cfg.resolve(text(heap.get(opts, "cwd")), vm.current_dir());
      for (const auto& key : heap.keys(opts))
        if (key != "stdin" && key != "timeout_ms" && key != "cwd")
          failed("unknown process option");
    } else {
      timeout = heap.as_int(opts);
    }
  }
  if (pos != a.size() || timeout < 1 || timeout > 86400000)
    failed("expected argv array and timeout of 1 to 86400000 ms");
  spec.deadline = Clock::now() + std::chrono::milliseconds(timeout);
  spec.argv.reserve(spec.args.size() + 1);
  for (auto& s : spec.args) spec.argv.push_back(s.data());
  spec.argv.push_back(nullptr);
  if (user_command && !vm.env_changes.empty()) {
#ifdef __APPLE__
    auto env = *_NSGetEnviron();
#else
    auto env = environ;
#endif
    for (; env && *env; ++env) {
      Text kv = *env;
      if (!vm.env_changes.contains(string(kv.substr(0, kv.find('=')))))
        spec.envp.push_back(*env);
    }
    for (auto& [key, value] : vm.env_changes)
      spec.environment.emplace_back(key).append("=").append(value);
    for (auto& kv : spec.environment) spec.envp.push_back(kv.data());
    spec.envp.push_back(nullptr);
  }
  // execvp may invoke /bin/sh on ENOEXEC. Resolve PATH before fork and
  // use only execv, with literal argv, even for a program without a slash.
  const auto& program = spec.args[0];
  if (program.find('/') != string::npos) {
    spec.paths.push_back(program);
  } else {
    const char* env = std::getenv("PATH");
    Text path = env ? env : "/usr/bin:/bin";
    if (user_command && vm.env_changes.contains("PATH"))
      path = vm.env_changes.at("PATH");
    for (;;) {
      auto n = path.find(':');
      auto dir = path.substr(0, n);
      if (!dir.empty()) spec.paths.push_back(string(dir) + "/" + program);
      if (n == Text::npos) break;
      path.remove_prefix(n + 1);
    }
  }
  return spec;
}

[[noreturn]] void run_child(const Invocation& spec, const char* root,
                            Stream& in, Stream& out, Stream& err) {
  in.shut(1);
  out.shut(0);
  err.shut(0);
  if (ipc::group_channel >= 0) close(ipc::group_channel);
  if (setpgid(0, 0) || chdir(root)) _exit(126);
  char gate;
  if (read(in.fd[0], &gate, 1) != 1) _exit(126);
  if (dup2(in.fd[0], STDIN_FILENO) < 0 || dup2(out.fd[1], STDOUT_FILENO) < 0 ||
      dup2(err.fd[1], STDERR_FILENO) < 0)
    _exit(126);
  in.shut(0);
  out.shut(1);
  err.shut(1);
  signal(SIGPIPE, SIG_DFL);
  for (const auto& p : spec.paths) {
    if (spec.envp.empty())
      execv(p.c_str(), spec.argv.data());
    else
      execve(p.c_str(), spec.argv.data(), spec.envp.data());
    if (errno != ENOENT && errno != ENOTDIR && errno != EACCES) break;
  }
  static constexpr char message[] = "proc_run: cannot execute program\n";
  (void)write(STDERR_FILENO, message, sizeof(message) - 1);
  _exit(127);
}
// Use spawn only when no dispatcher needs the pre-exec registration gate.
// POSIX_SPAWN_SETPGROUP establishes the group before the program runs.
#if defined(__GLIBC__)
#if __GLIBC_PREREQ(2, 29)
#define SJ_SPAWN_CHDIR 1
#endif
#elif defined(__APPLE__) && defined(__MAC_OS_X_VERSION_MIN_REQUIRED) && \
    __MAC_OS_X_VERSION_MIN_REQUIRED >= 101500
#define SJ_SPAWN_CHDIR 1
#endif
#ifdef SJ_SPAWN_CHDIR
pid_t spawn_direct(Invocation& spec, Stream& in, Stream& out, Stream& err) {
  if (ipc::group_channel >= 0 || spec.paths.size() != 1 || in.fd[0] < 3 ||
      out.fd[1] < 3 || err.fd[1] < 3)
    return -1;
  posix_spawn_file_actions_t actions;
  if (posix_spawn_file_actions_init(&actions)) return -1;
  posix_spawnattr_t attr;
  if (posix_spawnattr_init(&attr)) {
    posix_spawn_file_actions_destroy(&actions);
    return -1;
  }
  sigset_t defaults;
  sigemptyset(&defaults);
  sigaddset(&defaults, SIGPIPE);
#ifdef __APPLE__
  auto env = *_NSGetEnviron();
#else
  auto env = environ;
#endif
  pid_t child = -1;
  if (!posix_spawn_file_actions_addchdir_np(&actions, spec.directory.c_str()) &&
      !posix_spawn_file_actions_adddup2(&actions, in.fd[0], 0) &&
      !posix_spawn_file_actions_adddup2(&actions, out.fd[1], 1) &&
      !posix_spawn_file_actions_adddup2(&actions, err.fd[1], 2) &&
      !posix_spawnattr_setpgroup(&attr, 0) &&
      !posix_spawnattr_setsigdefault(&attr, &defaults) &&
      !posix_spawnattr_setflags(
          &attr, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF)) {
    if (posix_spawn(&child, spec.paths.front().c_str(), &actions, &attr,
                    spec.argv.data(),
                    spec.envp.empty() ? env : spec.envp.data()))
      child = -1;
  }
  posix_spawnattr_destroy(&attr);
  posix_spawn_file_actions_destroy(&actions);
  return child;
}
#endif
struct Running {
  Invocation spec;
  Stream in{true}, out, err;
  Child child{-1};
  bool busy = false;
  explicit Running(Runtime& vm, Args args, bool user_command)
      : spec(parse_args(vm, args, user_command)) {
#ifdef SO_NOSIGPIPE
    int one = 1;
    if (setsockopt(in.fd[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)))
      failed("cannot configure process input");
#endif
    for (int fd : {in.fd[1], out.fd[0], err.fd[0]})
      if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0)
        failed("cannot configure process pipe");
    vm.tick();
#ifdef SJ_SPAWN_CHDIR
    if (auto spawned = spawn_direct(spec, in, out, err); spawned > 0) {
      child.pid = spawned;
      in.shut(0);
      out.shut(1);
      err.shut(1);
      return;
    }
#endif
    pid_t pid = fork();
    if (pid < 0) failed("fork failed");
    if (pid == 0) run_child(spec, spec.directory.c_str(), in, out, err);
    child.pid = pid;
    in.shut(0);
    out.shut(1);
    err.shut(1);
    if (setpgid(pid, pid) || !notify(pid)) failed("cannot register process");
    child.registered = true;
    if (send_bytes(in.fd[1], "!", 1) != 1) failed("cannot release process");
  }
  Value wait(Runtime& vm) {
    if (busy) failed("process already has a waiter");
    busy = true;
    auto pid = child.pid;
    Text input(spec.input);
    string output, errors;
    std::size_t remaining = vm.opt.max_output;
    bool timed_out = false, exited = false;
    auto drain = [&](Stream& stream, string& dest) {
      char buf[16384];
      auto n = read(stream.fd[0], buf, sizeof(buf));
      if (n < 0 && (errno == EINTR || errno == EAGAIN)) return;
      if (n < 0) failed("cannot read process output");
      if (n == 0) {
        stream.shut(0);
        return;
      }
      if (static_cast<std::size_t>(n) > remaining)
        throw Issue("E_OUTPUT_LIMIT",
                    "process stdout and stderr exceed output budget", true);
      remaining -= n;
      dest.append(buf, n);
    };
    // Feed stdin while draining both output streams. Waiting for one stream
    // to reach EOF first can deadlock even a small command with large input.
    while (!exited || out.fd[0] >= 0 || err.fd[0] >= 0) {
      vm.tick();
      auto now = Clock::now();
      if (now >= spec.deadline) {
        timed_out = true;
        break;
      }
      if (!exited) {
        siginfo_t info{};
        int rc = waitid(P_PID, pid, &info, WEXITED | WNOHANG | WNOWAIT);
        if (rc < 0 && errno != EINTR) failed("cannot inspect process");
        if (!rc && info.si_pid == pid) {
          exited = true;
          kill(-pid, SIGKILL);
          in.shut(1);
          if (out.fd[0] < 0 && err.fd[0] < 0) break;
        }
      }
      if (input.empty()) in.shut(1);
      pollfd fds[] = {{in.fd[1], POLLOUT, 0},
                      {out.fd[0], POLLIN, 0},
                      {err.fd[0], POLLIN, 0},
                      {-1, POLLIN, 0}};
      auto until = std::min({spec.deadline, vm.opt.deadline, now + 20ms});
      // Pipe EOF can precede process exit. Wait on the child only when
      // both streams have closed, without making timeouts or cancellation
      // depend on a blocking waitpid. Keep polling on older kernels.
      if (out.fd[0] < 0 && err.fd[0] < 0) {
        fds[3].fd = child.watch_exit();
        if (fds[3].fd < 0) until = std::min(until, now + 1ms);
      }
      int wait = static_cast<int>(
          std::chrono::ceil<std::chrono::milliseconds>(until - now).count());
      if (vm.cooperative_poll(fds, fds[3].fd < 0 ? 3 : 4, std::max(wait, 0)) <
          0) {
        if (errno == EINTR) continue;
        failed("process poll failed");
      }
      if (fds[0].revents) {
        auto n = send_bytes(in.fd[1], input.data(), input.size());
        if (n > 0)
          input.remove_prefix(n);
        else if (errno != EAGAIN && errno != EINTR)
          in.shut(1);
      }
      if (fds[1].revents) drain(out, output);
      if (fds[2].revents) drain(err, errors);
    }
    int status = child.finish();
    if (status < 0) failed("cannot wait for process");
    vm.tick();
    int code = timed_out ? 137
                         : (WIFEXITED(status) ? WEXITSTATUS(status)
                                              : 128 + WTERMSIG(status));
    if (!valid_utf8(output) || !valid_utf8(errors))
      throw Issue("E_UTF8", "process streams must contain UTF-8 text");
    auto result = vm.h.object();
    vm.h.set(result, "code", vm.h.integer(code));
    vm.h.set(result, "stdout", vm.h.string(output));
    vm.h.set(result, "stderr", vm.h.string(errors));
    vm.h.set(result, "timed_out", vm.h.boolean(timed_out));
    return result;
  }
};
}  // namespace
struct SystemState {
  std::map<pid_t, std::shared_ptr<Running>> children;
  int next = 1;
  struct Handle {
    pid_t pid;
    int type;
  };
  std::map<int, Handle> descriptors;
};

Value run_process(Runtime& vm, Args args, bool internal) {
  // HTTP always passes an argv array. It must never be interpreted as a shell
  // command.
  return Running(vm, args, !internal).wait(vm);
}

Value process_handle(Runtime& vm, Text op, Args args) {
  if (!vm.system_state) vm.system_state = std::make_shared<SystemState>();
  auto& state = *vm.system_state;
  auto& h = vm.h;
  if (op == "proc_start" || op == "proc_spawn") {
    if (state.children.size() >= 16) failed("too many simultaneous processes");
    auto program = h.as_string(args[0]);
    vm.effect(op, program, "started");
    std::shared_ptr<Running> proc;
    try {
      proc = std::make_shared<Running>(vm, args, true);
    } catch (...) {
      vm.effect(op, program, "unknown");
      throw;
    }
    pid_t pid = proc->child.pid;
    state.children.emplace(pid, proc);
    vm.effect(op, program, "completed");
    if (op == "proc_spawn") return h.integer(pid);
    auto result = h.object();
    h.set(result, "pid", h.integer(pid));
    for (int i = 0; i < 3; ++i) {
      int id = state.next++;
      state.descriptors.emplace(id, SystemState::Handle{pid, i});
      h.set(result, i == 0 ? "in" : i == 1 ? "out" : "err", h.integer(id));
    }
    return result;
  }
  if (op.starts_with("fd_")) {
    auto id = h.as_uint(args[0]);
    if (id > INT32_MAX || !state.descriptors.contains(int(id)))
      failed("unknown task descriptor");
    auto [pid, type] = state.descriptors.at(int(id));
    auto p = state.children.at(pid);
    auto& stream = type == 0 ? p->in : type == 1 ? p->out : p->err;
    int side = type == 0 ? 1 : 0;
    auto fd = stream.fd[side];
    if (fd < 0 || p->busy) failed("pipe closed or busy");
    if (op == "fd_close") {
      stream.shut(side);
      return h.integer(0);
    }
    if ((op == "fd_write") != (type == 0)) failed("wrong stream direction");
    auto bytes = type == 0 ? h.as_string(args[1]) : Text{};
    size_t size = type == 0 ? bytes.size()
                            : (args.size() == 2 ? h.as_uint(args[1]) : 4096);
    if (size > vm.opt.max_output) failed("pipe I/O exceeds output budget");
    string data(type == 0 ? 0 : size, '\0');
    pollfd descriptor{fd, short(type == 0 ? POLLOUT : POLLIN), 0};
    for (;;) {
      vm.tick();
      if (Clock::now() >= p->spec.deadline) failed("pipe timeout");
      auto n = type == 0 ? send_bytes(fd, bytes.data(), size)
                         : read(fd, data.data(), size);
      if (n >= 0)
        return type == 0 ? h.integer(n) : h.string(Text(data.data(), n));
      if (errno != EAGAIN && errno != EINTR) failed("pipe operation failed");
      vm.cooperative_poll(&descriptor, 1, 20);
      if (stream.fd[side] != fd || p->busy) failed("pipe changed during wait");
    }
  }
  bool by_pid = op == "proc_wait";
  if (by_pid && h.as_int(args[0]) <= 0)
    failed("proc_wait expects a positive pid");
  auto raw = h.as_uint(by_pid ? args[0] : h.get(args[0], "pid"));
  if (raw > INT32_MAX || !state.children.contains(pid_t(raw)))
    failed("unknown process handle");
  auto pid = pid_t(raw);
  auto proc = state.children.at(pid);
  if (op == "proc_kill_handle") {
    auto sig = args.size() == 1 ? 15 : h.as_int(args[1]);
    if (sig <= 0 || sig >= NSIG) failed("invalid signal");
    return h.integer(kill(-pid, int(sig)));
  }
  if (proc->busy) failed("duplicate process waiter");
  if (args.size() == 2) {
    auto ms = h.as_uint(args[1]);
    if (!ms || ms > 86400000) failed("invalid timeout");
    proc->spec.deadline = Clock::now() + std::chrono::milliseconds(ms);
  }
  auto release = [&] {
    state.children.erase(pid);
    std::erase_if(state.descriptors,
                  [&](const auto& d) { return d.second.pid == pid; });
  };
  Value result;
  try {
    result = proc->wait(vm);
  } catch (...) {
    release();
    throw;
  }
  release();
  if (!by_pid)
    for (auto key : {"code", "stdout", "stderr", "timed_out"})
      h.set(args[0], key, h.get(result, key));
  return h.get(result, "code");
}
}  // namespace sj
