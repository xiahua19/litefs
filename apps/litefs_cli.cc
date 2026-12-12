// litefs_cli: offline maintenance and inspection of a litefs file system.

#include <cstdio>
#include <string>
#include <vector>

#include "app_options.h"
#include "litefs/common/log.h"
#include "litefs/usr/client.h"
#include "litefs/vfs/file_system.h"

namespace {

using litefs::Status;
using litefs::vfs::FileSystem;

void printUsage() {
  std::fputs(
      "usage: litefs_cli COMMAND --meta DIR --data DIR [options]\n"
      "\n"
      "commands:\n"
      "  mkfs      create (or open) a file system and make it durable\n"
      "  fsck      verify every chunk checksum\n"
      "  gc        drop chunks that no longer belong to a live inode\n"
      "  stats     print key/value store and capacity counters\n"
      "  ls PATH   list a directory\n"
      "\n"
      "options:\n",
      stderr);
  std::fputs(litefs::apps::commonUsage().c_str(), stderr);
}

Status openFileSystem(const litefs::apps::AppOptions& options, std::unique_ptr<FileSystem>* out) {
  auto file_system = FileSystem::open(litefs::apps::fileSystemOptions(options));
  if (!file_system.ok()) {
    return file_system.status();
  }
  *out = std::move(file_system).value();
  return Status::success();
}

int commandMkfs(const litefs::apps::AppOptions& options) {
  std::unique_ptr<FileSystem> file_system;
  const Status opened = openFileSystem(options, &file_system);
  if (!opened.ok()) {
    std::fprintf(stderr, "litefs_cli: %s\n", opened.toString().c_str());
    return 1;
  }
  const Status synced = file_system->sync();
  if (!synced.ok()) {
    std::fprintf(stderr, "litefs_cli: %s\n", synced.toString().c_str());
    return 1;
  }
  std::printf("file system ready\n");
  std::printf("  metadata   : %s\n", options.meta_directory.c_str());
  std::printf("  data       : %s\n", options.data_directory.c_str());
  std::printf("  chunk size : %u bytes\n", file_system->chunkSize());
  std::printf("  version    : %llu\n",
              static_cast<unsigned long long>(file_system->store().lastVersion()));
  return 0;
}

int commandFsck(const litefs::apps::AppOptions& options) {
  std::unique_ptr<FileSystem> file_system;
  const Status opened = openFileSystem(options, &file_system);
  if (!opened.ok()) {
    std::fprintf(stderr, "litefs_cli: %s\n", opened.toString().c_str());
    return 1;
  }
  auto chunks = file_system->chunkStore().listChunks();
  if (!chunks.ok()) {
    std::fprintf(stderr, "litefs_cli: %s\n", chunks.status().toString().c_str());
    return 1;
  }
  std::printf("checking %zu chunks\n", chunks.value().size());
  const Status verified = file_system->verifyChunks();
  if (!verified.ok()) {
    std::fprintf(stderr, "litefs_cli: %s\n", verified.toString().c_str());
    return 1;
  }
  std::printf("fsck: no errors found\n");
  return 0;
}

int commandGarbageCollect(const litefs::apps::AppOptions& options) {
  std::unique_ptr<FileSystem> file_system;
  const Status opened = openFileSystem(options, &file_system);
  if (!opened.ok()) {
    std::fprintf(stderr, "litefs_cli: %s\n", opened.toString().c_str());
    return 1;
  }
  const Status collected = file_system->collectGarbage();
  if (!collected.ok()) {
    std::fprintf(stderr, "litefs_cli: %s\n", collected.toString().c_str());
    return 1;
  }
  std::printf("gc: done\n");
  return 0;
}

int commandStats(const litefs::apps::AppOptions& options) {
  std::unique_ptr<FileSystem> file_system;
  const Status opened = openFileSystem(options, &file_system);
  if (!opened.ok()) {
    std::fprintf(stderr, "litefs_cli: %s\n", opened.toString().c_str());
    return 1;
  }
  const litefs::kv::MvccStoreStats stats = file_system->store().stats();
  auto chunks = file_system->chunkStore().listChunks();
  auto capacity = file_system->statfs();

  std::printf("key/value store\n");
  std::printf("  version     : %llu\n",
              static_cast<unsigned long long>(file_system->store().lastVersion()));
  std::printf("  live keys   : %llu\n", static_cast<unsigned long long>(stats.live_keys));
  std::printf("  commits     : %llu\n", static_cast<unsigned long long>(stats.commits));
  std::printf("  conflicts   : %llu\n", static_cast<unsigned long long>(stats.conflicts));
  std::printf("  checkpoints : %llu\n", static_cast<unsigned long long>(stats.checkpoints));
  std::printf("  log bytes   : %llu\n", static_cast<unsigned long long>(stats.wal_bytes));
  std::printf("storage\n");
  std::printf("  chunk size  : %u bytes\n", file_system->chunkSize());
  if (chunks.ok()) {
    std::printf("  chunks      : %zu\n", chunks.value().size());
  }
  if (capacity.ok()) {
    std::printf("  capacity    : %llu bytes total, %llu free\n",
                static_cast<unsigned long long>(capacity.value().total_bytes),
                static_cast<unsigned long long>(capacity.value().free_bytes));
  }
  return 0;
}

int commandList(const litefs::apps::AppOptions& options, const std::string& path) {
  std::unique_ptr<FileSystem> file_system;
  const Status opened = openFileSystem(options, &file_system);
  if (!opened.ok()) {
    std::fprintf(stderr, "litefs_cli: %s\n", opened.toString().c_str());
    return 1;
  }
  litefs::usr::Client client(*file_system);
  auto entries = client.readdir(path);
  if (!entries.ok()) {
    std::fprintf(stderr, "litefs_cli: %s\n", entries.status().toString().c_str());
    return 1;
  }
  for (const litefs::meta::DirEntry& entry : entries.value()) {
    auto inode = file_system->getattr(entry.ino);
    char kind = '?';
    uint64_t size = 0;
    if (inode.ok()) {
      size = inode.value().size;
      switch (inode.value().type) {
        case litefs::meta::FileType::kDirectory:
          kind = 'd';
          break;
        case litefs::meta::FileType::kSymlink:
          kind = 'l';
          break;
        case litefs::meta::FileType::kRegular:
          kind = '-';
          break;
        default:
          kind = '?';
          break;
      }
    }
    std::printf("%c %12llu %10llu %s\n", kind, static_cast<unsigned long long>(entry.ino),
                static_cast<unsigned long long>(size), entry.name.c_str());
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  litefs::apps::AppOptions options;
  std::string error;
  if (!litefs::apps::parseOptions(argc, argv, &options, &error)) {
    std::fprintf(stderr, "litefs_cli: %s\n", error.c_str());
    printUsage();
    return 2;
  }
  if (options.help || options.positional.empty()) {
    printUsage();
    return options.help ? 0 : 2;
  }
  if (options.meta_directory.empty() || options.data_directory.empty()) {
    printUsage();
    return 2;
  }
  litefs::setLogLevel(options.verbose ? litefs::LogLevel::kDebug : litefs::LogLevel::kWarn);

  const std::string command = options.positional.front();
  if (command == "mkfs") {
    return commandMkfs(options);
  }
  if (command == "fsck") {
    return commandFsck(options);
  }
  if (command == "gc") {
    return commandGarbageCollect(options);
  }
  if (command == "stats") {
    return commandStats(options);
  }
  if (command == "ls") {
    if (options.positional.size() < 2) {
      std::fprintf(stderr, "litefs_cli: ls needs a path\n");
      return 2;
    }
    return commandList(options, options.positional[1]);
  }
  std::fprintf(stderr, "litefs_cli: unknown command %s\n", command.c_str());
  printUsage();
  return 2;
}
