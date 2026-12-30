#include <charconv>
#include <cstdio>

#include "imports.hpp"
#include "module_cache.hpp"
#include "runtime.hpp"
#include "zygote.hpp"
namespace {
using namespace sj;
using std::string;

string stdin_text() {
  string source;
  char buf[8192];
  for (;;) {
    size_t n = fread(buf, 1, sizeof(buf), stdin);
    if (n == 0) break;
    source.append(buf, n);
    if (source.size() > 8 * 1024 * 1024)
      throw Error("E_LIMIT", "stdin exceeds 8 MiB");
  }
  if (ferror(stdin)) throw Error("E_FILE", "cannot read stdin");
  return source;
}
int cli(int argc, char** argv) {
  ModuleOptions modules;
  string daemon, query, pack, unpack;
  size_t cache_limit = 32u << 20;
  bool limit_set = false;
  string root = ".", path, allow, serve_path, sock, raw, fields, args, call,
         preload;
  bool request = false, stats = false, root_set = false, batch = false;
  for (int i = 1; i < argc; ++i) {
    Text a = argv[i];
    auto next = [&]() -> string {
      if (++i == argc) throw Error("E_USAGE", "missing value for " + string(a));
      return argv[i];
    };
    auto option = [&](Text k, const string& json) {
      fields += "," + quote(k) + ":" + json;
    };
    if (a == "--help" || a == "-h") {
      puts(
          "SuperJIT C++20\n  sj [--check|--dump-bytecode] [--json] [--no-jit] "
          "file.sj|-\n"
          "  sj --describe | --request JSON|- | --batch [--preload app.sj] "
          "[--prejit]\n"
          "  sj --zygote SOCKET [app.sj] | --ipc SOCKET JSON|-\n"
          "  sj --zygote-call SOCKET FN [--arg N] [--str-arg S]\n"
          "  --root DIR --allow read,write,process,net,env,shell,ffi --input "
          "JSON --heap-bytes N --read-bytes N\n"
          "  --module-path DIR[:DIR...] --no-module-cache\n"
          "  --cache-dir PRIVATE_DIR | "
          "--cache-socket SOCKET\n"
          "  sj --cache-daemon SOCKET [--cache-max-bytes N] | --cache-stats "
          "SOCKET\n"
          "  sj --compile-artifact OUT file.sj | --artifact FILE\n"
          "  --jit-warmup --dump-jit --dump-ir --gc-end\n"
          "  --timeout-ms N --output-bytes N --fuel N --jit-threshold N");
      return 0;
    } else if (a == "--version") {
      puts("superjit 0.4.0");
      return 0;
    } else if (a == "--check")
      option("check", "true");
    else if (a == "--dump-bytecode") {
      option("dump", "true");
    } else if (a == "--json" || a == "--stats")
      stats = true;
    else if (a == "--no-jit")
      option("jit", "false");
    else if (a == "--arg" || a == "--jit-threshold" || a == "--fuel" ||
             a == "--timeout-ms" || a == "--heap-bytes" ||
             a == "--output-bytes") {
      string n = next();
      int64_t x = 0;
      auto r = std::from_chars(n.data(), n.data() + n.size(), x);
      if (r.ec != std::errc{} || r.ptr != n.data() + n.size() ||
          (a != "--arg" && x < 0))
        throw Error("E_USAGE", "invalid integer");
      if (a == "--arg") {
        if (!args.empty()) args += ',';
        args += std::to_string(x);
      } else {
        string k(a.substr(2));
        for (char& c : k)
          if (c == '-') c = '_';
        option(k, std::to_string(x));
      }
    } else if (a == "--str-arg")
      option("str_arg", quote(next()));
    else if (a == "--input") {
      auto s = next();
      Heap h;
      json_parse(h, s);
      option("input", s);
    } else if (a == "--describe") {
      request = true;
      raw = R"({"op":"describe"})";
    } else if (a == "--request") {
      request = true;
      raw = next();
    } else if (a == "--batch")
      batch = true;
    else if (a == "--root") {
      root_set = true;
      root = next();
    } else if (a == "--allow")
      allow = next();
    else if (a == "--compile-artifact")
      pack = next();
    else if (a == "--artifact")
      unpack = next();
    else if (a == "--no-module-cache")
      modules.reuse = false;
    else if (a == "--cache-dir")
      modules.cache_dir = next();
    else if (a == "--cache-daemon")
      daemon = next();
    else if (a == "--cache-stats")
      query = next();
    else if (a == "--cache-max-bytes") {
      auto n = next();
      auto r = std::from_chars(n.data(), n.data() + n.size(), cache_limit);
      if (r.ec != std::errc{} || r.ptr != n.data() + n.size() || !cache_limit ||
          limit_set)
        throw Error("E_USAGE", "expected a positive cache byte budget");
      limit_set = true;
    } else if (a == "--cache-socket")
      modules.cache_socket = next();
    else if (a == "--read-bytes") {
      const auto n = next();
      auto r =
          std::from_chars(n.data(), n.data() + n.size(), modules.read_bytes);
      if (r.ec != std::errc{} || r.ptr != n.data() + n.size() ||
          modules.read_bytes > (1u << 27) - 1)
        throw Error("E_USAGE", "invalid per-file read limit");
    } else if (a == "--module-path")
      modules.search_path = next();
    else if (a == "--gc-end")
      option("gc_end", "true");
    else if (a == "--dump-jit")
      modules.dump_jit = true;
    else if (a == "--dump-ir")
      modules.dump_ir = true;
    else if (a == "--prejit" || a == "--jit-warmup")
      modules.prejit = true;
    else if (a == "--preload")
      preload = next();
    else if (a == "--zygote")
      serve_path = next();
    else if (a == "--ipc") {
      sock = next();
      raw = next();
    } else if (a == "--zygote-call") {
      sock = next();
      call = next();
    } else if (a.starts_with("--") || !path.empty())
      throw Error("E_USAGE", "unexpected argument " + string(a));
    else
      path = a;
  }
  if (!daemon.empty()) {
    if (argc != (limit_set ? 5 : 3))
      throw Error("E_USAGE",
                  "expected --cache-daemon SOCKET [--cache-max-bytes N]");
    return cache_daemon(daemon, cache_limit);
  }
  if (limit_set)
    throw Error("E_USAGE", "--cache-max-bytes requires --cache-daemon");
  if (!query.empty()) {
    if (argc != 3)
      throw Error("E_USAGE", "--cache-stats takes only a socket path");
    puts(cache_stats(query).c_str());
    return 0;
  }
  std::unique_ptr<ModuleBundle> bundle;
  if (!pack.empty() || !unpack.empty()) {
    if (request || batch || !sock.empty() || !serve_path.empty() ||
        !preload.empty() || !modules.cache_dir.empty() ||
        !modules.cache_socket.empty() ||
        (!unpack.empty() &&
         (!pack.empty() || !path.empty() || !modules.search_path.empty())) ||
        (!pack.empty() && (path.empty() || path == "-")))
      throw Error("E_USAGE",
                  "expected --compile-artifact OUT file.sj or --artifact FILE");
    bundle = std::make_unique<ModuleBundle>();
    if (!unpack.empty()) {
      bundle->open_file(unpack);
      modules.search_path = bundle->search;
    } else {
      if (modules.search_path.starts_with('/') ||
          modules.search_path.find(":/") != string::npos)
        throw Error("E_ARTIFACT",
                    "package search directories must be relative");
      bundle->search = modules.search_path;
    }
    modules.bundle = bundle.get();
  }
  if (!modules.cache_dir.empty() && !modules.cache_socket.empty())
    throw Error("E_USAGE", "choose one module cache backend");
  if (!root_set &&
      (!preload.empty() || (!serve_path.empty() && !path.empty()))) {
    auto& app = path.empty() ? preload : path;
    app = canonical(app);
    root = parent(app);
  }
  if (!serve_path.empty())
    return serve(serve_path, path.empty() ? preload : path, root, allow,
                 modules);
  if (raw == "-") raw = stdin_text();
  if (!args.empty()) fields += ",\"args\":[" + args + "]";
  if (!sock.empty()) {
    if (!call.empty())
      raw = "{\"op\":\"call\",\"id\":" +
            quote("cli-" +
                  std::to_string(Clock::now().time_since_epoch().count())) +
            ",\"function\":" + quote(call) + fields + "}";
    return client(sock, raw);
  }
  Engine::Script script;
  if (!request && !batch) {
    if (!unpack.empty())
      script.path = bundle->entry;
    else {
      if (path.empty())
        throw Error("E_USAGE", "expected a source file or - (see --help)");
      string s = path == "-" ? stdin_text() : read_source(path);
      if (!valid_utf8(s)) throw Error("E_ENCODING", "invalid UTF-8 source");
      if (path != "-") {
        path = canonical(path);
        if (!root_set) root = parent(path);
      }
      script.source = std::move(s);
      script.path = path == "-" ? "<stdin>" : path;
    }
    script.stats = stats;
    if (!fields.empty()) {
      fields[0] = '{';
      raw = std::move(fields);
      raw += '}';
    }
  }
  Engine engine(root, allow, modules);
  if (!preload.empty()) engine.preload(preload);
  if (batch) {
    for (;;) {
      raw.clear();
      int c;
      while ((c = std::getc(stdin)) != '\n' && c != EOF) {
        if (raw.size() >= 8 * 1024 * 1024)
          throw Error("E_LIMIT", "line exceeds 8 MiB");
        raw += char(c);
      }
      if (c == EOF && raw.empty()) break;
      auto out = engine.request(raw);
      puts(out.c_str());
      fflush(stdout);
    }
    return ferror(stdin) ? 2 : 0;
  }
  auto out = engine.request(raw, request ? nullptr : &script);
  if (request) {
    puts(out.c_str());
    return out.starts_with("{\"ok\":true") ? 0 : 1;
  }
  fwrite(script.output.data(), 1, script.output.size(), stdout);
  bool ok = !out.starts_with("{\"ok\":false");
  if (!ok) {
    Heap h;
    auto packet = json_parse(h, out);
    auto err = h.get(packet, "error");
    if (stats)
      fprintf(stderr, "%s\n", out.c_str());
    else
      fprintf(stderr, "%s:%lld:%lld: %s: %s\n",
              string(h.as_string(h.get(err, "file"))).c_str(),
              (long long)h.as_int(h.get(err, "line")),
              (long long)h.as_int(h.get(err, "column")),
              string(h.as_string(h.get(err, "code"))).c_str(),
              string(h.as_string(h.get(err, "message"))).c_str());
  } else if (stats)
    fprintf(stderr, "%s\n", out.c_str());
  if (ok && !pack.empty()) bundle->save(pack);
  return ok ? 0 : 1;
}
}  // namespace
int main(int argc, char** argv) {
  try {
    return cli(argc, argv);
  } catch (const std::exception& e) {
    fprintf(stderr, "sj: %s\n", e.what());
    return 2;
  }
}
