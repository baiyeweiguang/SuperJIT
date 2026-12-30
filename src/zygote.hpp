#pragma once

#include <string>
#include <string_view>

#include "engine.hpp"
namespace sj {
namespace ipc {
// Private worker-to-dispatcher channel. Unset for in-process and CLI workers.
inline thread_local int group_channel = -1;
using EffectObserver = void (*)(std::string_view);
inline thread_local EffectObserver on_effect = nullptr;
}  // namespace ipc
int serve(const std::string& socket_path, const std::string& preload,
          const std::string& root, const std::string& allow = "",
          const ModuleOptions& modules = {});
int client(const std::string& socket_path, const std::string& request_json);
}  // namespace sj
