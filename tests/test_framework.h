// A tiny self-contained test harness: no external dependency, one binary.
#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "litefs/common/status.h"

namespace litefs::testing {

struct TestCase {
  std::string name;
  std::function<void()> body;
};

std::vector<TestCase>& registry();
void reportFailure(const char* file, int line, const std::string& message);

// Lets CHECK_OK / REQUIRE_OK accept both a Status and a Result<T>.
inline Status statusOf(const Status& status) {
  return status;
}
template<typename T>
Status statusOf(const Result<T>& result) {
  return result.status();
}

// Thrown by REQUIRE to abandon the current test.
struct TestAbort {};

class Registrar {
 public:
  Registrar(const char* name, std::function<void()> body);
};

// A directory under /tmp that is removed recursively on destruction.
class TempDir {
 public:
  TempDir();
  ~TempDir();

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  [[nodiscard]] const std::string& path() const noexcept { return path_; }
  [[nodiscard]] std::string sub(const std::string& name) const { return path_ + "/" + name; }

 private:
  std::string path_;
};

}  // namespace litefs::testing

#define LITEFS_TEST(name)                                                         \
  static void name();                                                             \
  static const ::litefs::testing::Registrar litefs_registrar_##name(#name, name); \
  static void name()

#define CHECK(condition)                                                \
  do {                                                                  \
    if (!(condition)) {                                                 \
      ::litefs::testing::reportFailure(__FILE__, __LINE__, #condition); \
    }                                                                   \
  } while (false)

#define CHECK_OK(expression)                                                                \
  do {                                                                                      \
    const ::litefs::Status litefs_checked = ::litefs::testing::statusOf(expression);        \
    if (!litefs_checked.ok()) {                                                             \
      ::litefs::testing::reportFailure(                                                     \
          __FILE__, __LINE__, std::string(#expression) + ": " + litefs_checked.toString()); \
    }                                                                                       \
  } while (false)

#define REQUIRE(condition)                                              \
  do {                                                                  \
    if (!(condition)) {                                                 \
      ::litefs::testing::reportFailure(__FILE__, __LINE__, #condition); \
      throw ::litefs::testing::TestAbort();                             \
    }                                                                   \
  } while (false)

#define REQUIRE_OK(expression)                                                              \
  do {                                                                                      \
    const ::litefs::Status litefs_checked = ::litefs::testing::statusOf(expression);        \
    if (!litefs_checked.ok()) {                                                             \
      ::litefs::testing::reportFailure(                                                     \
          __FILE__, __LINE__, std::string(#expression) + ": " + litefs_checked.toString()); \
      throw ::litefs::testing::TestAbort();                                                 \
    }                                                                                       \
  } while (false)
