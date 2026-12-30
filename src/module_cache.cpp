#include "module_cache.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <type_traits>

#include "imports.hpp"
#include "module_cache_ipc.hpp"

namespace sj {
namespace {
using std::string;
using Text = std::string_view;
using artifact::limit;
using artifact::Miss;
#ifndef SJ_FRONTEND_VERSION
#define SJ_FRONTEND_VERSION 0
#endif
constexpr uint32_t version = SJ_FRONTEND_VERSION;

struct File {
  int fd;
  ~File() {
    if (fd >= 0) close(fd);
  }
};
bool private_file(int fd, bool directory) {
  struct stat st{};
  return fd >= 0 && fstat(fd, &st) == 0 && st.st_uid == geteuid() &&
         !(st.st_mode & 0077) &&
         (directory ? S_ISDIR(st.st_mode)
                    : (S_ISREG(st.st_mode) && st.st_nlink == 1));
}
// Index and accidental corruption detection only. Trust comes from the
// private host directory. Compare source and path in full even after a hit.
uint64_t checksum(Text bytes) {
  uint64_t x = 14695981039346656037ULL;
  for (unsigned char c : bytes) x = (x ^ c) * 1099511628211ULL;
  return x;
}
struct Writer {
  string data;
  void put(Text s) {
    if (s.size() > limit - data.size()) throw Miss{};
    data += s;
  }
  template <typename T>
  void pod(T& v) {
    static_assert(std::is_trivially_copyable_v<T>);
    put(Text(reinterpret_cast<const char*>(&v), sizeof(v)));
  }
  void field(const bool& v) {
    uint8_t b = v;
    pod(b);
  }
  template <typename T>
  void field(const T& v) {
    pod(v);
  }
  void field(const string& v) {
    uint32_t n = v.size();
    pod(n);
    put(v);
  }
  template <typename T, typename F>
  void list(std::vector<T>& v, F emit) {
    uint32_t n = v.size();
    pod(n);
    for (auto& e : v) emit(e);
  }
};
struct Reader {
  Text data;
  size_t left = limit * 2;
  Text take(size_t n) {
    if (n > data.size()) throw Miss{};
    auto bytes = data.substr(0, n);
    data.remove_prefix(n);
    return bytes;
  }
  template <typename T>
  void pod(T& v) {
    static_assert(std::is_trivially_copyable_v<T>);
    std::memcpy(&v, take(sizeof(v)).data(), sizeof(v));
  }
  void field(bool& v) {
    uint8_t n;
    pod(n);
    if (n > 1) throw Miss{};
    v = n;
  }
  template <typename T>
  void field(T& v) {
    pod(v);
  }
  void field(string& v) {
    uint32_t n;
    pod(n);
    v = take(n);
  }
  template <typename T, typename F>
  void list(std::vector<T>& v, F decode) {
    uint32_t n;
    pod(n);
    if (n > data.size() || n > left / sizeof(T)) throw Miss{};
    left -= n * sizeof(T);
    v.resize(n);
    for (auto& item : v) decode(item);
  }
};
// Native scalar byte order. The cache header identifies the frontend build.
// Explicitly encode fields, never container layouts, object padding or
// addresses.
template <class Archive>
void transfer(Archive& a, Module& m) {
  auto scalar = [&](auto& x) { a.field(x); };
  auto pair = [&](auto& x) {
    scalar(x.first);
    scalar(x.second);
  };
  auto loc = [&](Loc& l) {
    scalar(l.line);
    scalar(l.column);
  };
  a.list(m.strings, scalar);
  a.list(m.globals, scalar);
  a.list(m.exported_globals, scalar);
  a.list(m.imports, [&](Import& i) {
    scalar(i.path);
    scalar(i.name);
    scalar(i.alias);
    loc(i.loc);
  });
  a.list(m.classes, [&](Class& c) {
    scalar(c.name);
    a.list(c.fields, pair);
    a.list(c.methods, pair);
  });
  a.list(m.foreign, [&](Foreign& f) {
    scalar(f.library);
    scalar(f.symbol);
    a.list(f.params, scalar);
    a.list(f.records, scalar);
    scalar(f.result);
  });
  a.list(m.functions, [&](Function& f) {
    scalar(f.name);
    scalar(f.arity);
    scalar(f.locals);
    scalar(f.exported);
    scalar(f.min_arity);
    scalar(f.flavor);
    scalar(f.variadic);
    a.list(f.captures, [&](Capture& c) {
      scalar(c.index);
      scalar(c.enclosing);
      scalar(c.global);
    });
    a.list(f.code, [&](Ins& i) {
      scalar(i.op);
      scalar(i.flags);
      scalar(i.b);
      scalar(i.a);
      if (i.op > Op::Native) throw Miss{};
    });
    a.list(f.locs, loc);
    if (f.code.size() != f.locs.size() || f.arity > f.locals ||
        f.min_arity > f.arity)
      throw Miss{};
  });
  if (m.functions.empty()) throw Miss{};
}
Module decode(Text bytes, Text source, const string& path) {
  Reader r{bytes};
  uint32_t build;
  uint64_t check;
  if (r.take(4) != "SJB1") throw Miss{};
  r.pod(build);
  r.pod(check);
  if (build != version || check != checksum(r.data)) throw Miss{};
  uint32_t path_size, source_size;
  r.pod(path_size);
  r.pod(source_size);
  if (r.take(path_size) != path || r.take(source_size) != source) throw Miss{};
  Module mod;
  mod.path = path;
  transfer(r, mod);
  if (!r.data.empty()) throw Miss{};
  return mod;
}
string read_private(int fd) {
  struct stat st{};
  if (!private_file(fd, false) || fstat(fd, &st) || st.st_size < 16 ||
      st.st_size > off_t(limit))
    throw Miss{};
  string bytes(st.st_size, '\0');
  size_t n = 0;
  while (n < bytes.size()) {
    auto rc = read(fd, bytes.data() + n, bytes.size() - n);
    if (rc < 0 && errno == EINTR) continue;
    if (rc <= 0) throw Miss{};
    n += rc;
  }
  return bytes;
}
Module read_cache(int dir, const string& key, Text source, const string& path) {
  File file{
      openat(dir, key.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
  auto bytes = read_private(file.fd);
  return decode(bytes, source, path);
}
}  // namespace
string artifact::encode(Text source, Module& mod) {
  Writer a;
  a.put("SJB1");
  a.pod(version);
  uint64_t check = 0;
  a.pod(check);
  uint32_t path_size = mod.path.size(), source_size = source.size();
  a.pod(path_size);
  a.pod(source_size);
  a.put(mod.path);
  a.put(source);
  transfer(a, mod);
  check = checksum(Text(a.data).substr(16));
  std::memcpy(a.data.data() + 8, &check, 8);
  return std::move(a.data);
}
namespace {
void write_cache(int dir, const string& key, Text source, Module& mod) {
  auto bytes = artifact::encode(source, mod);
  static std::atomic<unsigned> seq{0};
  auto temp =
      key + "." + std::to_string(getpid()) + "." + std::to_string(seq++);
  File file{openat(dir, temp.c_str(),
                   O_WRONLY | O_NOFOLLOW | O_CREAT | O_EXCL | O_CLOEXEC, 0600)};
  if (file.fd < 0) throw Miss{};
  Text rest(bytes);
  while (!rest.empty()) {
    auto rc = write(file.fd, rest.data(), rest.size());
    if (rc < 0 && errno == EINTR) continue;
    if (rc <= 0) break;
    rest.remove_prefix(rc);
  }
  if (!rest.empty() || renameat(dir, temp.c_str(), dir, key.c_str())) {
    unlinkat(dir, temp.c_str(), 0);
    throw Miss{};
  }
}
}  // namespace
ModuleCache::ModuleCache(const string& directory, const string& root,
                         const string& socket_path) {
  auto path = canonical(socket_path.empty() ? directory : parent(socket_path));
  if (root == "/" || path == root || path.starts_with(root + "/"))
    throw Error("E_CACHE_DIR", "cache must be outside the script root");
  dir = open(path.c_str(), O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY);
  if (!private_file(dir, true)) {
    if (dir >= 0) close(dir);
    throw Error(
        "E_CACHE_DIR",
        "expected a private cache directory owned by the current user (0700)");
  }
  if (!socket_path.empty()) {
    close(dir);
    dir = -1;
    endpoint = join(path, basename_of(socket_path));
  }
}
ModuleCache::~ModuleCache() {
  if (dir >= 0) close(dir);
}
Module ModuleCache::get(Text source, const string& path) {
  if (!endpoint.empty()) {
    try {
      bool hit = false;
      auto bytes = artifact::fetch(endpoint, path, source, hit);
      auto module = decode(bytes, source, path);
      if (hit)
        ++hits;
      else
        ++misses;
      return module;
    } catch (const Miss&) {
      ++fallbacks;
      return compile(source, path);
    }
  }
  auto key = std::to_string(checksum(path)) + ".sjbc";
  try {
    auto m = read_cache(dir, key, source, path);
    ++hits;
    return m;
  } catch (const Miss&) {
    ++misses;
  }
  auto m = compile(source, path);
  try {
    write_cache(dir, key, source, m);
    ++writes;
  } catch (const Miss&) {
  }
  return m;
}
string ModuleCache::stats() const {
  if (!endpoint.empty())
    return ",\"daemon_hits\":" + std::to_string(hits) +
           ",\"daemon_misses\":" + std::to_string(misses) +
           ",\"daemon_fallbacks\":" + std::to_string(fallbacks);
  return ",\"disk_hits\":" + std::to_string(hits) +
         ",\"disk_misses\":" + std::to_string(misses) +
         ",\"disk_writes\":" + std::to_string(writes);
}
// SJP1 carries only unlinked code and root-relative module names. The
// checksum detects accidental damage. It cannot authenticate a producer.
void ModuleBundle::add(Text name, Module& mod) try {
  if (name.empty() || name.starts_with('/') || name.starts_with("../") ||
      name == "..")
    throw Miss{};
  for (const auto& imp : mod.imports)
    if (imp.path.starts_with('/'))
      throw Error("E_ARTIFACT", "packages require relative imports", imp.loc,
                  mod.path);
  Writer a;
  transfer(a, mod);
  if (a.data.size() > limit - size) throw Miss{};
  if (records.empty()) entry = name;
  size += a.data.size();
  records.emplace(string(name), std::move(a.data));
} catch (const Miss&) {
  throw Error("E_ARTIFACT", "invalid module path or package too large");
}

Module ModuleBundle::get(Text name, const string& path) const try {
  auto it = records.find(name);
  if (it == records.end()) throw Miss{};
  Reader r{it->second};
  Module mod;
  mod.path = path;
  transfer(r, mod);
  if (!r.data.empty()) throw Miss{};
  return mod;
} catch (const Miss&) {
  throw Error("E_ARTIFACT", "invalid entry in package", {}, path);
}

void ModuleBundle::save(const string& path) try {
  Writer w;
  w.put("SJP1");
  w.pod(version);
  uint64_t check = 0;
  w.pod(check);
  w.field(entry);
  w.field(search);
  for (auto& [name, body] : records) {
    w.field(name);
    w.field(body);
  }
  check = checksum(Text(w.data).substr(16));
  std::memcpy(w.data.data() + 8, &check, sizeof check);
  // Publish only complete files. Never overwrite existing paths.
  auto temp = path + ".tmp." + std::to_string(getpid());
  File file{open(temp.c_str(),
                 O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)};
  if (file.fd < 0) throw Miss{};
  Text rest = w.data;
  while (!rest.empty()) {
    auto n = write(file.fd, rest.data(), rest.size());
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    rest.remove_prefix(n);
  }
  bool published = rest.empty() && link(temp.c_str(), path.c_str()) == 0;
  unlink(temp.c_str());
  if (!published) throw Miss{};
} catch (const Miss&) {
  throw Error("E_ARTIFACT",
              "cannot publish package, check size and use a new output path");
}

void ModuleBundle::open_file(const string& path) try {
  File file{open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
  auto bytes = read_private(file.fd);
  Reader r{bytes};
  if (r.take(4) != "SJP1") throw Miss{};
  uint32_t build;
  uint64_t check;
  r.pod(build);
  r.pod(check);
  if (build != version || checksum(r.data) != check) throw Miss{};
  r.field(entry);
  r.field(search);
  while (!r.data.empty()) {
    string name, body;
    r.field(name);
    r.field(body);
    if (records.size() >= 513 || name.empty() ||
        name.find('\0') != string::npos || name.starts_with('/') ||
        name == ".." || name.starts_with("../") || normalize(name) != name ||
        !records.emplace(std::move(name), std::move(body)).second)
      throw Miss{};
  }
  if (!contains(entry)) throw Miss{};
  reading = true;
} catch (const Miss&) {
  throw Error("E_ARTIFACT",
              "expected a trusted private package from this frontend build");
}
}  // namespace sj
