#include "extras.hpp"

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <regex.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "imports.hpp"
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#include <crt_externs.h>
#else
extern char** environ;
#endif
namespace sj {
using std::string;
namespace {
constexpr ExtraSpec extra[] = {
    {"kmp_count", 2, 2, "kmp", "count"},
    {"kmp_search", 2, 2, "kmp", "search"},
    {"kmp_search_from", 3, 3, "kmp", "search_from"},
    {"kmp_prefix", 1, 1, "kmp", "kmp_prefix"},
    {"kmp_bytes", 1, 1, "kmp", "bytes_of"},
    {"kmp_build", 1, 1, "kmp", "build_prefix_bytes"},
    {"kmp_search_bytes", 3, 3, "kmp", "search_bytes"},
    {"kmp_count_bytes", 3, 3, "kmp", "count_bytes"},
    {"kmp_search_bytes_from", 4, 4, "kmp", "search_bytes_from"},
    {"sha256_hex", 1, 1, "crypto", "sha256_hex"},
    {"md5_hex", 1, 1, "crypto", "md5_hex"},
    {"random_bytes", 1, 1, "crypto", "random_bytes"},
    {"base64_encode", 1, 1, "crypto", "base64_encode"},
    {"base64_decode", 1, 1, "crypto", "base64_decode"},
    {"url_encode", 1, 1, "url", "encode"},
    {"url_decode", 1, 1, "url", "decode"},
    {"json_stringify_exact", 1, 1, "json", "stringify_exact"},
    {"now_us", 0, 0, "time", "now_us"},
    {"__regex", 2, 2},
    {"regex_match", 2, 2},
    {"regex_search", 2, 2},
    {"regex_index", 2, 2},
    {"regex_find", 2, 2},
    {"regex_replace", 3, 3},
    {"regex_split", 2, 2},
    {"asm", 1, 5},
    {"file_stat", 1, 1, "fs", "stat", "read"},
    {"list_dir", 1, 1, "fs", "list", "read"},
    {"path_exists", 1, 1, "fs", "exists", "read"},
    {"make_dir", 1, 1, "fs", "mkdir", "write"},
    {"remove_dir", 1, 1, "fs", "rmdir", "write"},
    {"remove_file", 1, 1, "fs", "remove", "write"},
    {"rename_file", 2, 2, "fs", "rename", "write"},
    {"env_get", 1, 1, "os", "getenv", "env"},
    {"env_set", 2, 2, "os", "setenv", "env"},
    {"env_all", 0, 0, "os", "env", "env"},
    {"getpid", 0, 0, "os", "getpid"},
    {"getcwd", 0, 0, "os", "getcwd"},
    {"chdir", 1, 1, "os", "chdir", "read"},
    {"proc_start", 1, 3, "os", "start", "process"},
    {"proc_spawn", 1, 3, "os", "spawn", "process"},
    {"proc_wait", 1, 2, "os", "wait_pid", "process"},
    {"proc_wait_handle", 1, 2, "os", "wait", "process"},
    {"proc_kill_handle", 1, 2, "os", "kill", "process"},
    {"fd_write", 2, 2, "os", "fd_write", "process"},
    {"fd_read", 1, 2, "os", "fd_read", "process"},
    {"fd_close", 1, 1, "os", "fd_close", "process"}};
[[noreturn]] void invalid(const char* msg) {
  throw ValueError("E_ARGUMENT", msg);
}
struct Fd {
  int fd;
  ~Fd() {
    if (fd >= 0) close(fd);
  }
};
string hex(const unsigned char* bytes, size_t n) {
  static constexpr char digits[] = "0123456789abcdef";
  string out(n * 2, '0');
  for (size_t i = 0; i < n; i++) {
    out[i * 2] = digits[bytes[i] >> 4];
    out[2 * i + 1] = digits[bytes[i] & 15];
  }
  return out;
}
string digest(Text input, bool sha256) {
  unsigned char bytes[64]{};
#ifdef __APPLE__
  if (sha256)
    CC_SHA256(input.data(), CC_LONG(input.size()), bytes);
  else
    CC_MD5(input.data(), CC_LONG(input.size()), bytes);
#else
  // Prefer the small system checksum library when available. The host
  // can select the OpenSSL provider explicitly at build time.
#if defined(__linux__) && !defined(SJ_OPENSSL_ONLY)
  using Checksum = char* (*)(const unsigned char*, size_t, char*);
  static void* md =
      std::getenv("OPENSSL_CONF") || std::getenv("OPENSSL_MODULES")
          ? nullptr
          : dlopen("libmd.so.0", RTLD_NOW | RTLD_LOCAL);
  if (md) {
    static auto md5 = reinterpret_cast<Checksum>(dlsym(md, "MD5Data"));
    static auto sha = reinterpret_cast<Checksum>(dlsym(md, "SHA256Data"));
    if (auto sum = sha256 ? sha : md5) {
      char result[65];
      if (!sum(reinterpret_cast<const unsigned char*>(input.data()),
               input.size(), result))
        throw ValueError("E_PROVIDER", "system digest failed");
      return result;
    }
  }
#endif
  // Keep the provider out of the startup path. Never implement cryptographic
  // primitives here.
  using Digest = int (*)(void*, const char*, const char*, const void*, size_t,
                         unsigned char*, size_t*);
  static Digest calculate = [] {
    auto handle = dlopen("libcrypto.so.3", RTLD_NOW | RTLD_LOCAL);
    return handle ? reinterpret_cast<Digest>(dlsym(handle, "EVP_Q_digest"))
                  : nullptr;
  }();
  size_t length = 0;
  if (!calculate ||
      !calculate(nullptr, sha256 ? "SHA256" : "MD5", nullptr, input.data(),
                 input.size(), bytes, &length) ||
      length != (sha256 ? 32u : 16u))
    throw ValueError("E_PROVIDER",
                     "digest unavailable in system OpenSSL 3 provider");
#endif
  return hex(bytes, sha256 ? 32 : 16);
}
string transform(Text op, Text data) {
  string result;
  static constexpr Text alphabet =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  if (op == "base64_encode") {
    unsigned bits = 0, acc = 0;
    for (unsigned char c : data) {
      acc = (acc << 8) | c;
      bits += 8;
      while (bits >= 6) {
        bits -= 6;
        result += alphabet[(acc >> bits) & 63];
      }
    }
    if (bits) result += alphabet[(acc << (6 - bits)) & 63];
    while (result.size() % 4) result += '=';
  } else if (op == "base64_decode") {
    if (data.size() % 4) invalid("invalid Base64 length");
    unsigned bits = 0, acc = 0, pad = 0;
    while (data.ends_with('=')) {
      data.remove_suffix(1);
      ++pad;
    }
    if (pad > 2) invalid("invalid Base64 padding");
    for (char c : data) {
      auto v = alphabet.find(c);
      if (v == Text::npos) invalid("invalid Base64 character");
      acc = (acc << 6) | unsigned(v);
      bits += 6;
      if (bits >= 8) {
        bits -= 8;
        result += char(acc >> bits);
      }
    }
    if ((acc & ((1u << bits) - 1)) != 0) invalid("nonzero Base64 padding bits");
  } else if (op == "url_encode") {
    constexpr char digits[] = "0123456789ABCDEF";
    for (unsigned char c : data) {
      if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
          (c >= 'A' && c <= 'Z') || Text("-_.~").find(c) != Text::npos)
        result += c;
      else {
        result += '%';
        result += digits[c >> 4];
        result += digits[c & 15];
      }
    }
  } else {
    for (size_t i = 0; i < data.size(); ++i) {
      if (data[i] != '%') {
        result += data[i];
        continue;
      }
      if (data.size() - i < 3) invalid("incomplete percent escape");
      unsigned x = 0;
      auto p = data.data() + i + 1;
      if (std::from_chars(p, p + 2, x, 16).ptr != p + 2)
        invalid("invalid percent escape");
      result += char(x);
      i += 2;
    }
  }
  return result;
}
Value search(Runtime& vm, Text op, Args a) {
  auto& h = vm.h;
  auto bytes = [&](Value v) {
    if (h.kind(v) == Kind::String) return string(h.as_string(v));
    string s;
    s.reserve(h.size(v));
    for (size_t i = 0; i < h.size(v); ++i) {
      auto b = h.as_uint(h.at(v, i));
      if (b > 255) invalid("expected a byte array");
      s += char(b);
    }
    return s;
  };
  auto text = bytes(a[0]);
  if (op == "kmp_bytes") {
    auto out = h.typed_array("u8_array", text.size());
    for (size_t i = 0; i < text.size(); ++i)
      h.put(out, i, h.integer((unsigned char)text[i]));
    return out;
  }
  bool build = a.size() == 1;
  auto pattern = build ? text : bytes(a[1]);
  if (pattern.size() > 8 * 1024 * 1024) invalid("pattern too large");
  std::vector<uint32_t> pi(pattern.size());
  if (!build && op.find("bytes") != Text::npos) {
    if (h.size(a[2]) != pattern.size()) invalid("wrong prefix table length");
    for (size_t i = 0; i < pi.size(); ++i) {
      auto k = h.as_uint(h.at(a[2], i));
      if (k > i) invalid("invalid prefix table");
      pi[i] = k;
    }
  } else
    for (size_t i = 1, j = 0; i < pattern.size(); ++i) {
      while (j && pattern[j] != pattern[i]) j = pi[j - 1];
      if (pattern[i] == pattern[j]) ++j;
      pi[i] = j;
    }
  if (build) {
    auto out = h.typed_array("int_array", pi.size());
    for (size_t i = 0; i < pi.size(); ++i) h.put(out, i, h.integer(pi[i]));
    return out;
  }
  bool count = op.starts_with("kmp_count");
  size_t start = op.ends_with("_from") ? h.as_uint(a.back()) : 0;
  int64_t total = 0;
  if (!pattern.empty())
    for (size_t i = start, j = 0; i < text.size(); ++i) {
      if (!(i & 4095)) vm.tick();
      while (j && text[i] != pattern[j]) j = pi[j - 1];
      if (text[i] == pattern[j] && ++j == pattern.size()) {
        if (!count) return h.integer(i + 1 - j);
        ++total;
        j = pi[j - 1];
      }
    }
  return h.integer(count ? total : -1);
}
Value regex_call(Runtime& vm, Text op, Args a) {
  Heap& h = vm.h;
  Text pattern, flags;
  if (h.opaque_kind(a[0]) == 10001) {
    auto full = h.as_string(h.payload(a[0]));
    auto end = full.rfind('/');
    pattern = full.substr(1, end - 1);
    flags = full.substr(end + 1);
  } else
    pattern = h.as_string(a[0]);
  if (op == "__regex") flags = h.as_string(a[1]);
  if (flags.find_first_not_of("igm") != Text::npos || pattern.size() > 8192 ||
      pattern.find('\0') != Text::npos)
    invalid("invalid regex flags or pattern");
  regex_t re{};
  if (regcomp(&re, string(pattern).c_str(),
              REG_EXTENDED | (flags.find('i') != Text::npos ? REG_ICASE : 0) |
                  (flags.find('m') != Text::npos ? REG_NEWLINE : 0)))
    throw ValueError("E_REGEX", "invalid regular expression");
  struct Release {
    regex_t* re;
    ~Release() { regfree(re); }
  } guard{&re};
  if (op == "__regex")
    return h.opaque(10001,
                    h.string("/" + string(pattern) + "/" + string(flags)));
  string s(h.as_string(a[1]));
  if (s.find('\0') != string::npos) invalid("NUL in regex text");
  bool split = op == "regex_split", replace = op == "regex_replace";
  auto out = split ? h.array() : Value{};
  string dest;
  size_t pos = 0, copy = 0;
  while (pos <= s.size()) {
    vm.tick();
    regmatch_t m[10]{};
    int rc = regexec(&re, s.c_str() + pos, 10, m, pos ? REG_NOTBOL : 0);
    if (rc == REG_NOMATCH) break;
    if (rc) throw ValueError("E_REGEX", "regex matching failed");
    size_t start = pos + m[0].rm_so, end = pos + m[0].rm_eo;
    if (op == "regex_match") return h.boolean(start == 0 && end == s.size());
    if (op == "regex_search") return h.boolean(true);
    if (op == "regex_index") return h.integer(start);
    if (op == "regex_find") return h.string(Text(s).substr(start, end - start));
    if (split) h.push(out, h.string(Text(s).substr(copy, start - copy)));
    if (replace) {
      dest.append(s, copy, start - copy);
      auto r = h.as_string(a[2]);
      for (size_t i = 0; i < r.size(); ++i) {
        if (r[i] == '$' && i + 1 < r.size() && r[i + 1] >= '0' &&
            r[i + 1] <= '9') {
          auto cap = m[r[++i] - '0'];
          if (cap.rm_so >= 0)
            dest.append(s, pos + cap.rm_so, cap.rm_eo - cap.rm_so);
        } else
          dest += r[i];
        if (dest.size() > 16 * 1024 * 1024)
          throw ValueError("E_OUTPUT_LIMIT", "regex output too large");
      }
    }
    copy = end;
    pos = end + (start == end);
    if (replace && flags.find('g') == Text::npos) break;
  }
  if (split) {
    h.push(out, h.string(Text(s).substr(copy)));
    return out;
  }
  if (replace) {
    dest.append(s, copy);
    return h.string(dest);
  }
  if (op == "regex_find") return {};
  if (op == "regex_index") return h.integer(-1);
  return h.boolean(false);
}
int directory(const string& root, const string& path) {
  return path == root ? open(root.c_str(),
                             O_CLOEXEC | O_NOFOLLOW | O_RDONLY | O_DIRECTORY)
                      : open_in_root(root, path, O_RDONLY | O_DIRECTORY);
}
Value files(Runtime& vm, Text op, Args a) {
  auto& h = vm.h;
  auto& root = vm.cfg.root;
  auto file = h.as_string(a[0]);
  auto path = vm.cfg.resolve(file, vm.current_dir());
  if (op == "list_dir" || op == "chdir") {
    auto fd = directory(root, path);
    if (fd < 0) throw ValueError("E_FILE", "cannot open directory");
    if (op == "chdir") {
      close(fd);
      vm.task_dir = path;
      return h.integer(0);
    }
    DIR* d = fdopendir(fd);
    if (!d) {
      close(fd);
      throw ValueError("E_FILE", "cannot enumerate directory");
    }
    auto close_dir = [](DIR* dir) { closedir(dir); };
    std::unique_ptr<DIR, decltype(close_dir)> guard(d, close_dir);
    auto out = h.array();
    while (auto entry = readdir(d)) {
      Text name(entry->d_name);
      if (name != "." && name != "..") h.push(out, h.string(name));
    }
    return out;
  }
  if (op == "file_stat" || op == "path_exists") {
    Fd fd{path == root ? directory(root, path)
                       : open_in_root(root, path, O_RDONLY)};
    struct stat st{};
    bool found = fd.fd >= 0 && !fstat(fd.fd, &st);
    if (op == "path_exists") return h.boolean(found);
    if (!found) throw ValueError("E_FILE", "stat failed");
    auto obj = h.object();
    h.set(obj, "size", h.integer(st.st_size));
    h.set(obj, "mtime", h.integer(st.st_mtime));
    h.set(obj, "is_dir", h.boolean(S_ISDIR(st.st_mode)));
    h.set(obj, "is_file", h.boolean(S_ISREG(st.st_mode)));
    return obj;
  }
  if (path == root) throw ValueError("E_FILE", "cannot change task root");
  Fd base{directory(root, parent(path))};
  if (base.fd < 0) throw ValueError("E_FILE", "cannot open parent");
  auto name = basename_of(path);
  int rc;
  if (op == "rename_file") {
    auto target = vm.cfg.resolve(h.as_string(a[1]), vm.current_dir());
    if (target == root) throw ValueError("E_FILE", "cannot replace task root");
    Fd dest{directory(root, parent(target))};
    if (dest.fd < 0) throw ValueError("E_FILE", "cannot open destination");
    vm.effect(op, file, "started");
    rc = renameat(base.fd, name.c_str(), dest.fd, basename_of(target).c_str());
  } else {
    vm.effect(op, file, "started");
    rc = op == "make_dir" ? mkdirat(base.fd, name.c_str(), 0700)
                          : unlinkat(base.fd, name.c_str(),
                                     op == "remove_dir" ? AT_REMOVEDIR : 0);
  }
  vm.effect(op, file, rc ? "unknown" : "completed");
  if (rc) throw ValueError("E_FILE", "filesystem operation failed");
  return h.integer(rc);
}
}  // namespace
std::span<const ExtraSpec> extra_specs() { return extra; }
bool validate_extra(Text name, int count) {
  for (auto& b : extra)
    if (b.name == name) return count < 0 || (count >= b.min && count <= b.max);
  return false;
}
Value extra_builtin(Runtime& vm, Text n, Args a) {
  Heap& h = vm.h;
  for (auto& b : extra)
    if (b.name == n && !b.perm.empty()) {
      vm.authorize(b.perm);
      break;
    }
  if (n.starts_with("kmp_")) return search(vm, n, a);
  if (n == "__regex" || n.starts_with("regex_")) return regex_call(vm, n, a);
  if (n == "md5_hex" || n == "sha256_hex") {
    if (h.kind(a[0]) == Kind::Array) {
      auto bytes = h.borrow_bytes(a[0]);
      Text data(reinterpret_cast<const char*>(bytes.data()), bytes.size());
      return h.string(digest(data, n == "sha256_hex"));
    }
    return h.string(digest(h.as_string(a[0]), n == "sha256_hex"));
  }
  if (n.starts_with("base64_") || n.starts_with("url_"))
    return h.string(transform(n, h.as_string(a[0])));
  if (n == "json_stringify_exact") return json_encode(h, a[0], false);
  if (n == "random_bytes") {
    size_t size = h.as_uint(a[0]);
    if (size > 1024 * 1024) invalid("too many random bytes");
    string data(size, '\0');
    arc4random_buf(data.data(), size);
    return h.string(data);
  }
  if (n == "asm") return arm_eval(h, a);
  if (n == "getpid") return h.integer(getpid());
  if (n == "getcwd") return h.string(vm.current_dir());
  if (n == "now_us")
    return h.integer(std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count());
  if (n.starts_with("proc_") || n.starts_with("fd_"))
    return process_handle(vm, n, a);
  if (n == "env_all") {
    auto obj = h.object();
#ifdef __APPLE__
    auto data = *_NSGetEnviron();
#else
    auto data = environ;
#endif
    for (; data && *data; ++data) {
      Text e = *data;
      auto i = e.find('=');
      if (i != Text::npos)
        h.set(obj, e.substr(0, i), h.string(e.substr(i + 1)));
    }
    for (auto& [k, v] : vm.env_changes) h.set(obj, k, h.string(v));
    return obj;
  }
  if (n == "env_get" || n == "env_set") {
    string key(h.as_string(a[0]));
    if (key.empty() || key.find('=') != string::npos ||
        key.find('\0') != string::npos)
      invalid("invalid environment key");
    if (n == "env_set") {
      auto v = h.as_string(a[1]);
      if (v.find('\0') != Text::npos) invalid("invalid environment value");
      vm.env_changes[key] = v;
      return h.integer(0);
    }
    if (auto it = vm.env_changes.find(key); it != vm.env_changes.end())
      return h.string(it->second);
    auto p = getenv(key.c_str());
    return p ? h.string(p) : Value{};
  }
  return files(vm, n, a);
}
}  // namespace sj
