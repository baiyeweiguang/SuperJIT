#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <thread>

#include "extras.hpp"
#include "functions.hpp"
#include "imports.hpp"
#include "numbers.hpp"
#include "runtime.hpp"
#include "tasks.hpp"

namespace sj {
using std::string;
using std::to_string;

namespace {
struct Spec {
  Text name;
  int min, max;
  Text module = "", member = "";
};
constexpr Spec builtins[] = {{"http_get", 1, 2, "http", "get"},
                             {"http_post", 2, 3, "http", "post"},
                             {"print", 0, 65535},
                             {"arg", 0, 1},
                             {"str_arg", 0, 0},
                             {"assert", 1, 2},
                             {"len", 1, 1},
                             {"str", 1, 1},
                             {"typeof", 1, 1},
                             {"json_parse", 1, 1, "json", "parse"},
                             {"json_stringify", 1, 1, "json", "stringify"},
                             {"map", 0, 65534, "map", "create"},
                             {"map_get", 2, 2, "map", "get"},
                             {"map_has", 2, 2, "map", "has"},
                             {"map_delete", 2, 2, "map", "delete"},
                             {"object_merge", 2, 2},
                             {"map_set", 3, 3, "map", "set"},
                             {"map_keys", 1, 1, "map", "keys"},
                             {"map_values", 1, 1, "map", "values"},
                             {"seq_get", 2, 2},
                             {"seq_get_opt", 2, 2},
                             {"str_slice", 3, 3},
                             {"str_count", 2, 2},
                             {"str_replace", 3, 3},
                             {"str_contains", 2, 2},
                             {"str_index_of", 2, 2},
                             {"array", 2, 2},
                             {"push", 2, 2},
                             {"now_ms", 0, 0, "time", "now_ms"},
                             {"monotonic_ms", 0, 0, "time", "monotonic_ms"},
                             {"sleep_ms", 1, 1, "time", "sleep_ms"},
                             {"read_file", 1, 1, "fs", "read"},
                             {"write_file", 2, 2, "fs", "write"},
                             {"append_file", 2, 2, "fs", "append"},
                             {"path_join", 1, 256, "path", "join"},
                             {"path_basename", 1, 1, "path", "basename"},
                             {"path_dirname", 1, 1, "path", "dirname"},
                             {"path_normalize", 1, 1, "path", "normalize"},
                             {"path_extname", 1, 1, "path", "extname"},
                             {"path_is_abs", 1, 1, "path", "is_absolute"},
                             {"proc_run", 1, 3, "os", "run"},
                             {"platform", 0, 0, "os", "platform"},
                             {"cwd", 0, 0, "os", "cwd"},
                             {"pid", 0, 0, "os", "pid"}};
struct Fd {
  int fd;
  ~Fd() {
    if (fd >= 0) close(fd);
  }
};
// Keep the file growth buffer off every other builtin and suspended fiber.
[[gnu::noinline]] Value file_call(Runtime& r, Text op, Args a) {
  bool read_only = op == "read_file";
  r.authorize(read_only ? "read" : "write");
  Heap& h = r.h;
  auto file = h.as_string(a[0]);
  auto resolved = r.cfg.resolve(file, r.current_dir(), !read_only);
  auto data = read_only ? Text{} : h.as_string(a[1]);
  int flags = read_only
                  ? O_RDONLY
                  : (O_WRONLY | O_CREAT | (op == "append_file" ? O_APPEND : 0));
  if (!read_only) r.effect(op, file, "started");
  Fd f{open_in_root(r.cfg.root, resolved, flags)};
  struct stat st{};
  if (f.fd < 0 || fstat(f.fd, &st) < 0 || !S_ISREG(st.st_mode)) {
    if (!read_only) r.effect(op, file, "unknown");
    throw ValueError("E_FILE", "cannot open " + string(file));
  }
  if (read_only) {
    if (st.st_size < 0 || uint64_t(st.st_size) > r.cfg.read_bytes)
      throw ValueError("E_FILE", "input exceeds per-file read limit");
    // The common case reads straight into the value heap. Accommodate
    // short reads, concurrent truncation, and files that grow after stat.
    r.prepare_allocation(size_t(st.st_size));
    auto [value, buffer] = h.new_string(size_t(st.st_size));
    size_t used = 0;
    while (used < buffer.size()) {
      auto n = read(f.fd, buffer.data() + used,
                    std::min<size_t>(buffer.size() - used, 65536));
      if (n < 0 && errno == EINTR) continue;
      if (n < 0) throw ValueError("E_FILE", "read failed");
      if (!n) return h.string(Text(buffer.data(), used));
      used += size_t(n);
      r.tick();
    }
    string contents;
    char buf[8192];
    for (;;) {
      auto n = read(f.fd, buf, sizeof(buf));
      if (n < 0 && errno == EINTR) continue;
      if (n < 0) throw ValueError("E_FILE", "read failed");
      if (!n) break;
      if (contents.empty()) contents.assign(buffer.data(), used);
      if (size_t(n) > r.cfg.read_bytes - contents.size())
        throw ValueError("E_FILE", "input exceeds per-file read limit");
      contents.append(buf, n);
      r.tick();
    }
    return contents.empty() ? value : h.string(contents);
  }
  if (op == "write_file" && ftruncate(f.fd, 0) != 0) {
    r.effect(op, file, "unknown");
    throw ValueError("E_FILE", "cannot truncate output");
  }
  auto total = data.size();
  while (!data.empty()) {
    auto n = write(f.fd, data.data(), data.size());
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) {
      r.effect(op, file, "unknown");
      throw ValueError("E_FILE", "partial write possible");
    }
    data.remove_prefix(n);
  }
  r.effect(op, file, "completed");
  return h.integer(total);
}
}  // namespace
// Generate discovery information from the same table the linker uses.
string describe_tools(const Config& config, const Unit* app) {
  string result = R"({"tools":[)";
  auto add = [&](Text name, Text kind, int minimum, int maximum,
                 Text permission = {}, Text module = {}, Text member = {}) {
    if (result.back() != '[') result += ',';
    result += R"({"name":)" + quote(name) + R"(,"kind":)" + quote(kind) +
              R"(,"min_args":)" + to_string(minimum) + R"(,"max_args":)" +
              (maximum < 0 ? "null" : to_string(maximum));
    if (!module.empty())
      result += R"(,"module":)" + quote("std/" + string(module)) +
                R"(,"member":)" + quote(member);
    if (kind == "builtin") {
      bool available = permission.empty() || config.permits(permission);
      result += R"(,"permitted":)" + string(available ? "true" : "false");
      if (!permission.empty()) result += R"(,"requires":)" + quote(permission);
    }
    result += '}';
  };
  for (auto& b : builtins) {
    Text perm;
    if (b.module == "fs") perm = b.name == "read_file" ? "read" : "write";
    if (b.module == "http") perm = "net";
    if (b.name == "proc_run") perm = "process";
    add(b.name, "builtin", b.min, b.max, perm, b.module, b.member);
  }
  for (auto& b : numeric_specs()) add(b.name, "builtin", b.min, b.max);
  for (auto& b : task_specs()) {
    if (b.name == "sleep_ms") continue;
    bool net = b.name.starts_with("tcp_") || b.name.starts_with("sock_") ||
               b.name.starts_with("net_");
    if (net)
      add(b.name, "builtin", b.min, b.max, "net", "net",
          b.name.substr(b.name.find('_') + 1));
    else
      add(b.name, "builtin", b.min, b.max);
  }
  for (auto& b : extra_specs())
    add(b.name, "builtin", b.min, b.max, b.perm, b.module, b.member);
  for (auto& [name, t] : config.tools) add(name, "host", t.arity, t.arity);
  if (app)
    for (auto& [name, index] : app->symbols) {
      auto& f = app->module.functions[index];
      add(name, "call", f.min_arity, f.variadic ? -1 : int(f.arity));
    }
  return result + "]}";
}

bool validate_builtin(Text name, int count, BuiltinGroup* group) {
  auto found = [&](BuiltinGroup resolved) {
    if (group) *group = resolved;
    return true;
  };
  for (auto& b : builtins)
    if (name == b.name)
      return (count < 0 || (count >= b.min && count <= b.max)) &&
             found(BuiltinGroup::Core);
  if (validate_numeric(name, count)) return found(BuiltinGroup::Numeric);
  if (validate_task(name, count)) return found(BuiltinGroup::Task);
  return validate_extra(name, count) && found(BuiltinGroup::Extra);
}
string std_symbol(Text mod, Text name) {
  if (!mod.starts_with("std/") || mod.size() <= 4) return {};
  for (auto& b : builtins)
    if (mod.substr(4) == b.module &&
        (name.empty() || name == b.member || name == b.name))
      return string(b.name);
  for (auto& b : extra_specs())
    if (mod.substr(4) == b.module &&
        (name.empty() || name == b.name || name == b.member))
      return string(b.name);
  if (mod == "std/net") {
    for (auto& b : task_specs()) {
      if (!b.name.starts_with("tcp_") && !b.name.starts_with("net_") &&
          !b.name.starts_with("sock_"))
        continue;
      if (name.empty() || b.name == name ||
          b.name.substr(b.name.find('_') + 1) == name)
        return string(b.name);
    }
  }
  if (mod == "std/http") {
    if (name == "get_timeout") return "http_get";
    if (name == "post_timeout") return "http_post";
  }
  if (mod == "std/map") {
    if (name == "new_map") return "map";
    if (name == "remove") return "map_delete";
  }
  if (mod == "std/kmp" && name == "prefix_function") return "kmp_prefix";
  if (mod == "std/os") {
    if (name == "run_args" || name == "run_full") return "proc_run";
    if (name == "start_args") return "proc_start";
    if (name == "sleep") return "sleep_ms";
  }
  return {};
}
Value Runtime::method(Text name, Args a) {
  if (name == "push" && a.size() >= 2) {
    for (auto v : a.subspan(1)) h.push(a[0], v);
    return h.integer(h.size(a[0]));
  }
  if (name == "includes" && a.size() == 2) return builtin("str_contains", a);
  if (name == "slice" && a.size() == 3) return builtin("seq_slice", a);
  if (name == "get" && a.size() == 2) return builtin("map_get", a);
  if (name == "set" && a.size() == 3) return builtin("map_set", a);
  if (name == "has" && a.size() == 2) return builtin("map_has", a);
  throw ValueError("E_METHOD", "unknown method or arity " + string(name));
}
Value Runtime::builtin(Text n, Args a, BuiltinGroup group) {
  switch (group) {
    case BuiltinGroup::Numeric:
      return numeric_builtin(*this, n, a);
    case BuiltinGroup::Task:
      return task_builtin(n, a);
    case BuiltinGroup::Extra:
      return extra_builtin(*this, n, a);
    default:
      break;
  }
  if (auto f =
          group == BuiltinGroup::Dynamic ? cfg.tools.find(n) : cfg.tools.end();
      f != cfg.tools.end()) {
    auto arr = h.array();
    for (auto v : a) h.push(arr, v);
    auto input_json = json_stringify(h, arr, opt.max_output);
    string raw;
    effect("tool", n, "started");
    try {
      raw = f->second.callback(input_json);
    } catch (const std::exception& e) {
      effect("tool", n, "unknown");
      throw ValueError("E_TOOL", e.what());
    }
    effect("tool", n, "completed");
    return json_parse(h, raw);
  }
  if (n == "arg") {
    auto i = a.empty() ? 0 : h.as_uint(a[0]);
    return i < h.size(args) ? h.at(args, i) : Value{};
  }
  if (n == "str_arg") return str_arg;
  if (n == "print") {
    for (size_t j = 0; j < a.size(); ++j) {
      if (j) write(" ");
      write(format(h, a[j]));
    }
    write("\n");
    return {};
  }
  if (n == "now_ms")
    return h.integer(std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count());
  if (n == "monotonic_ms")
    return h.integer(std::chrono::duration_cast<std::chrono::milliseconds>(
                         Clock::now().time_since_epoch())
                         .count());
  if (n == "cwd") return h.string(current_dir());
  if (n == "pid") return h.integer(getpid());
#ifdef __APPLE__
  if (n == "platform") return h.string("darwin");
#else
  if (n == "platform") return h.string("linux");
#endif
  auto key = [&](Value val) -> string {
    auto kind = h.kind(val);
    if (kind == Kind::String) return string(h.as_string(val));
    if (kind == Kind::Int || kind == Kind::I64 || kind == Kind::U64)
      return json_stringify(h, val);
    throw ValueError("E_TYPE", "expected integer or string key");
  };
  if (n == "object_merge") {
    auto out = h.object();
    for (auto src : a)
      for (size_t i = 0; i < h.size(src); ++i)
        h.set(out, h.as_string(h.key_at(src, i)), h.value_at(src, i));
    return out;
  }
  if (n == "map") {
    if (a.size() % 2) throw ValueError("E_ARITY", "map expects pairs");
    auto o = h.object();
    for (size_t i = 0; i < a.size(); i += 2) h.set(o, key(a[i]), a[i + 1]);
    return o;
  }
  auto extension = [&]() -> Value {
    if (validate_numeric(n, -1)) return numeric_builtin(*this, n, a);
    if (validate_task(n, -1)) return task_builtin(n, a);
    if (validate_extra(n, -1)) return extra_builtin(*this, n, a);
    throw ValueError("E_NAME", "unknown builtin " + string(n));
  };
  if (a.empty()) return extension();
  auto x = a[0];
  if (n == "assert") {
    if (!truth(h, x))
      throw ValueError("E_ASSERT",
                       a.size() == 2 ? format(h, a[1]) : "assertion failed");
    return x;
  }
  if (n == "len") {
    if (h.raw(x) && h.array_type(x) == "raw_ptr")
      throw ValueError("E_TYPE", "raw_ptr has no length");
    return h.integer(h.size(x));
  }
  if (n == "typeof" && h.opaque_kind(x) == instance_kind) {
    auto payload = h.payload(x);
    return h.string(owner(payload)
                        .unit->module.classes.at(h.as_uint(h.at(payload, 1)))
                        .name);
  }
  if (n == "typeof")
    if (auto t = task_type(x); !t.empty()) return h.string(t);
  if (n == "typeof")
    return h.kind(x) == Kind::Array ? h.string(h.array_type(x))
                                    : h.string(type_name(h, x));
  if (n == "str") return h.string(format(h, x, true));
  if (n == "json_parse") return json_parse_string(h, x);
  if (n == "json_stringify") return json_encode(h, x, true);
  if (n == "map_get") return h.get(x, key(a[1]));
  if (n == "map_delete") return h.boolean(h.erase(x, key(a[1])));
  if (n == "map_has") return h.boolean(h.has(x, key(a[1])));
  if (n == "map_set") {
    h.set(x, key(a[1]), a[2]);
    return a[2];
  }
  if (n == "map_keys" || n == "map_values") {
    bool keys = n == "map_keys";
    size_t count = h.size(x);
    auto out = h.filled_array(count, {});
    for (size_t i = 0; i < count; ++i)
      h.put(out, i, keys ? h.key_at(x, i) : h.value_at(x, i));
    return out;
  }
  if (n == "array") {
    bool copy = h.kind(x) == Kind::Array;
    size_t count = copy ? h.size(x) : h.as_uint(x);
    if (count > h.capacity() / sizeof(Value))
      throw ValueError("E_HEAP_LIMIT", "heap limit exceeded");
    prepare_allocation(count * sizeof(Value));
    if (!copy) return h.filled_array(count, a[1]);
    auto out = h.array();
    for (size_t i = 0; i < count; ++i) {
      if (!(i & 4095)) tick();
      h.push(out, h.at(x, i));
    }
    return out;
  }
  if (n == "push") {
    h.push(x, a[1]);
    return h.integer(h.size(x));
  }
  if (n == "seq_get" || n == "seq_get_opt") {
    size_t i = h.as_uint(a[1]);
    if (i >= h.size(x)) {
      if (n == "seq_get_opt") return h.opaque(10000, {});
      throw ValueError("E_BOUNDS", "index out of range");
    }
    return h.kind(x) == Kind::String ? h.string(h.as_string(x).substr(i, 1))
                                     : h.at(x, i);
  }
  if (n == "str_slice") {
    auto str = h.as_string(x);
    auto pos = h.as_uint(a[1]);
    if (pos > str.size())
      throw ValueError("E_BOUNDS", "string offset out of bounds");
    return h.string(str.substr(pos, h.as_uint(a[2])));
  }
  if (n.starts_with("str_") && n != "str_find") {
    auto src = h.as_string(x), needle = h.as_string(a[1]);
    if (n == "str_contains") return h.boolean(src.find(needle) != Text::npos);
    if (n == "str_index_of") {
      auto p = src.find(needle);
      return h.integer(p == Text::npos ? -1 : int64_t(p));
    }
    if (n == "str_count") {
      size_t cnt = 0;
      if (!needle.empty())
        for (auto p = src.find(needle); p != Text::npos;
             p = src.find(needle, p + 1))
          ++cnt;
      return h.integer(cnt);
    }
    auto repl = h.as_string(a[2]);
    if (needle.empty() || needle == repl) return x;
    auto first = src.find(needle);
    if (first == Text::npos) return x;
    // Size the destination before touching it. This avoids an extra
    // geometrically growing, unbudgeted string for large replacements.
    size_t bytes = src.size();
    if (needle.size() != repl.size()) {
      for (auto p = first; p != Text::npos;
           p = src.find(needle, p + needle.size()))
        bytes = bytes - needle.size() + repl.size();
    }
    auto [result, data] = h.new_string(bytes);
    auto out = data.begin();
    for (auto p = first; p != Text::npos; p = src.find(needle)) {
      out = std::copy_n(src.begin(), p, out);
      out = std::copy(repl.begin(), repl.end(), out);
      src.remove_prefix(p + needle.size());
    }
    std::copy(src.begin(), src.end(), out);
    return result;
  }
  if (n == "sleep_ms") {
    if (task_state) return task_builtin(n, a);
    auto ms = h.as_uint(x);
    if (ms > 86400000) throw ValueError("E_RANGE", "sleep exceeds one day");
    std::this_thread::sleep_until(
        std::min(Clock::now() + std::chrono::milliseconds(ms), opt.deadline));
    tick();
    return {};
  }
  if (n == "read_file" || n == "write_file" || n == "append_file")
    return file_call(*this, n, a);
  if (n == "http_get" || n == "http_post") {
    authorize("net");
    effect(n, "", "started");
    try {
      auto v = http_call(*this, n, a);
      effect(n, "", "completed");
      return v;
    } catch (...) {
      effect(n, "", "unknown");
      throw;
    }
  }
  if (n == "proc_run") {
    authorize("process");
    auto cmd = h.as_string(x);
    effect(n, cmd, "started");
    try {
      auto v = run_process(*this, a);
      effect(n, cmd,
             h.as_bool(h.get(v, "timed_out")) ? "unknown" : "completed");
      return v;
    } catch (...) {
      effect(n, cmd, "unknown");
      throw;
    }
  }
  if (n.starts_with("path_") && n != "path_exists") {
    string p(h.as_string(x));
    if (n == "path_join")
      for (auto part : a.subspan(1)) p = join(p, h.as_string(part));
    if (n == "path_is_abs") return h.boolean(p.starts_with('/'));
    if (n == "path_basename") return h.string(basename_of(p));
    if (n == "path_dirname") return h.string(parent(p));
    if (n == "path_extname") {
      auto name = basename_of(p);
      auto i = name.rfind('.');
      return h.string(i == string::npos || i == 0 ? "" : name.substr(i));
    }
    return h.string(normalize(p));
  }
  return extension();
}
}  // namespace sj
