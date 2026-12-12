// litefs_ufuse: mounts a litefs file system by speaking the FUSE kernel
// protocol directly.  No libfuse is involved — the daemon talks to
// /dev/fuse (or to the descriptor handed over by fusermount3) itself.

#include <pthread.h>
#include <signal.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <thread>

#include "app_options.h"
#include "litefs/common/log.h"
#include "litefs/fuse/fuse_mount.h"
#include "litefs/fuse/ufuse_server.h"
#include "litefs/vfs/file_system.h"

namespace {

void printUsage() {
  std::fputs(
      "usage: litefs_ufuse --meta DIR --data DIR MOUNTPOINT [options]\n"
      "\n"
      "Mounts a litefs file system through the userspace FUSE protocol server.\n"
      "\n"
      "options:\n"
      "  --threads N            request worker threads, default 8\n"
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
    std::fprintf(stderr, "litefs_ufuse: %s\n", error.c_str());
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
    std::fprintf(stderr, "litefs_ufuse: cannot open the file system: %s\n",
                 file_system.status().toString().c_str());
    return 1;
  }

  litefs::fuse::MountOptions mount_options;
  mount_options.allow_other = options.allow_other;
  mount_options.default_permissions = options.default_permissions;
  mount_options.max_read = litefs::fuse::UfuseOptions{}.max_read;

  auto mount = litefs::fuse::FuseMount::mount(options.mountpoint, mount_options);
  if (!mount.ok()) {
    std::fprintf(stderr, "litefs_ufuse: %s\n", mount.status().toString().c_str());
    std::fputs("hint: mounting needs CAP_SYS_ADMIN or a working fusermount3 helper\n", stderr);
    return 1;
  }

  litefs::fuse::UfuseOptions server_options;
  server_options.worker_threads = options.worker_threads;

  litefs::fuse::UfuseServer server(*file_system.value(), server_options);

  // Block the termination signals in every thread and let one helper thread
  // translate them into a graceful stop of the request loop.
  sigset_t signals{};
  sigemptyset(&signals);
  sigaddset(&signals, SIGINT);
  sigaddset(&signals, SIGTERM);
  sigaddset(&signals, SIGHUP);
  ::pthread_sigmask(SIG_BLOCK, &signals, nullptr);

  std::atomic<bool> finished{false};
  std::thread watcher([&server, &signals, &finished] {
    int signal = 0;
    if (::sigwait(&signals, &signal) == 0 && !finished.load(std::memory_order_acquire)) {
      LITEFS_LOG(Info, "received signal %d, shutting down", signal);
      server.requestStop();
    }
  });

  LITEFS_LOG(Info, "serving %s on %s", options.data_directory.c_str(), options.mountpoint.c_str());
  const litefs::Status status = server.serve(mount.value()->fd());

  finished.store(true, std::memory_order_release);
  // Wakes the signal watcher out of sigwait().
  // NOLINTNEXTLINE(bugprone-bad-signal-to-kill-thread,cert-pos44-c)
  ::pthread_kill(watcher.native_handle(), SIGTERM);
  watcher.join();

  static_cast<void>(mount.value()->unmount());
  if (!status.ok()) {
    std::fprintf(stderr, "litefs_ufuse: %s\n", status.toString().c_str());
    return 1;
  }
  return 0;
}
