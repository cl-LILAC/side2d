#pragma once

#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>

namespace side2::log {

enum class Level : uint8_t {
  Debug = 0,
  Info = 1,
  Warn = 2,
  Error = 3,
};

enum class Format : uint8_t {
  Text = 0,
  Json = 1,
};

inline const char *level_name(Level level) {
  switch (level) {
  case Level::Debug:
    return "debug";
  case Level::Info:
    return "info";
  case Level::Warn:
    return "warn";
  case Level::Error:
    return "error";
  }
  return "info";
}

inline Level parse_level(std::string_view raw) {
  std::string lower;
  lower.reserve(raw.size());
  for (char ch : raw)
    lower.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  if (lower == "debug")
    return Level::Debug;
  if (lower == "info")
    return Level::Info;
  if (lower == "warn" || lower == "warning")
    return Level::Warn;
  if (lower == "error")
    return Level::Error;
  throw std::runtime_error("expected debug|info|warn|error for log level");
}

inline Format parse_format(std::string_view raw) {
  std::string lower;
  lower.reserve(raw.size());
  for (char ch : raw)
    lower.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  if (lower == "text")
    return Format::Text;
  if (lower == "json")
    return Format::Json;
  throw std::runtime_error("expected text|json for log format");
}

namespace detail {

struct ConfigState {
  std::atomic<uint8_t> level{static_cast<uint8_t>(Level::Info)};
  std::atomic<uint8_t> format{static_cast<uint8_t>(Format::Text)};
  std::mutex write_mu;

  ConfigState() {
    if (const char *env = std::getenv("SIDE2_LOG_LEVEL"); env && *env) {
      try {
        level.store(static_cast<uint8_t>(parse_level(env)),
                    std::memory_order_relaxed);
      } catch (...) {
      }
    }
    if (const char *env = std::getenv("SIDE2_LOG_FORMAT"); env && *env) {
      try {
        format.store(static_cast<uint8_t>(parse_format(env)),
                     std::memory_order_relaxed);
      } catch (...) {
      }
    }
  }
};

inline ConfigState &state() {
  static ConfigState instance;
  return instance;
}

inline bool is_word_char(char ch) {
  auto u = static_cast<unsigned char>(ch);
  return std::isalnum(u) != 0 || ch == '_';
}

inline bool iequals_at(std::string_view s, size_t pos, std::string_view needle) {
  if (pos + needle.size() > s.size())
    return false;
  for (size_t i = 0; i < needle.size(); ++i) {
    auto a = static_cast<unsigned char>(s[pos + i]);
    auto b = static_cast<unsigned char>(needle[i]);
    if (std::tolower(a) != std::tolower(b))
      return false;
  }
  return true;
}

inline bool is_value_delim(char ch) {
  switch (ch) {
  case ' ':
  case '\t':
  case '\r':
  case '\n':
  case '&':
  case ';':
  case ',':
  case '}':
  case ']':
  case ')':
  case '"':
  case '\'':
    return true;
  default:
    return false;
  }
}

inline uint64_t wall_now_ms() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

inline std::string format_utc_ms(uint64_t ts_ms) {
  time_t secs = static_cast<time_t>(ts_ms / 1000);
  unsigned ms = static_cast<unsigned>(ts_ms % 1000);
  struct tm tm_utc {};
  gmtime_r(&secs, &tm_utc);
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03uZ",
                tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec, ms);
  return std::string(buf);
}

inline void write_stderr_atomic(std::string_view line) {
  auto &st = state();
  std::lock_guard<std::mutex> guard(st.write_mu);
  const char *ptr = line.data();
  size_t rem = line.size();
  while (rem > 0) {
    ssize_t n = ::write(STDERR_FILENO, ptr, rem);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      break;
    ptr += n;
    rem -= static_cast<size_t>(n);
  }
}

} // namespace detail

inline void configure(Level level, Format format) {
  auto &st = detail::state();
  st.level.store(static_cast<uint8_t>(level), std::memory_order_relaxed);
  st.format.store(static_cast<uint8_t>(format), std::memory_order_relaxed);
}

inline void set_level(Level level) {
  detail::state().level.store(static_cast<uint8_t>(level),
                              std::memory_order_relaxed);
}

inline void set_format(Format format) {
  detail::state().format.store(static_cast<uint8_t>(format),
                               std::memory_order_relaxed);
}

inline Level current_level() {
  return static_cast<Level>(
      detail::state().level.load(std::memory_order_relaxed));
}

inline Format current_format() {
  return static_cast<Format>(
      detail::state().format.load(std::memory_order_relaxed));
}

inline bool enabled(Level level) {
  return static_cast<uint8_t>(level) >=
         detail::state().level.load(std::memory_order_relaxed);
}

inline std::string json_escape(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char ch : s) {
    switch (ch) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\b':
      out += "\\b";
      break;
    case '\f':
      out += "\\f";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (ch < 0x20) {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "\\u%04x", ch);
        out += buf;
      } else {
        out.push_back(static_cast<char>(ch));
      }
      break;
    }
  }
  return out;
}

inline std::string redact(std::string_view input) {
  static constexpr std::array<std::string_view, 9> kSecretKeys = {
      "phone_token",   "access_token", "refresh_token",
      "bearer_token",  "auth_token",   "client_secret",
      "api_secret",    "secret",       "token"};

  std::string out;
  out.reserve(input.size());

  size_t i = 0;
  while (i < input.size()) {
    bool at_boundary = (i == 0 || !detail::is_word_char(input[i - 1]));

    // 1. "Bearer <token>"
    if (at_boundary && detail::iequals_at(input, i, "bearer")) {
      size_t after = i + 6;
      if (after < input.size() &&
          (input[after] == ' ' || input[after] == '\t')) {
        size_t val_start = after;
        while (val_start < input.size() &&
               (input[val_start] == ' ' || input[val_start] == '\t'))
          ++val_start;
        size_t val_end = val_start;
        while (val_end < input.size() &&
               !detail::is_value_delim(input[val_end]))
          ++val_end;
        if (val_end > val_start) {
          out.append(input.substr(i, val_start - i));
          out += "[REDACTED]";
          i = val_end;
          continue;
        }
      }
    }

    // 2. Key-value secrets: phone_token, secret, token=, "secret": "...", etc.
    if (at_boundary) {
      bool matched = false;
      for (std::string_view key : kSecretKeys) {
        if (!detail::iequals_at(input, i, key))
          continue;
        size_t p = i + key.size();
        if (p < input.size() && detail::is_word_char(input[p]))
          continue;

        // If key was quoted (e.g. JSON "phone_token": "..."), consume matching
        // closing quote before checking separator.
        if (i > 0 && (input[i - 1] == '"' || input[i - 1] == '\'')) {
          if (p < input.size() && input[p] == input[i - 1])
            ++p;
        }

        size_t sep = p;
        while (sep < input.size() &&
               (input[sep] == ' ' || input[sep] == '\t'))
          ++sep;
        if (sep >= input.size() || (input[sep] != '=' && input[sep] != ':'))
          continue;

        size_t val_start = sep + 1;
        while (val_start < input.size() &&
               (input[val_start] == ' ' || input[val_start] == '\t'))
          ++val_start;
        if (val_start >= input.size())
          continue;

        if (input[val_start] == '"' || input[val_start] == '\'') {
          char quote = input[val_start];
          size_t val_end = val_start + 1;
          while (val_end < input.size()) {
            if (input[val_end] == '\\' && val_end + 1 < input.size()) {
              val_end += 2;
              continue;
            }
            if (input[val_end] == quote)
              break;
            ++val_end;
          }
          if (val_end < input.size() && input[val_end] == quote) {
            out.append(input.substr(i, val_start - i + 1));
            out += "[REDACTED]";
            out.push_back(quote);
            i = val_end + 1;
            matched = true;
            break;
          }
        } else {
          size_t val_end = val_start;
          while (val_end < input.size() &&
                 !detail::is_value_delim(input[val_end]))
            ++val_end;
          if (val_end > val_start) {
            out.append(input.substr(i, val_start - i));
            out += "[REDACTED]";
            i = val_end;
            matched = true;
            break;
          }
        }
      }
      if (matched)
        continue;
    }

    out.push_back(input[i++]);
  }
  return out;
}

inline std::string format_line(Level level, std::string_view component,
                               std::string_view raw_msg, Format format,
                               uint64_t ts_ms) {
  while (!raw_msg.empty() &&
         (raw_msg.back() == '\n' || raw_msg.back() == '\r'))
    raw_msg.remove_suffix(1);
  std::string msg = redact(raw_msg);

  if (format == Format::Json) {
    std::string out;
    out.reserve(msg.size() + component.size() + 64);
    out += "{\"ts_ms\":";
    out += std::to_string(ts_ms);
    out += ",\"level\":\"";
    out += level_name(level);
    out += "\",\"component\":\"";
    out += json_escape(component);
    out += "\",\"msg\":\"";
    out += json_escape(msg);
    out += "\"}\n";
    return out;
  }

  std::string one_line;
  one_line.reserve(msg.size());
  for (char ch : msg) {
    if (ch == '\n')
      one_line += "\\n";
    else if (ch == '\r')
      one_line += "\\r";
    else
      one_line.push_back(ch);
  }
  std::string out = detail::format_utc_ms(ts_ms);
  out += " [";
  out += level_name(level);
  out += "] [";
  out += component;
  out += "] ";
  out += one_line;
  out.push_back('\n');
  return out;
}

inline void emit(Level level, std::string_view component,
                 std::string_view msg) {
  if (!enabled(level))
    return;
  std::string line =
      format_line(level, component, msg, current_format(), detail::wall_now_ms());
  detail::write_stderr_atomic(line);
}

} // namespace side2::log

#define SIDE2_LOG_AT(lvl, component, msg_expr)                                 \
  do {                                                                         \
    if (::side2::log::enabled(lvl)) {                                          \
      ::std::ostringstream side2_log_oss_;                                     \
      side2_log_oss_ << msg_expr;                                              \
      ::side2::log::emit((lvl), (component), side2_log_oss_.str());            \
    }                                                                          \
  } while (0)

#define SIDE2_LOG_DEBUG(component, msg_expr)                                   \
  SIDE2_LOG_AT(::side2::log::Level::Debug, (component), msg_expr)

#define SIDE2_LOG_INFO(component, msg_expr)                                    \
  SIDE2_LOG_AT(::side2::log::Level::Info, (component), msg_expr)

#define SIDE2_LOG_WARN(component, msg_expr)                                    \
  SIDE2_LOG_AT(::side2::log::Level::Warn, (component), msg_expr)

#define SIDE2_LOG_ERROR(component, msg_expr)                                   \
  SIDE2_LOG_AT(::side2::log::Level::Error, (component), msg_expr)
