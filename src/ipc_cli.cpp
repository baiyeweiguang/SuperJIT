// One-shot POSIX client. No VM, JSON library or runtime initialization.
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
constexpr size_t limit = 1u << 20;
constexpr size_t header = sizeof(uint32_t);
// Reuse the request buffer for the reply. Only touched pages become resident.
char frame[header + limit + 1];

[[noreturn]] void fail(const char* message) {
  std::fprintf(stderr, "superjit-ipc-cli: %s\n", message);
  std::exit(2);
}

void check(ssize_t result, const char* operation) {
  if (result < 0) {
    std::perror(operation);
    std::exit(2);
  }
}

void timeout(int) {
  constexpr char message[] = "superjit-ipc-cli: timed out\n";
  auto ignored = write(STDERR_FILENO, message, sizeof(message) - 1);
  (void)ignored;
  _exit(2);
}

// A single deadline covers stdin, connect, all partial transfers and stdout.
void start_timer() {
  long ms = 75000;
  if (const char* text = std::getenv("SJ_IPC_TIMEOUT_MS")) {
    char* end;
    ms = std::strtol(text, &end, 10);
    if (*end || ms < 1 || ms > 600000)
      fail("SJ_IPC_TIMEOUT_MS must be 1..600000");
  }
  struct sigaction action{};
  sigemptyset(&action.sa_mask);
  action.sa_handler = SIG_IGN;
  check(sigaction(SIGPIPE, &action, nullptr), "sigaction");
  action.sa_handler = timeout;
  check(sigaction(SIGALRM, &action, nullptr), "sigaction");
  sigset_t alarms;
  sigemptyset(&alarms);
  sigaddset(&alarms, SIGALRM);
  check(sigprocmask(SIG_UNBLOCK, &alarms, nullptr), "sigprocmask");
  itimerval timer{};
  timer.it_value.tv_sec = ms / 1000;
  timer.it_value.tv_usec = (ms % 1000) * 1000;
  check(setitimer(ITIMER_REAL, &timer, nullptr), "setitimer");
}

size_t request(const char* arg) {
  size_t n = 0;
  if (std::strcmp(arg, "-") == 0) {
    while (n <= limit) {
      auto count = read(STDIN_FILENO, frame + header + n, limit + 1 - n);
      if (count < 0 && errno == EINTR) continue;
      check(count, "stdin");
      if (!count) break;
      n += count;
    }
  } else {
    n = std::strlen(arg);
    if (n <= limit) std::memcpy(frame + header, arg, n);
  }
  if (!n || n > limit) fail("request must be 1 to 1048576 bytes");
  uint32_t size = htonl(n);
  std::memcpy(frame, &size, header);
  return header + n;
}

void transfer(int fd, size_t n, bool sending) {
  for (size_t pos = 0; pos < n;) {
    auto count = sending ? write(fd, frame + pos, n - pos)
                         : read(fd, frame + pos, n - pos);
    if (count < 0 && errno == EINTR) continue;
    check(count, sending ? "write" : "read");
    if (!count) fail("connection closed during transfer");
    pos += count;
  }
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) fail("usage: superjit-ipc-cli SOCKET JSON|-");
  start_timer();
  sockaddr_un addr{};
  if (!*argv[1] || std::strlen(argv[1]) >= sizeof(addr.sun_path))
    fail("invalid Unix socket path");
  addr.sun_family = AF_UNIX;
#ifdef __APPLE__
  addr.sun_len = sizeof(addr);
#endif
  std::strcpy(addr.sun_path, argv[1]);
  size_t n = request(argv[2]);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  check(fd, "socket");
  check(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)),
        "connect");
  transfer(fd, n, true);
  transfer(fd, header, false);
  uint32_t length;
  std::memcpy(&length, frame, header);
  n = ntohl(length);
  if (!n || n > limit) fail("invalid response length");
  transfer(fd, n, false);
  close(fd);

  // sj always emits ok first. Forward the original bytes, including large IDs.
  bool ok = n > 10 && std::memcmp(frame, "{\"ok\":true", 10) == 0;
  if (!ok && !(n > 11 && std::memcmp(frame, "{\"ok\":false", 11) == 0))
    fail("invalid response envelope");
  char next = frame[ok ? 10 : 11];
  if ((next != ',' && next != '}') || frame[n - 1] != '}')
    fail("invalid response envelope");
  frame[n] = '\n';
  transfer(STDOUT_FILENO, n + 1, true);
  return ok ? 0 : 1;
}
