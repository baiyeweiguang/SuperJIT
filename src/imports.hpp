#pragma once
#include <optional>
#include <string>
#include <string_view>
namespace sj {
std::string normalize(std::string_view path);
std::string join(std::string_view base, std::string_view path);
std::string parent(std::string_view path);
std::string basename_of(std::string_view path);
std::string canonical(const std::string& path);
int open_in_root(const std::string& root, const std::string& resolved,
                 int flags);
std::optional<std::string> read_module(const std::string& root,
                                       const std::string& path);
}  // namespace sj
