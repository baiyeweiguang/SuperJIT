#pragma once

#include <charconv>
#if defined(__APPLE__) && defined(_LIBCPP_VERSION)
#include <xlocale.h>

#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <string>
#include <type_traits>
#endif

namespace sj::number_io {
#if defined(__APPLE__) && defined(_LIBCPP_VERSION)
// Some Apple libc++ SDKs only ship integral from_chars. The lexer and JSON
// reader already delimit decimal tokens. Use a private C locale for the
// conversion so an embedding application's decimal separator cannot leak in.
struct NumericLocale {
  locale_t handle = newlocale(LC_NUMERIC_MASK, "C", nullptr);
  ~NumericLocale() {
    if (handle) freelocale(handle);
  }
};

template <typename T>
std::from_chars_result from_chars(const char* first, const char* last,
                                  T& result) {
  if constexpr (std::is_floating_point_v<T>) {
    static const NumericLocale locale;
    if (!locale.handle || first == last || *first == '+')
      return {first, std::errc::invalid_argument};
    std::string token(first, last);
    char* end = nullptr;
    int saved = errno;
    errno = 0;
    T n;
    if constexpr (std::is_same_v<T, float>)
      n = strtof_l(token.c_str(), &end, locale.handle);
    else
      n = strtod_l(token.c_str(), &end, locale.handle);
    int error = errno;
    errno = saved;
    auto stop = first + (end - token.c_str());
    if (stop == first) return {first, std::errc::invalid_argument};
    // Nonzero subnormals are representable even if libc reports ERANGE.
    if (!std::isfinite(n) || (error == ERANGE && n == 0))
      return {stop, std::errc::result_out_of_range};
    result = n;
    return {stop, {}};
  } else {
    return std::from_chars(first, last, result);
  }
}
#else
using std::from_chars;
#endif
}  // namespace sj::number_io
