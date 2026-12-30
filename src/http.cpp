#include <charconv>

#include "runtime.hpp"

namespace sj {
namespace {
[[noreturn]] void invalid(Text message) {
  throw Issue("E_HTTP", std::string(message));
}

void validate_url(Text url) {
  if (!url.starts_with("https://") && !url.starts_with("http://"))
    invalid("expected an http:// or https:// URL");
  if (url.size() > 8192) invalid("URL exceeds 8192 bytes");
  for (unsigned char c : url)
    if (c <= ' ' || c == 127 || c == '\\') invalid("invalid URL character");
  auto rest = url.substr(url.find("://") + 3);
  auto authority = rest.substr(0, rest.find_first_of("/?#"));
  if (authority.empty() || authority.front() == ':' ||
      authority.find('@') != Text::npos)
    invalid("expected a host without embedded credentials");
}

Value decode_response(Heap& h, Text raw) {
  // Preserve duplicate header lines. Skip interim HTTP 1xx responses.
  for (;;) {
    auto end = raw.find("\r\n\r\n");
    if (end == Text::npos || !raw.starts_with("HTTP/") || end < 12)
      invalid("malformed HTTP response");
    auto line_end = raw.find("\r\n");
    auto line = raw.substr(0, line_end);
    auto sep = line.find(' ');
    if (sep == Text::npos || line.size() < sep + 4)
      invalid("missing HTTP status");
    int status = 0;
    auto start = line.data() + sep + 1;
    auto parsed = std::from_chars(start, start + 3, status);
    if (parsed.ec != std::errc{} || parsed.ptr != start + 3 || status < 100 ||
        (line.size() > sep + 4 && line[sep + 4] != ' '))
      invalid("invalid HTTP status");
    Text headers = raw.substr(line_end + 2, end - line_end);
    raw.remove_prefix(end + 4);
    if (status < 200 && status != 101) continue;
    auto response = h.object();
    h.set(response, "status", h.integer(status));
    h.set(response, "headers", h.string(headers));
    h.set(response, "body", h.string(raw));
    return response;
  }
}
}  // namespace

Value http_call(Runtime& vm, Text name, Args args) {
  Heap& h = vm.h;
  const bool post = name == "http_post";
  std::size_t required = post ? 2 : 1;
  if (args.size() < required || args.size() > required + 1 ||
      h.kind(args[0]) != Kind::String ||
      (post && h.kind(args[1]) != Kind::String))
    invalid("expected a URL and a text body for POST");
  validate_url(h.as_string(args[0]));
  int64_t timeout = 10000;
  if (args.size() > required) {
    auto opts = args[required];
    if (h.kind(opts) == Kind::Object) {
      for (const auto& k : h.keys(opts))
        if (k != "timeout_ms") invalid("unknown HTTP option");
      if (h.has(opts, "timeout_ms"))
        timeout = h.as_int(h.get(opts, "timeout_ms"));
    } else
      timeout = h.as_int(opts);
  }
  if (timeout < 1 || timeout > 60000)
    invalid("HTTP timeout must be 1 to 60000 ms");

  // Fixed executable and argv. -q must be first to suppress .curlrc. Never
  // allow file references from a body, a redirect, or an extra URL via
  // globbing.
  auto argv = h.array();
  for (auto arg :
       {"-q", "--silent", "--show-error", "--globoff", "--http1.1", "--include",
        "--suppress-connect-headers", "--proto", "=http,https", "--proto-redir",
        "=http,https", "--max-redirs", "0"})
    h.push(argv, h.string(arg));
  auto options = h.object();
  h.set(options, "timeout_ms", h.integer(timeout));
  if (post) {
    h.push(argv, h.string("--data-binary"));
    h.push(argv, h.string("@-"));
    h.set(options, "stdin", args[1]);
  }
  h.push(argv, h.string("--url"));
  h.push(argv, args[0]);
  Value command[] = {h.string("/usr/bin/curl"), argv, options};
  auto result = run_process(vm, command, true);
  if (h.as_bool(h.get(result, "timed_out")))
    throw Issue("E_HTTP_TIMEOUT", "HTTP request timed out");
  auto code = h.as_int(h.get(result, "code"));
  if (code == 127) invalid("/usr/bin/curl is unavailable");
  if (code != 0) invalid("HTTP transport failed");
  return decode_response(h, h.as_string(h.get(result, "stdout")));
}
}  // namespace sj
