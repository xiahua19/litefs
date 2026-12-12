#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>

#include "test_framework.h"

namespace litefs::testing {
namespace {

int g_failures = 0;

void removeTree(const std::string& path) {
  DIR* directory = ::opendir(path.c_str());
  if (directory == nullptr) {
    ::unlink(path.c_str());
    return;
  }
  // NOLINTNEXTLINE(concurrency-mt-unsafe) private DIR handle
  while (const struct dirent* entry = ::readdir(directory)) {
    const std::string name = entry->d_name;
    if (name == "." || name == "..") {
      continue;
    }
    std::string child = path;
    child.push_back('/');
    child.append(name);
    struct stat info {};
    if (::lstat(child.c_str(), &info) == 0 && S_ISDIR(info.st_mode)) {
      removeTree(child);
    } else {
      ::unlink(child.c_str());
    }
  }
  ::closedir(directory);
  ::rmdir(path.c_str());
}

}  // namespace

std::vector<TestCase>& registry() {
  static std::vector<TestCase> tests;
  return tests;
}

void reportFailure(const char* file, int line, const std::string& message) {
  ++g_failures;
  std::fprintf(stderr, "  FAILED %s:%d: %s\n", file, line, message.c_str());
}

Registrar::Registrar(const char* name, std::function<void()> body) {
  registry().push_back(TestCase{name, std::move(body)});
}

TempDir::TempDir() {
  char pattern[] = "/tmp/litefs-test-XXXXXX";
  const char* created = ::mkdtemp(pattern);
  path_ = created != nullptr ? created : "/tmp";
}

TempDir::~TempDir() {
  removeTree(path_);
}

}  // namespace litefs::testing

int main(int argc, char** argv) {
  const std::string filter = argc > 1 ? argv[1] : "";
  int ran = 0;
  for (const litefs::testing::TestCase& test : litefs::testing::registry()) {
    if (!filter.empty() && test.name.find(filter) == std::string::npos) {
      continue;
    }
    const int before = litefs::testing::g_failures;
    std::fprintf(stderr, "[ RUN  ] %s\n", test.name.c_str());
    try {
      test.body();
    } catch (const litefs::testing::TestAbort&) {  // NOLINT(bugprone-empty-catch) already reported
    } catch (const std::exception& error) {
      litefs::testing::reportFailure(__FILE__, __LINE__,
                                     std::string("unexpected exception: ") + error.what());
    }
    std::fprintf(stderr, "[ %s ] %s\n", litefs::testing::g_failures == before ? " OK " : "FAIL",
                 test.name.c_str());
    ++ran;
  }
  std::fprintf(stderr, "\n%d test(s) run, %d failure(s)\n", ran, litefs::testing::g_failures);
  return litefs::testing::g_failures == 0 ? 0 : 1;
}
