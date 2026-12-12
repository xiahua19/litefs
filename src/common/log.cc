#include "litefs/common/log.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace litefs {
namespace {

std::atomic<LogLevel> g_level{LogLevel::kInfo};
std::mutex g_mutex;

const char* levelName(LogLevel level) noexcept {
  switch (level) {
    case LogLevel::kTrace:
      return "TRACE";
    case LogLevel::kDebug:
      return "DEBUG";
    case LogLevel::kInfo:
      return "INFO";
    case LogLevel::kWarn:
      return "WARN";
    case LogLevel::kError:
      return "ERROR";
    case LogLevel::kOff:
      return "OFF";
  }
  return "?";
}

}  // namespace

void setLogLevel(LogLevel level) noexcept {
  g_level.store(level, std::memory_order_relaxed);
}

LogLevel logLevel() noexcept {
  return g_level.load(std::memory_order_relaxed);
}

void logMessage(LogLevel level, const char* file, int line, const char* format, ...) {
  const char* base = std::strrchr(file, '/');
  const char* name = base != nullptr ? base + 1 : file;

  char body[1024];
  va_list args;
  va_start(args, format);
  std::vsnprintf(body, sizeof(body), format, args);
  va_end(args);

  std::lock_guard<std::mutex> guard(g_mutex);
  std::fprintf(stderr, "[litefs] %-5s %s:%d %s\n", levelName(level), name, line, body);
}

}  // namespace litefs
