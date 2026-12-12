// Minimal leveled logger writing to stderr.
#pragma once

#include <string_view>

namespace litefs {

enum class LogLevel : int { kTrace = 0, kDebug, kInfo, kWarn, kError, kOff };

void setLogLevel(LogLevel level) noexcept;
LogLevel logLevel() noexcept;

// Not intended to be called directly; use LITEFS_LOG.
void logMessage(LogLevel level, const char* file, int line, const char* format, ...)
    __attribute__((format(printf, 4, 5)));

}  // namespace litefs

#define LITEFS_LOG(level, ...)                                                             \
  do {                                                                                     \
    if (::litefs::logLevel() <= ::litefs::LogLevel::k##level) {                            \
      ::litefs::logMessage(::litefs::LogLevel::k##level, __FILE__, __LINE__, __VA_ARGS__); \
    }                                                                                      \
  } while (false)
