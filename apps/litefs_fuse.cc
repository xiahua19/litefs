// litefs_fuse: mounts a litefs file system through libfuse3, the standard
// FUSE front-end.

#include <cstdio>
#include <string>

#include "app_options.h"
#include "litefs/common/log.h"
#include "litefs/fuse/libfuse_adapter.h"
#include "litefs/vfs/file_system.h"

namespace {

void printUsage() {
  std::fputs(
      "usage: litefs_fuse --meta DIR --data DIR MOUNTPOINT [options]\n"
      "\n"
      "Mounts a litefs file system through the libfuse3 low-level API.\n"
      "\n"
      "options:\n"
      "  --threads N            libfuse worker threads, default 8\n"
      "  --allow-other          allow access by other users\n"
      "  --default-permissions  let the kernel check permissions\n",
      stderr);
  std::fputs(litefs::apps::commonUsage().c_str(), stderr);
}

}  // namespace

int main(int argc, char** argv) {
  litefs::apps::AppOptions options;
  std::string error;
  if (!litefs::apps::parseOptions(argc, argv, &options, &error)) {
    std::fprintf(stderr, "litefs_fuse: %s\n", error.c_str());
    printUsage();
    return 2;
  }
  if (options.help) {
    printUsage();
    return 0;
  }
  if (options.mountpoint.empty() && !options.positional.empty()) {
    options.mountpoint = options.positional.front();
  }
  if (options.meta_directory.empty() || options.data_directory.empty() ||
      options.mountpoint.empty()) {
    printUsage();
    return 2;
  }
  litefs::setLogLevel(options.verbose ? litefs::LogLevel::kDebug : litefs::LogLevel::kInfo);

  auto file_system = litefs::vfs::FileSystem::open(litefs::apps::fileSystemOptions(options));
  if (!file_system.ok()) {
    std::fprintf(stderr, "litefs_fuse: cannot open the file system: %s\n",
                 file_system.status().toString().c_str());
    return 1;
  }

  litefs::fuse::LibfuseOptions server_options;
  server_options.mountpoint = options.mountpoint;
  server_options.allow_other = options.allow_other;
  server_options.default_permissions = options.default_permissions;
  server_options.debug = options.verbose;
  server_options.worker_threads = options.worker_threads;

  litefs::fuse::LibfuseServer server(*file_system.value(), server_options);
  LITEFS_LOG(Info, "serving %s on %s", options.data_directory.c_str(), options.mountpoint.c_str());
  const litefs::Status status = server.serve();
  if (!status.ok()) {
    std::fprintf(stderr, "litefs_fuse: %s\n", status.toString().c_str());
    return 1;
  }
  return 0;
}
