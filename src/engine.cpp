#include <sys/stat.h>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <optional>
#include <set>

#include "imports.hpp"
#include "module_cache.hpp"
#include "runtime.hpp"

namespace sj {
void Function::freeze() {
  size = uint32_t(code.size());
  if (!size || size >= (1u << 23)) return;
  uint32_t extra = 0;
  for (auto i : code)
    if (i.a > 65535 || i.b >= 64 || i.flags >= 4) extra += 2;
  if (extra < size && size + extra < (1u << 24)) {
    packed.resize(size + extra);
    uint32_t tail = size;
    for (uint32_t pc = 0; pc < size; ++pc) {
      auto i = code[pc];
      if (i.a > 65535 || i.b >= 64 || i.flags >= 4) {
        packed[pc] = 255 | (tail << 8);
        packed[tail++] =
            uint32_t(i.op) | (uint32_t(i.flags) << 8) | (uint32_t(i.b) << 16);
        packed[tail++] = i.a;
      } else
        packed[pc] =
            uint32_t(i.op) | (i.flags << 8) | (i.b << 10) | (i.a << 16);
    }
    std::vector<Ins>().swap(code);
  }
  // Absolute restart every 32 PCs bounds random error-location lookup.
  uint32_t blocks = (size + 31) / 32;
  positions.reserve(blocks * 4 + size);
  positions.resize(blocks * 4);
  auto put = [&](uint32_t x) {
    while (x >= 128) {
      positions.push_back(uint8_t(x | 128));
      x >>= 7;
    }
    positions.push_back(uint8_t(x));
  };
  Loc prev;
  for (uint32_t i = 0; i < size; i++) {
    if (!(i % 32)) {
      for (unsigned j = 0; j < 4; j++)
        positions[i / 32 * 4 + j] = uint8_t(positions.size() >> (j * 8));
      prev = Loc{};
    }
    auto delta = [](uint32_t d) { return (d << 1) ^ (0u - (d >> 31)); };
    auto line = delta(locs[i].line - prev.line),
         col = delta(locs[i].column - prev.column);
    // Most instructions stay on this line or advance one line.
    if (line < 4 && col < 63)
      positions.push_back(uint8_t(line * 64 + col));
    else {
      positions.push_back(255);
      put(line);
      put(col);
    }
    prev = locs[i];
  }
  positions.shrink_to_fit();
  std::vector<Loc>().swap(locs);
}
Loc Function::location(size_t pc) const {
  if (positions.empty()) return locs.at(pc);
  uint32_t off = 0;
  for (unsigned j = 0; j < 4; j++)
    off |= uint32_t(positions[pc / 32 * 4 + j]) << (j * 8);
  auto get = [&]() {
    uint32_t v = 0, b = 0;
    for (;;) {
      auto x = positions[off++];
      v |= uint32_t(x & 127) << b;
      if (x < 128) break;
      b += 7;
    }
    return (v >> 1) ^ (0u - (v & 1));
  };
  Loc result;
  for (unsigned j = 0; j <= pc % 32; ++j) {
    auto pair = positions[off++];
    if (pair == 255) {
      result.line += get();
      result.column += get();
    } else {
      auto unzig = [](uint32_t x) { return (x >> 1) ^ (0u - (x & 1)); };
      result.line += unzig(pair >> 6);
      result.column += unzig(pair & 63);
    }
  }
  return result;
}

// Remove key pushes only for compiler-verified distinct static names.
// Nested literals close in stack order. Relocate branch targets once.
static void lower_records(Unit& u, Function& f) {
  if (std::none_of(f.code.begin(), f.code.end(),
                   [](Ins i) { return i.op == Op::Object && i.flags == 4; }))
    return;
  std::vector<uint32_t> keys, dest(f.count() + 1);
  uint32_t n = 0;
  for (size_t pc = 0; pc < f.count(); ++pc) {
    dest[pc] = n;
    auto i = f.code[pc];
    if (i.op == Op::String && i.flags == 4) {
      keys.push_back(i.a);
      continue;
    }
    if (i.op == Op::Object && i.flags == 4) {
      if (!i.a || i.a > 31 || i.a > keys.size())
        throw std::runtime_error("bad record descriptor");
      std::vector<uint32_t> fields(keys.end() - i.a, keys.end());
      keys.resize(keys.size() - i.a);
      i.flags = 1;
      i.b = uint16_t(i.a);
      i.a = uint32_t(u.records.size());
      for (uint32_t j = 0; j < u.records.size(); ++j)
        if (u.records[j] == fields) {
          i.a = j;
          break;
        }
      if (i.a == u.records.size()) u.records.push_back(std::move(fields));
    }
    f.code[n] = i;
    f.locs[n++] = f.locs[pc];
  }
  dest.back() = n;
  f.code.resize(n);
  f.locs.resize(n);
  for (auto& i : f.code)
    if (i.op == Op::Jump || i.op == Op::JumpFalse || i.op == Op::JumpTrue ||
        i.op == Op::Try)
      i.a = dest.at(i.a);
}

using std::string;
using std::to_string;

string quote(Text s) {
  if (!valid_utf8(s)) return "\"<invalid UTF-8>\"";
  string out = "\"";
  constexpr char hex[] = "0123456789abcdef";
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (c < 32) {
      out += "\\u00";
      out += hex[c / 16];
      out += hex[c % 16];
    } else
      out += c;
  }
  out += '"';
  return out;
}
bool Config::permits(Text perm) const {
  for (Text s = allow; !s.empty();) {
    auto p = s.find(',');
    if (s.substr(0, p) == perm) return true;
    if (p == Text::npos) break;
    s.remove_prefix(p + 1);
  }
  return false;
}
struct Engine::Impl {
  Config config;
  ModuleBundle* bundle = nullptr;
  Text relative(Text path) const {
    if (path == config.root)
      throw Error("E_ARTIFACT", "expected a module path");
    return path.substr(config.root == "/" ? 1 : config.root.size() + 1);
  }
  std::unique_ptr<ModuleCache> artifacts;
  std::vector<string> packages;
  std::map<string, std::unique_ptr<Unit>> cache;
  std::set<string> building;
  const Unit* app = nullptr;
  std::unique_ptr<RegionJit> image;
  bool reuse = true, dump_jit = false, dump_ir = false;
  size_t hits = 0, entries = 0, bytecode = 0;
  explicit Impl(string root, string allow)
      : config{canonical(root.empty() ? "." : root), std::move(allow), {}} {}

  const Unit* load(const string& path, bool probe = false) {
    if (auto found = cache.find(path); found != cache.end()) {
      ++hits;
      return found->second.get();
    }
    if (building.size() >= 64 || !building.insert(path).second)
      throw Error("E_CYCLE", "cycle or import depth exceeded", {}, path);
    struct Guard {
      std::set<string>& s;
      const string& p;
      ~Guard() { s.erase(p); }
    } guard{building, path};
    std::optional<string> source;
    if (bundle && bundle->reading) {
      if (bundle->contains(relative(path))) source.emplace();
    } else
      source = read_module(config.root, path);
    if (!source) {
      if (probe) return nullptr;
      throw Error("E_FILE", "cannot open " + path, {}, path);
    }
    auto unit = std::make_unique<Unit>();
    link(*unit, *source, path, true);
    if (cache.size() >= 512 ||
        bytecode + unit->instructions * sizeof(Ins) > 32 * 1024 * 1024)
      throw Error("E_CACHE_LIMIT", "module budget exceeded", {}, path);
    auto p = unit.get();
    bytecode += p->instructions * sizeof(Ins);
    cache.emplace(path, std::move(unit));
    return p;
  }
  void link(Unit& u, Text source, const string& path, bool file) {
    if (!valid_utf8(source))
      throw Error("E_ENCODING", "invalid UTF-8 in module", {}, path);
    if (bundle && bundle->reading)
      u.module = bundle->get(relative(path), path);
    else {
      u.module = artifacts && file ? artifacts->get(source, path)
                                   : compile(source, path);
      if (bundle) bundle->add(relative(path), u.module);
    }
    auto& mod = u.module;
    auto fail = [&](string code, string msg, Loc loc) {
      throw Error(code, msg, loc, path);
    };
    std::map<string, Binding> named;
    std::vector<string> open_std;
    std::map<string, std::pair<const Unit*, string>> spaces;
    for (uint32_t i = 1; i < mod.functions.size(); ++i) {
      auto& f = mod.functions[i];
      if (f.name.starts_with("<")) continue;
      if (!u.symbols.emplace(f.name, i).second)
        fail("E_NAME", "duplicate function " + f.name, {});
      named.emplace(f.name, Binding{&u, i, {}});
    }
    auto exported = [&](const Unit* dep, const string& name,
                        Loc loc) -> Binding {
      for (auto idx : dep->module.exported_globals)
        if (dep->module.globals.at(idx) == name) return {dep, idx, {}, true};
      auto it = dep->symbols.find(name);
      if (it == dep->symbols.end() ||
          !dep->module.functions[it->second].exported)
        fail("E_IMPORT", "unknown export " + name, loc);
      return {dep, it->second, {}};
    };
    for (auto& imp : mod.imports) {
      const Unit* dep = nullptr;
      if (!imp.path.starts_with("std/")) {
        // A missing candidate permits fallback. Permission, syntax and
        // transitive import failures are errors in the selected module.
        const bool bare =
            !imp.path.starts_with('.') && !imp.path.starts_with('/');
        const bool implicit = basename_of(imp.path).find('.') == string::npos;
        if (!implicit && !imp.path.ends_with(".sj") &&
            !imp.path.ends_with(".tj"))
          fail("E_IMPORT", "expected .sj or .tj module", imp.loc);
        auto resolve = [&](const string& dir) -> const Unit* {
          auto p = config.resolve(imp.path, dir);
          if (!implicit) return load(p, true);
          if (auto* found = load(p + ".sj", true)) return found;
          return load(p + ".tj", true);
        };
        if (bare)
          for (const auto& dir : packages)
            if ((dep = resolve(dir))) break;
        if (!dep) dep = resolve(parent(path));
        if (!dep) fail("E_FILE", "cannot open " + imp.path, imp.loc);
        if (std::find(u.deps.begin(), u.deps.end(), dep) == u.deps.end())
          u.deps.push_back(dep);
      } else if (std_symbol(imp.path, "").empty())
        fail("E_IMPORT", "unknown module " + imp.path, imp.loc);
      if (imp.alias.empty() && imp.name.empty()) {
        if (!dep) {
          open_std.push_back(imp.path);
          continue;
        }
        auto expose = [&](const string& name) {
          if (named.contains(name) || spaces.contains(name) ||
              std::find(mod.globals.begin(), mod.globals.end(), name) !=
                  mod.globals.end())
            fail("E_IMPORT", "conflicting name " + name, imp.loc);
          named.emplace(name, exported(dep, name, imp.loc));
        };
        for (auto& [name, idx] : dep->symbols)
          if (dep->module.functions[idx].exported) expose(name);
        for (auto idx : dep->module.exported_globals)
          expose(dep->module.globals.at(idx));
        continue;
      }
      if (named.contains(imp.alias) || spaces.contains(imp.alias))
        fail("E_IMPORT", "conflicting name " + imp.alias, imp.loc);
      if (imp.name.empty()) {
        spaces.emplace(imp.alias, std::pair{dep, imp.path});
        continue;
      }
      if (dep)
        named.emplace(imp.alias, exported(dep, imp.name, imp.loc));
      else {
        auto sym = std_symbol(imp.path, imp.name);
        if (sym.empty())
          fail("E_IMPORT", "unknown export " + imp.name + " in " + imp.path,
               imp.loc);
        named.emplace(imp.alias, Binding{nullptr, 0, sym});
      }
    }
    // Only the in-memory unit has linked operands. Serialized modules
    // keep portable string IDs and are relinked against the current host.
    std::map<uint64_t, uint32_t> slots;
    // Dense string IDs avoid a tree node per literal. Create the table only
    // for modules using strings. Other literal types keep their width tags.
    std::vector<uint32_t> strings;
    auto bind = [&](uint32_t& operand, Binding target) {
      auto [it, added] = slots.try_emplace(operand, u.calls.size());
      if (added) u.calls.push_back(std::move(target));
      operand = it->second;
    };
    for (auto& fn : mod.functions) {
      u.instructions += fn.code.size();
      for (size_t pc = 0; pc < fn.code.size(); pc++) {
        auto& i = fn.code[pc];
        if (i.op == Op::Check) {
          const auto& t = mod.strings[i.a];
          if (t == "int" || t == "i64" || t == "number" || t == "f64")
            i.flags = 1;
        }
        if (i.op == Op::Int && !i.b) {
          auto& data = mod.strings[i.a];
          int64_t n = 0;
          auto r = std::from_chars(data.data(), data.data() + data.size(), n);
          if (r.ec == std::errc{} && n >= -1073741824 && n < 1073741824) {
            i.flags = 1;
            i.a = Value::immediate(int32_t(n)).bits;
          }
        }
        if (i.op == Op::String || i.op == Op::Float ||
            (i.op == Op::Int && !i.flags)) {
          if (i.op == Op::String && !i.b) {
            if (strings.empty()) strings.resize(mod.strings.size());
            auto& slot = strings.at(i.a);
            if (!slot) {
              u.constants.push_back(i);
              slot = uint32_t(u.constants.size());
            }
            i.a = slot - 1;
            continue;
          }
          // The high bits distinguish literal types and widths from one
          // another and from plain, 32-bit call symbol IDs.
          auto key = uint64_t(i.op) << 48 | (uint64_t(i.b) << 32) | i.a;
          auto [slot, added] = slots.try_emplace(key, u.constants.size());
          if (added) u.constants.push_back(i);
          i.a = slot->second;
          continue;
        }
        if (i.op != Op::Call && !(i.op == Op::Function && !i.b)) continue;
        auto& name = mod.strings.at(i.a);
        auto loc = fn.locs.at(pc);
        Binding target;
        if (auto it = named.find(name); it != named.end())
          target = it->second;
        else if (auto sp = spaces.find(name.substr(0, name.find('.')));
                 sp != spaces.end() && name.find('.') != string::npos) {
          auto [dep, lib] = sp->second;
          auto field = name.substr(name.find('.') + 1);
          if (dep)
            target = exported(dep, field, loc);
          else
            target.builtin = std_symbol(lib, field);
        } else {
          for (auto& lib : open_std) {
            auto sym = std_symbol(lib, name);
            if (sym.empty()) continue;
            if (!target.builtin.empty() && sym != target.builtin)
              fail("E_IMPORT", "ambiguous name " + name, loc);
            target.builtin = std::move(sym);
          }
          if (target.builtin.empty()) target.builtin = name;
        }
        if (target.global) {
          // These are live bindings. The requested instance owns
          // the initialized value and can update it on later calls.
          bind(i.a, std::move(target));
          continue;
        }
        if (target.unit) {
          auto& f = target.unit->module.functions[target.index];
          if (i.op == Op::Call && i.flags != 2 &&
              (i.b < f.min_arity || (!f.variadic && i.b > f.arity)))
            fail("E_ARITY", "wrong number of arguments to " + name, loc);
        } else if (auto t = config.tools.find(target.builtin);
                   t != config.tools.end()) {
          if (i.op == Op::Call && i.flags != 2 && i.b != t->second.arity)
            fail("E_ARITY", "wrong number of arguments to " + name, loc);
        } else {
          if (!validate_builtin(target.builtin, -1, &target.group))
            fail("E_NAME",
                 (i.op == Op::Function ? "unknown variable "
                                       : "unknown function ") +
                     name,
                 loc);
          if (i.op == Op::Call && i.flags != 2 &&
              !validate_builtin(target.builtin, i.b))
            fail("E_ARITY", "wrong number of arguments to " + name, loc);
        }
        bind(i.a, std::move(target));
      }
      lower_records(u, fn);
      fn.freeze();
    }
  }
};
Engine::Engine(string root, string allow, const ModuleOptions& modules)
    : impl(std::make_unique<Impl>(std::move(root), std::move(allow))) {
  impl->config.read_bytes = modules.read_bytes;
  impl->reuse = modules.reuse;
  impl->bundle = modules.bundle;
  impl->dump_jit = modules.dump_jit;
  impl->dump_ir = modules.dump_ir;
  if (modules.prejit) {
    impl->image = std::make_unique<RegionJit>();
    impl->image->dump_jit = modules.dump_jit;
    impl->image->dump_ir = modules.dump_ir;
  }
  auto& cfg = impl->config;
  if (!modules.cache_dir.empty() || !modules.cache_socket.empty())
    impl->artifacts = std::make_unique<ModuleCache>(modules.cache_dir, cfg.root,
                                                    modules.cache_socket);
  for (Text path = modules.search_path; !path.empty();) {
    auto end = path.find(':');
    if (end != 0) {
      if (impl->packages.size() == 64)
        throw Error("E_USAGE", "too many package directories");
      impl->packages.push_back(cfg.resolve(path.substr(0, end), cfg.root));
    }
    if (end == Text::npos) break;
    path.remove_prefix(end + 1);
  }
}
Engine::~Engine() = default;
void Engine::preload(const string& path) {
  impl->app = impl->load(impl->config.resolve(path, impl->config.root));
  for (auto& [_, unit] : impl->cache) {
    unit->pinned = true;
    if (impl->image) {
      if (unit->prepared) continue;
      impl->image->prepare(unit->module);
      unit->prepared = impl->image.get();
    }
  }
}
void Engine::tool(string name, unsigned arity, Callback fn) {
  if (!fn || name.empty() || arity > 65535 || validate_builtin(name, -1) ||
      !impl->cache.empty() ||
      !impl->config.tools.emplace(name, Tool{arity, std::move(fn)}).second)
    throw Error("E_TOOL", "register unique tools before preloading");
}
void Engine::append_stats(string& out) const {
  append_counter(out, "{\"modules\":", impl->cache.size());
  append_counter(out, ",\"module_hits\":", impl->hits);
  append_counter(out, ",\"module_code_bytes\":", impl->bytecode);
  append_counter(out, ",\"entry_compiles\":", impl->entries);
  if (impl->artifacts) out += impl->artifacts->stats();
  if (impl->image) {
    append_counter(out, ",\"prepared_regions\":", impl->image->compiles);
    append_counter(out, ",\"prepared_bytes\":", impl->image->bytes);
    append_counter(out, ",\"prepared_mapped_bytes\":", impl->image->mapped);
  }
  out.push_back('}');
}
string Engine::stats() const {
  string out;
  append_stats(out);
  return out;
}
string encode_issue(const Issue& e, Text phase) {
  string out = "{\"phase\":" + quote(phase) + ",\"code\":" + quote(e.code) +
               ",\"message\":" + quote(e.message) +
               ",\"file\":" + quote(e.path) +
               ",\"line\":" + to_string(e.loc.line) +
               ",\"column\":" + to_string(e.loc.column) + ",\"stack\":[";
  for (size_t i = 0; i < e.trace.size(); ++i)
    out += (i ? "," : "") + quote(e.trace[i]);
  return out + "]}";
}
string Engine::request(Text req, Script* script, const Decoded* decoded) {
  // Keep one instance per import within a request. Explicitly preloaded
  // modules retain identity across calls, even with reuse disabled.
  if (!impl->reuse) {
    std::erase_if(impl->cache, [&](const auto& item) {
      if (item.second->pinned) return false;
      impl->bytecode -= item.second->instructions * sizeof(Ins);
      return true;
    });
  }
  string phase = "decode";
  std::optional<Heap> owned;
  const Heap* envelope = decoded ? &decoded->heap : nullptr;
  bool include_stats = true;
  std::unique_ptr<Heap> storage;
  std::unique_ptr<Runtime> rt;
  auto done = [&](bool ok, const string& body) {
    string reply;
    if (script && rt && ok) {
      script->output = std::move(rt->output);
      if (!script->stats) return reply;
      reply.reserve(640);
    } else {
      if (script && rt) script->output = rt->output;
      reply.reserve(body.size() +
                    (rt ? rt->output.size() + rt->effects.size() : 0) +
                    (include_stats ? 704 : 80));
      reply.append(ok ? "{\"ok\":true,\"result\":" : "{\"ok\":false,\"error\":")
          .append(body)
          .append(",\"stdout\":")
          .append(quote(rt ? Text(rt->output) : Text{}))
          .append(",\"effects\":[");
      if (rt) reply += rt->effects;
      reply.push_back(']');
      if (include_stats) reply.append(",\"stats\":");
    }
    if (include_stats) {
      reply.append("{\"cache\":");
      append_stats(reply);
      reply.append(",\"vm\":");
      if (rt)
        rt->append_stats(reply);
      else
        reply.append("{}");
      reply.push_back('}');
    }
    if (!script || !rt || !ok) reply.push_back('}');
    return reply;
  };
  try {
    if (req.size() > 8 * 1024 * 1024)
      throw Error("E_REQUEST", "request too large");
    // A plain CLI invocation has neither an envelope nor field lookups.
    // Keep the same option defaults and VM lifetime as structured requests.
    Value obj{};
    if (decoded) {
      obj = decoded->object;
    } else if (!script || !req.empty()) {
      owned.emplace(
          std::min<size_t>(128 * 1024 * 1024, 4096 + req.size() * 12));
      envelope = &*owned;
      obj = json_parse(*owned, req);
      if (envelope->kind(obj) != Kind::Object)
        throw Error("E_REQUEST", "request object required");
      std::set<Text> keys;
      auto count = envelope->size(obj);
      // Small envelopes need no tree nodes. Bound the quadratic scan.
      for (size_t i = 0; i < count; ++i) {
        auto k = envelope->as_string(envelope->key_at(obj, i));
        if (count <= 8) {
          for (size_t j = 0; j < i; ++j)
            if (k == envelope->as_string(envelope->key_at(obj, j)))
              throw Error("E_REQUEST", "duplicate key " + string(k));
        } else if (!keys.insert(k).second)
          throw Error("E_REQUEST", "duplicate key " + string(k));
      }
    }
    auto has = [&](Text k) { return envelope && envelope->has(obj, k); };
    auto val = [&](Text k) { return envelope->get(obj, k); };
    auto number = [&](Text k, uint64_t d, uint64_t max) {
      auto n = has(k) ? envelope->as_uint(val(k)) : d;
      if (n > max) throw Error("E_REQUEST", "out of range " + string(k));
      return n;
    };
    auto text = [&](Text k, Text def = "") {
      if (!has(k)) return def;
      if (envelope->kind(val(k)) != Kind::String)
        throw Error("E_REQUEST", "expected string for " + string(k));
      return envelope->as_string(val(k));
    };
    auto flag = [&](Text k, bool d = false) {
      return has(k) ? envelope->as_bool(val(k)) : d;
    };
    if (!script) include_stats = flag("stats", true);
    auto op = text("op", "run");
    if (op == "describe")
      return done(true, describe_tools(impl->config, impl->app));
    auto limit = number("heap_bytes", 64 << 20, 512 << 20);
    storage = std::make_unique<Heap>(limit);
    rt = std::make_unique<Runtime>(impl->config, *storage, limit);
    auto& vm = *rt;
    vm.opt.check = flag("check") || op == "check" ||
                   (impl->bundle && !impl->bundle->reading);
    vm.opt.jit = flag("jit", true);
    vm.jit.dump_jit = impl->dump_jit;
    vm.jit.dump_ir = impl->dump_ir;
    bool gc_end = flag("gc_end");
    vm.opt.threshold = number("jit_threshold", 64, 100000000);
    vm.opt.fuel = number("fuel", 0, INT64_MAX);
    vm.opt.max_output = number("output_bytes", 512 << 10, 4 << 20);
    if (auto ms = number("timeout_ms", 0, 86400000))
      vm.opt.deadline = Clock::now() + std::chrono::milliseconds(ms);
    auto copy = [&](Text key) {
      return json_parse(*storage, json_stringify(*envelope, val(key)));
    };
    if (has("input")) vm.input = copy("input");
    vm.args = has("args") ? copy("args") : storage->array();
    if (storage->kind(vm.args) != Kind::Array)
      throw Error("E_REQUEST", "args must be an array");
    if (has("str_arg")) {
      vm.str_arg = storage->string(text("str_arg"));
      if (op == "call") storage->push(vm.args, vm.str_arg);
    }
    Unit local;
    RegionJit eager;
    struct StopJobs {
      Runtime& vm;
      ~StopJobs() {
        if (vm.task_state) vm.stop_tasks();
      }
    } stop{vm};
    const Unit* entry = &local;
    Text target;
    phase = "compile";
    if (op == "call") {
      entry = impl->app;
      target = text("function");
      if (!entry || target.empty())
        throw Error("E_CALL", "call needs a preloaded module and function");
      if (vm.opt.check) {
        auto it = entry->symbols.find(target);
        if (it == entry->symbols.end())
          throw Error("E_NAME", "unknown function " + string(target));
        auto& fn = entry->module.functions[it->second];
        size_t count = storage->size(vm.args);
        if (count < fn.min_arity || (!fn.variadic && count > fn.arity))
          throw Error("E_ARITY", "wrong argument count");
      }
    } else if (op == "run" || op == "check") {
      if (!script && !has("source"))
        throw Error("E_REQUEST", "source required");
      auto path = script ? Text(script->path) : text("path", "<task>");
      auto file = impl->config.resolve(path, impl->config.root);
      if (!impl->bundle || !impl->bundle->reading) ++impl->entries;
      impl->link(local, script ? Text(script->source) : text("source"), file,
                 script && script->path != "<stdin>");
    } else
      throw Error("E_REQUEST", "unknown op");
    if (flag("dump")) {
      for (auto& f : entry->module.functions) {
        vm.write("fn " + f.name + "\n");
        static constexpr Text names[] = {
            "Null",    "True",       "False",     "Int",      "Float",
            "String",  "Load",       "Store",     "Global",   "SetGlobal",
            "Pop",     "Dup",        "Dup2",      "Swap",     "Array",
            "Object",  "Get",        "Set",       "Field",    "SetField",
            "Len",     "Neg",        "Not",       "BitNot",   "Add",
            "Sub",     "Mul",        "Div",       "Mod",      "Eq",
            "Ne",      "Lt",         "Le",        "Gt",       "Ge",
            "BitAnd",  "BitOr",      "BitXor",    "Shl",      "Shr",
            "Jump",    "JumpFalse",  "JumpTrue",  "Call",     "Method",
            "Try",     "EndTry",     "Throw",     "Return",   "Check",
            "Extend",  "Rest",       "GetOpt",    "Function", "Invoke",
            "Capture", "SetCapture", "Construct", "Provided", "Native"};
        static_assert(std::size(names) == size_t(Op::Native) + 1);
        for (size_t pc = 0; pc < f.count(); ++pc) {
          auto i = f.op(pc);
          vm.write(to_string(pc) + " " + string(names[int(i.op)]) + " " +
                   to_string(i.a) + " " + to_string(i.b) +
                   " flags=" + to_string(i.flags) +
                   " line=" + to_string(f.location(pc).line) + "\n");
        }
      }
    }
    if (vm.opt.check) return done(true, "null");
    // Local entry code belongs to this request. Never put transient
    // function addresses in the persistent preload image.
    if (entry == &local && impl->image && vm.opt.jit && !vm.opt.fuel) {
      eager.dump_jit = impl->dump_jit;
      eager.dump_ir = impl->dump_ir;
      eager.prepare(local.module);
      local.prepared = &eager;
      vm.jit.compiles += eager.compiles;
      vm.jit.bytes += eager.bytes;
      vm.jit.mapped += eager.mapped;
    }
    phase = "runtime";
    vm.tick();
    auto result = vm.exec(entry, target);
    if (vm.task_state) vm.drain_tasks(result);
    vm.tick();
    // Canceled fibers may still own effect guards. Unwind them while
    // their code is alive and before constructing the final response.
    if (vm.task_state) vm.stop_tasks();
    if (gc_end) vm.collect(result);
    phase = "encode";
    if (!valid_utf8(vm.output)) {
      vm.output.clear();
      throw Error("E_ENCODING", "stdout is not valid UTF-8");
    }
    if (script && !result.bits) return done(true, "null");
    auto body = json_stringify(*storage, result, vm.opt.max_output + 4);
    if (body.size() > vm.opt.max_output && body != "null")
      throw Error("E_OUTPUT_LIMIT", "result too large");
    return done(true, body);
  } catch (const Issue& e) {
    return done(false, encode_issue(e, phase));
  } catch (const Error& e) {
    Issue err(e.code, e.what());
    err.loc = e.loc;
    err.path = e.path;
    return done(false, encode_issue(err, phase));
  } catch (const ValueError& e) {
    return done(false, encode_issue(Issue(e.code, e.what()), phase));
  } catch (const std::exception& e) {
    return done(false, encode_issue(Issue("E_INTERNAL", e.what()), phase));
  }
}
}  // namespace sj
