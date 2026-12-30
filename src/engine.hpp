#pragma once
#include <functional>
#include <memory>
#include <string>
#include <string_view>
namespace sj {
// Set by the host only, never by a request or a loaded module.
class ModuleBundle;
struct ModuleOptions {
  ModuleBundle* bundle = nullptr;
  std::string search_path, cache_dir, cache_socket;
  size_t read_bytes = 16u << 20;
  bool reuse = true;
  bool prejit = false, dump_jit = false, dump_ir = false;
};
// All returned text is owned by the caller. Each request gets a new VM.
class Engine {
  struct Impl;
  std::unique_ptr<Impl> impl;

 public:
  explicit Engine(std::string root, std::string allow = "",
                  const ModuleOptions& modules = {});
  ~Engine();
  void preload(const std::string& path);
  struct Script {
    std::string source, path, output;
    bool stats = false;
  };
  // File execution borrows source bytes and returns output directly. Only
  // structured requests need to encode a complete JSON response.
  std::string request(std::string_view request_json, Script* file = nullptr);
  std::string stats() const;
  using Callback = std::function<std::string(std::string_view)>;
  void tool(std::string name, unsigned arity, Callback callback);
};
std::string read_source(const std::string& path);
std::string quote(std::string_view text);
}  // namespace sj
