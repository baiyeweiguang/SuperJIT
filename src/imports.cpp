#include "imports.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>

#include "runtime.hpp"

namespace sj {
using std::string;
string normalize(Text path) {
  if (path.find('\0') != Text::npos) throw Error("E_PATH", "NUL in path");
  const bool absolute = path.starts_with('/');
  std::vector<Text> names;
  while (!path.empty()) {
    size_t end = path.find('/');
    auto part = path.substr(0, end);
    if (part == "..") {
      if (!names.empty() && names.back() != "..")
        names.pop_back();
      else if (!absolute)
        names.push_back(part);
    } else if (!part.empty() && part != ".")
      names.push_back(part);
    if (end == Text::npos) break;
    path.remove_prefix(end + 1);
  }
  string out = absolute ? "/" : "";
  for (Text part : names) {
    if (!out.empty() && out.back() != '/') out += '/';
    out += part;
  }
  return out.empty() ? "." : out;
}
string join(Text base, Text file) {
  if (file.starts_with('/') || base.empty()) return normalize(file);
  return normalize(string(base) + "/" + string(file));
}
string parent(Text p) {
  auto j = p.rfind('/');
  return j == Text::npos ? "." : j == 0 ? "/" : string(p.substr(0, j));
}
string basename_of(Text p) { return string(p.substr(p.rfind('/') + 1)); }
string canonical(const string& path) {
  char* p = realpath(path.c_str(), nullptr);
  if (!p) throw Error("E_PATH", "cannot resolve " + path);
  std::unique_ptr<char, decltype(&free)> owner(p, &free);
  return p;
}
static bool within(Text root, Text path) {
  return root == "/" ||
         (path.starts_with(root) &&
          (path.size() == root.size() || path[root.size()] == '/'));
}
string Config::resolve(Text file, const string& from, bool) const {
  if (file.empty()) throw Error("E_PATH", "empty path");
  // A single ordinary filename under a canonical task directory needs
  // neither a component vector nor a second copy of the joined path.
  string p;
  if (file != "." && file != ".." && file.find('/') == Text::npos &&
      file.find('\0') == Text::npos && from.starts_with('/') &&
      from.find("/.") == string::npos && from.find("//") == string::npos &&
      from.find('\0') == string::npos) {
    p.reserve(from.size() + 1 + file.size());
    p.append(from);
    if (p.back() != '/') p.push_back('/');
    p.append(file);
  } else {
    p = join(from, file);
  }
  if (!within(root, p)) throw Error("E_PERMISSION", "path outside task root");
  return p;
}
// Every directory is opened relative to an already pinned descriptor. Do not
// follow a symlink in a path controlled by a request, including the last
// segment.
int open_in_root(const string& root, const string& resolved, int flags) {
  Text path = resolved;
  if (!within(root, path) || root == path) return -1;
  path.remove_prefix(root == "/" ? 1 : root.size() + 1);
  int dir = open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  while (dir >= 0) {
    size_t end = path.find('/');
    auto part = path.substr(0, end);
    if (part == ".." || part.empty()) {
      close(dir);
      return -1;
    }
    // The final suffix is already terminated by the resolved string.
    int next =
        openat(dir, end == Text::npos ? part.data() : string(part).c_str(),
               O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK |
                   (end == Text::npos ? flags : O_RDONLY | O_DIRECTORY),
               0600);
    int err = errno;
    close(dir);
    if (next < 0) {
      errno = err;
      return -1;
    }
    if (end == Text::npos) return next;
    dir = next;
    path.remove_prefix(end + 1);
  }
  return -1;
}
static string source(int fd, const string& path) {
  if (fd < 0) throw Error("E_FILE", "cannot open " + path, {}, path);
  struct Guard {
    int fd;
    ~Guard() { close(fd); }
  } g{fd};
  struct stat st{};
  if (fstat(fd, &st) || !S_ISREG(st.st_mode))
    throw Error("E_FILE", "expected regular file", {}, path);
  constexpr size_t limit = 4 * 1024 * 1024;
  if (st.st_size < 0 || size_t(st.st_size) > limit)
    throw Error("E_SOURCE_LIMIT", "source exceeds 4 MiB", {}, path);
  string text(size_t(st.st_size), '\0');
  for (size_t off = 0; off < text.size();) {
    auto n = read(fd, text.data() + off, text.size() - off);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) throw Error("E_FILE", "short source read", {}, path);
    off += n;
  }
  return text;
}
string read_source(const string& path) {
  return source(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK), path);
}
std::optional<string> read_module(const string& root, const string& path) {
  int fd = open_in_root(root, path, O_RDONLY);
  if (fd < 0 && errno == ENOENT) return std::nullopt;
  return source(fd, path);
}
}  // namespace sj
