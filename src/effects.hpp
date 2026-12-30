#pragma once
#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>

namespace sj {
// Socket streams can involve thousands of partial writes. Run-length encode
// consecutive identical completions. Pending intents remain individually
// visible so cancellation still reports every unconfirmed operation.
struct EffectSeries {
  static constexpr std::string_view started =
      R"({"op":"sock_write","target":"loopback","state":"started"})";
  static constexpr std::string_view completed =
      R"({"op":"sock_write","target":"loopback","state":"completed"})";
  static constexpr std::string_view unknown =
      R"({"op":"sock_write","target":"loopback","state":"unknown"})";
  void append(std::string& log, std::string_view event) {
    if (event == completed && count && count < UINT64_MAX) {
      ++count;
      log.resize(prefix);
      char digits[20];
      auto end = std::to_chars(digits, digits + sizeof(digits), count).ptr;
      log += ",\"count\":";
      log.append(digits, end);
      log += '}';
      return;
    }
    if (!log.empty()) log += ',';
    log += event;
    count = event == completed ? 1 : 0;
    prefix = log.size() - 1;
  }

 private:
  uint64_t count = 0;
  size_t prefix = 0;
};
}  // namespace sj
