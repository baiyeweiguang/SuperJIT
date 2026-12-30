#pragma once

#include "code.hpp"

namespace sj::artifact {
struct Miss {};
inline constexpr size_t limit = 32u << 20;
std::string encode(std::string_view source, Module& module);
std::string fetch(const std::string& socket_path, const std::string& path,
                  std::string_view source, bool& hit);
}  // namespace sj::artifact
