#pragma once
#include <map>

#include "code.hpp"

namespace sj {
// Host-owned, optional persistent frontend cache. Only file modules can
// enter this cache. Never cache request data, resolved calls or live values.
int cache_daemon(const std::string& socket_path, size_t max_bytes);
std::string cache_stats(const std::string& socket_path);
// Only the standalone host can read or write trusted, unlinked module
// packages. A package never mixes archived and live filesystem imports.
class ModuleBundle {
  std::map<std::string, std::string, std::less<>> records;
  size_t size = 0;

 public:
  std::string entry, search;
  bool reading = false;
  void open_file(const std::string& path);
  void save(const std::string& path);
  bool contains(std::string_view name) const { return records.contains(name); }
  void add(std::string_view name, Module& module);
  Module get(std::string_view name, const std::string& path) const;
};

class ModuleCache {
  std::string endpoint;
  size_t fallbacks = 0;
  int dir = -1;
  size_t hits = 0, misses = 0, writes = 0;

 public:
  ModuleCache(const std::string& directory, const std::string& root,
              const std::string& socket_path);
  ~ModuleCache();
  ModuleCache(const ModuleCache&) = delete;
  ModuleCache& operator=(const ModuleCache&) = delete;
  Module get(std::string_view source, const std::string& path);
  std::string stats() const;
};
}  // namespace sj
