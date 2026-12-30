#include <stdexcept>

#include "engine.hpp"
#include "sj.h"
struct sj_engine {
  sj::Engine runtime;
  std::string buffer;
  bool active = false;
  sj_engine(const char* root, const char* allow)
      : runtime(root ? root : ".", allow ? allow : "") {}
};
namespace {
template <class Fn>
int guard(sj_engine* e, Fn action) noexcept {
  if (!e || e->active) return -1;
  e->active = true;
  int rc = -1;
  e->buffer.clear();
  try {
    rc = action();
  } catch (const std::exception& ex) {
    try {
      e->buffer = ex.what();
    } catch (...) {
    }
  } catch (...) {
  }
  e->active = false;
  return rc;
}
}  // namespace
unsigned sj_abi_version() { return SJ_ABI_VERSION; }
sj_engine* sj_create(const char* root, const char* allow) {
  try {
    return new sj_engine(root, allow);
  } catch (...) {
    return nullptr;
  }
}
int sj_register(sj_engine* e, const char* name, unsigned arity, sj_tool fn,
                void* user) {
  if (!name || !fn) return -1;
  return guard(e, [&] {
    e->runtime.tool(name, arity, [fn, user](std::string_view input) {
      const char* data = nullptr;
      size_t size = 0;
      int code = fn(user, input.data(), input.size(), &data, &size);
      if (!data || size > (4u << 20))
        throw std::runtime_error("invalid host callback response");
      if (code) throw std::runtime_error(std::string(data, size));
      return std::string(data, size);
    });
    return 0;
  });
}
int sj_preload(sj_engine* e, const char* path) {
  if (!path) return -1;
  return guard(e, [&] {
    e->runtime.preload(path);
    return 0;
  });
}
int sj_request(sj_engine* e, const char* json, size_t len, const char** out,
               size_t* size) {
  if (!json || !out || !size) return -1;
  *out = nullptr;
  *size = 0;
  return guard(e, [&] {
    e->buffer = e->runtime.request({json, len});
    *out = e->buffer.data();
    *size = e->buffer.size();
    return e->buffer.starts_with("{\"ok\":true") ? 0 : 1;
  });
}
const char* sj_last_error(const sj_engine* e) {
  return e ? e->buffer.c_str() : "null engine";
}
void sj_destroy(sj_engine* e) {
  if (e && !e->active) delete e;
}
