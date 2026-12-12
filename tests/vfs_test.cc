// End-to-end tests for the file system layer and the in-process client.

#include <fcntl.h>

#include <algorithm>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "litefs/storage/local_chunk_store.h"
#include "litefs/usr/client.h"
#include "litefs/vfs/file_system.h"
#include "test_framework.h"

namespace {

using litefs::ErrorCode;
using litefs::Status;
using litefs::meta::InodeId;
using litefs::meta::SetAttr;
using litefs::storage::ChunkId;
using litefs::testing::TempDir;
using litefs::usr::Client;
using litefs::usr::IoBatch;
using litefs::vfs::FileSystem;
using litefs::vfs::FileSystemOptions;

constexpr uint32_t kBlockSize = 4096;
constexpr uint32_t kChunkSize = 16 * kBlockSize;  // 64 KiB, keeps the tests fast

std::string pattern(size_t size, uint8_t seed = 0) {
  std::string data(size, '\0');
  for (size_t i = 0; i < size; ++i) {
    data[i] = static_cast<char>((i * 131 + seed) & 0xff);
  }
  return data;
}

FileSystemOptions optionsFor(const TempDir& directory) {
  FileSystemOptions options;
  options.meta_directory = directory.sub("meta");
  options.data_directory = directory.sub("data");
  options.chunk_size = kChunkSize;
  options.block_size = kBlockSize;
  options.sync_metadata = false;
  options.io_threads = 4;
  return options;
}

std::unique_ptr<FileSystem> open(const TempDir& directory) {
  auto file_system = FileSystem::open(optionsFor(directory));
  if (!file_system.ok()) {
    litefs::testing::reportFailure(__FILE__, __LINE__, file_system.status().toString());
    return nullptr;
  }
  return std::move(file_system).value();
}

}  // namespace

LITEFS_TEST(vfs_create_write_and_read) {
  TempDir directory;
  auto fs = open(directory);
  REQUIRE(fs != nullptr);

  FileSystem::Handle handle = 0;
  auto created = fs->create(litefs::meta::kRootInodeId, "file", 0644, 0, 0, &handle);
  REQUIRE(created.ok());
  CHECK(created.value().size == 0);

  const std::string data = pattern(1000, 1);
  auto written = fs->write(handle, data.data(), data.size(), 0);
  REQUIRE(written.ok());
  CHECK(written.value() == data.size());

  auto inode = fs->getattr(created.value().id);
  REQUIRE(inode.ok());
  CHECK(inode.value().size == data.size());

  std::string buffer(2000, '\0');
  auto read = fs->read(handle, buffer.data(), buffer.size(), 0);
  REQUIRE(read.ok());
  CHECK(read.value() == data.size());
  CHECK(buffer.compare(0, data.size(), data) == 0);

  auto tail = fs->read(handle, buffer.data(), 100, 900);
  REQUIRE(tail.ok());
  CHECK(tail.value() == 100);
  CHECK(buffer.compare(0, 100, data.substr(900, 100)) == 0);

  auto past_eof = fs->read(handle, buffer.data(), 100, 5000);
  REQUIRE(past_eof.ok());
  CHECK(past_eof.value() == 0);

  REQUIRE_OK(fs->release(handle));
}

LITEFS_TEST(vfs_files_span_multiple_chunks) {
  TempDir directory;
  auto fs = open(directory);
  REQUIRE(fs != nullptr);

  FileSystem::Handle handle = 0;
  auto created = fs->create(litefs::meta::kRootInodeId, "big", 0644, 0, 0, &handle);
  REQUIRE(created.ok());

  const std::string data = pattern(5 * kChunkSize + 123, 7);
  REQUIRE_OK(fs->write(handle, data.data(), data.size(), 0));

  auto inode = fs->getattr(created.value().id);
  REQUIRE(inode.ok());
  CHECK(inode.value().size == data.size());

  std::string buffer(data.size(), '\0');
  auto read = fs->read(handle, buffer.data(), buffer.size(), 0);
  REQUIRE(read.ok());
  CHECK(read.value() == data.size());
  CHECK(buffer == data);

  // A read that starts in the middle of a chunk and crosses two more.
  std::string middle(2 * kChunkSize + 1, '\0');
  read = fs->read(handle, middle.data(), middle.size(), kChunkSize - 1);
  REQUIRE(read.ok());
  CHECK(read.value() == middle.size());
  CHECK(middle == data.substr(kChunkSize - 1, middle.size()));

  // Overwriting a range in the middle leaves the rest untouched.
  const std::string patch = pattern(100, 99);
  REQUIRE_OK(fs->write(handle, patch.data(), patch.size(), 2 * kChunkSize + 7));
  REQUIRE_OK(fs->read(handle, buffer.data(), buffer.size(), 0));
  CHECK(buffer.compare(0, 2 * kChunkSize + 7, data.substr(0, 2 * kChunkSize + 7)) == 0);
  CHECK(buffer.compare(2 * kChunkSize + 7, patch.size(), patch) == 0);
  CHECK(buffer.compare(2 * kChunkSize + 7 + patch.size(), 10,
                       data.substr(2 * kChunkSize + 7 + patch.size(), 10)) == 0);

  auto chunks = fs->chunkStore().listChunks();
  REQUIRE(chunks.ok());
  CHECK(chunks.value().size() == 6);
  REQUIRE_OK(fs->release(handle));
}

LITEFS_TEST(vfs_holes_read_as_zeroes) {
  TempDir directory;
  auto fs = open(directory);
  REQUIRE(fs != nullptr);

  FileSystem::Handle handle = 0;
  REQUIRE_OK(fs->create(litefs::meta::kRootInodeId, "sparse", 0644, 0, 0, &handle));

  const std::string data = pattern(500, 3);
  const uint64_t offset = 3 * kChunkSize + 17;
  REQUIRE_OK(fs->write(handle, data.data(), data.size(), offset));

  auto inode = fs->getattr(litefs::meta::kRootInodeId + 1);
  REQUIRE(inode.ok());
  CHECK(inode.value().size == offset + data.size());

  std::string buffer(offset + data.size(), '\xff');
  auto read = fs->read(handle, buffer.data(), buffer.size(), 0);
  REQUIRE(read.ok());
  CHECK(read.value() == buffer.size());
  CHECK(std::all_of(buffer.begin(), buffer.begin() + static_cast<long>(offset),
                    [](char value) { return value == '\0'; }));
  CHECK(buffer.compare(offset, data.size(), data) == 0);
  REQUIRE_OK(fs->release(handle));
}

LITEFS_TEST(vfs_truncate_releases_chunks) {
  TempDir directory;
  auto fs = open(directory);
  REQUIRE(fs != nullptr);

  FileSystem::Handle handle = 0;
  auto created = fs->create(litefs::meta::kRootInodeId, "file", 0644, 0, 0, &handle);
  REQUIRE(created.ok());
  const std::string data = pattern(static_cast<size_t>(4) * kChunkSize, 5);
  REQUIRE_OK(fs->write(handle, data.data(), data.size(), 0));

  SetAttr shrink;
  shrink.size = kChunkSize + 100;
  REQUIRE_OK(fs->setattr(created.value().id, shrink));

  auto inode = fs->getattr(created.value().id);
  REQUIRE(inode.ok());
  CHECK(inode.value().size == kChunkSize + 100);
  CHECK(inode.value().truncate_ver == 1);

  auto chunks = fs->chunkStore().listChunks();
  REQUIRE(chunks.ok());
  CHECK(chunks.value().size() == 2);

  std::string buffer(kChunkSize + 100, '\0');
  auto read = fs->read(handle, buffer.data(), buffer.size(), 0);
  REQUIRE(read.ok());
  CHECK(read.value() == buffer.size());
  CHECK(buffer == data.substr(0, buffer.size()));

  SetAttr clear;
  clear.size = 0;
  REQUIRE_OK(fs->setattr(created.value().id, clear));
  chunks = fs->chunkStore().listChunks();
  REQUIRE(chunks.ok());
  CHECK(chunks.value().empty());
  read = fs->read(handle, buffer.data(), buffer.size(), 0);
  REQUIRE(read.ok());
  CHECK(read.value() == 0);

  // Growing again exposes a hole rather than stale data.
  SetAttr grow;
  grow.size = 2 * kChunkSize;
  REQUIRE_OK(fs->setattr(created.value().id, grow));
  std::string grown(static_cast<size_t>(2) * kChunkSize, '\xff');
  read = fs->read(handle, grown.data(), grown.size(), 0);
  REQUIRE(read.ok());
  CHECK(read.value() == grown.size());
  CHECK(std::all_of(grown.begin(), grown.end(), [](char value) { return value == '\0'; }));
  REQUIRE_OK(fs->release(handle));
}

LITEFS_TEST(vfs_unlinked_files_survive_until_the_last_handle_closes) {
  TempDir directory;
  auto fs = open(directory);
  REQUIRE(fs != nullptr);

  FileSystem::Handle handle = 0;
  auto created = fs->create(litefs::meta::kRootInodeId, "doomed", 0644, 0, 0, &handle);
  REQUIRE(created.ok());
  const std::string data = pattern(static_cast<size_t>(2) * kChunkSize, 11);
  REQUIRE_OK(fs->write(handle, data.data(), data.size(), 0));

  REQUIRE_OK(fs->unlink(litefs::meta::kRootInodeId, "doomed"));
  CHECK(fs->lookup(litefs::meta::kRootInodeId, "doomed").status().code() == ErrorCode::kNotFound);

  // The inode and its data are still reachable through the handle.
  auto inode = fs->getattr(created.value().id);
  REQUIRE(inode.ok());
  CHECK(inode.value().isOrphan());
  std::string buffer(data.size(), '\0');
  auto read = fs->read(handle, buffer.data(), buffer.size(), 0);
  REQUIRE(read.ok());
  CHECK(buffer == data);

  REQUIRE_OK(fs->release(handle));
  CHECK(fs->getattr(created.value().id).status().code() == ErrorCode::kNotFound);
  auto chunks = fs->chunkStore().listChunks();
  REQUIRE(chunks.ok());
  CHECK(chunks.value().empty());
}

LITEFS_TEST(vfs_orphans_are_reclaimed_at_mount) {
  TempDir directory;
  InodeId orphan = 0;
  {
    auto fs = open(directory);
    REQUIRE(fs != nullptr);
    FileSystem::Handle handle = 0;
    auto created = fs->create(litefs::meta::kRootInodeId, "doomed", 0644, 0, 0, &handle);
    REQUIRE(created.ok());
    orphan = created.value().id;
    const std::string data = pattern(kChunkSize, 2);
    REQUIRE_OK(fs->write(handle, data.data(), data.size(), 0));
    REQUIRE_OK(fs->unlink(litefs::meta::kRootInodeId, "doomed"));
    // The handle is never released: the process "crashes" here.
  }

  auto fs = open(directory);
  REQUIRE(fs != nullptr);
  CHECK(fs->getattr(orphan).status().code() == ErrorCode::kNotFound);
  auto chunks = fs->chunkStore().listChunks();
  REQUIRE(chunks.ok());
  CHECK(chunks.value().empty());
  auto orphans = fs->metadata().listOrphans();
  REQUIRE(orphans.ok());
  CHECK(orphans.value().empty());
}

LITEFS_TEST(vfs_namespace_operations) {
  TempDir directory;
  auto fs = open(directory);
  REQUIRE(fs != nullptr);
  const InodeId root = litefs::meta::kRootInodeId;

  auto dir = fs->mkdir(root, "dir", 0755, 0, 0);
  REQUIRE(dir.ok());
  REQUIRE_OK(fs->create(dir.value().id, "b", 0644, 0, 0, nullptr));
  REQUIRE_OK(fs->create(dir.value().id, "a", 0644, 0, 0, nullptr));
  REQUIRE_OK(fs->create(root, "z", 0644, 0, 0, nullptr));

  auto entries = fs->readdir(dir.value().id, "", 0);
  REQUIRE(entries.ok());
  REQUIRE(entries.value().size() == 2);
  CHECK(entries.value()[0].name == "a");
  CHECK(entries.value()[1].name == "b");

  auto linked = fs->link(dir.value().id, root, "alias");
  CHECK(linked.status().code() == ErrorCode::kPermissionDenied);

  auto file = fs->lookup(dir.value().id, "a");
  REQUIRE(file.ok());
  auto hard = fs->link(file.value(), root, "hard");
  REQUIRE(hard.ok());
  CHECK(hard.value().nlink == 2);

  REQUIRE_OK(fs->rename(dir.value().id, "a", dir.value().id, "moved", 0));
  CHECK(fs->lookup(dir.value().id, "a").status().code() == ErrorCode::kNotFound);
  CHECK(fs->lookup(dir.value().id, "moved").ok());

  auto symlink = fs->symlink(root, "link", "dir/moved", 0, 0);
  REQUIRE(symlink.ok());
  auto target = fs->readlink(symlink.value().id);
  REQUIRE(target.ok());
  CHECK(target.value() == "dir/moved");

  CHECK(fs->rmdir(root, "dir").code() == ErrorCode::kNotEmpty);
  CHECK(fs->unlink(root, "dir").code() == ErrorCode::kIsDirectory);
  REQUIRE_OK(fs->unlink(dir.value().id, "b"));
  REQUIRE_OK(fs->unlink(dir.value().id, "moved"));
  REQUIRE_OK(fs->rmdir(root, "dir"));
  CHECK(fs->lookup(root, "dir").status().code() == ErrorCode::kNotFound);

  auto stats = fs->statfs();
  REQUIRE(stats.ok());
  CHECK(stats.value().total_bytes > 0);
  CHECK(stats.value().free_bytes <= stats.value().total_bytes);
}

LITEFS_TEST(vfs_rejects_invalid_operations) {
  TempDir directory;
  auto fs = open(directory);
  REQUIRE(fs != nullptr);
  const InodeId root = litefs::meta::kRootInodeId;

  auto dir = fs->mkdir(root, "dir", 0755, 0, 0);
  REQUIRE(dir.ok());
  CHECK(fs->open(dir.value().id, O_WRONLY).status().code() == ErrorCode::kIsDirectory);

  FileSystem::Handle handle = 0;
  auto created = fs->create(root, "file", 0644, 0, 0, &handle);
  REQUIRE(created.ok());
  REQUIRE_OK(fs->release(handle));

  auto read_only = fs->open(created.value().id, O_RDONLY);
  REQUIRE(read_only.ok());
  const std::string data = "x";
  CHECK(fs->write(read_only.value(), data.data(), data.size(), 0).status().code() ==
        ErrorCode::kPermissionDenied);
  REQUIRE_OK(fs->release(read_only.value()));

  CHECK(fs->read(12345, nullptr, 0, 0).status().code() == ErrorCode::kNotFound);
  CHECK(fs->release(12345).code() == ErrorCode::kNotFound);
  CHECK(fs->create(root, "file", 0644, 0, 0, nullptr).status().code() == ErrorCode::kAlreadyExists);
  CHECK(fs->lookup(999999, "x").status().code() == ErrorCode::kNotFound);
}

LITEFS_TEST(vfs_data_survives_a_remount) {
  TempDir directory;
  InodeId id = 0;
  std::string data = pattern(3 * kChunkSize + 77, 13);
  {
    auto fs = open(directory);
    REQUIRE(fs != nullptr);
    FileSystem::Handle handle = 0;
    auto created = fs->create(litefs::meta::kRootInodeId, "file", 0644, 0, 0, &handle);
    REQUIRE(created.ok());
    id = created.value().id;
    REQUIRE_OK(fs->write(handle, data.data(), data.size(), 0));
    REQUIRE_OK(fs->fsync(handle));
    REQUIRE_OK(fs->release(handle));
    REQUIRE_OK(fs->sync());
  }

  auto fs = open(directory);
  REQUIRE(fs != nullptr);
  auto handle = fs->open(id, O_RDONLY);
  REQUIRE(handle.ok());
  std::string buffer(data.size(), '\0');
  auto read = fs->read(handle.value(), buffer.data(), buffer.size(), 0);
  REQUIRE(read.ok());
  CHECK(buffer == data);
  REQUIRE_OK(fs->release(handle.value()));
}

LITEFS_TEST(vfs_concurrent_writers) {
  TempDir directory;
  auto fs = open(directory);
  REQUIRE(fs != nullptr);

  constexpr int kWriters = 4;
  constexpr int kFiles = 8;
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  threads.reserve(kWriters);
  for (int writer = 0; writer < kWriters; ++writer) {
    threads.emplace_back([&fs, &failures, writer] {
      for (int index = 0; index < kFiles; ++index) {
        const std::string name = "w" + std::to_string(writer) + "-" + std::to_string(index);
        FileSystem::Handle handle = 0;
        auto created = fs->create(litefs::meta::kRootInodeId, name, 0644, 0, 0, &handle);
        if (!created.ok()) {
          failures.fetch_add(1);
          continue;
        }
        const std::string data =
            pattern(2 * kChunkSize + writer * 31 + index, static_cast<uint8_t>(writer));
        if (!fs->write(handle, data.data(), data.size(), 0).ok()) {
          failures.fetch_add(1);
        }
        std::string buffer(data.size(), '\0');
        auto read = fs->read(handle, buffer.data(), buffer.size(), 0);
        if (!read.ok() || buffer != data) {
          failures.fetch_add(1);
        }
        if (!fs->release(handle).ok()) {
          failures.fetch_add(1);
        }
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  CHECK(failures.load() == 0);

  auto entries = fs->readdir(litefs::meta::kRootInodeId, "", 0);
  REQUIRE(entries.ok());
  CHECK(entries.value().size() == static_cast<size_t>(kWriters * kFiles));
}

LITEFS_TEST(vfs_garbage_collection_drops_unreachable_chunks) {
  TempDir directory;
  auto fs = open(directory);
  REQUIRE(fs != nullptr);

  // A chunk that belongs to no live inode.
  const ChunkId stray = ChunkId::make(0, 999999, 0, 0);
  const std::string data = pattern(kBlockSize, 1);
  REQUIRE_OK(fs->chunkStore().writeChunk(stray, 0, litefs::asBytes(data),
                                         litefs::storage::WriteOptions{}));

  FileSystem::Handle handle = 0;
  REQUIRE_OK(fs->create(litefs::meta::kRootInodeId, "keep", 0644, 0, 0, &handle));
  REQUIRE_OK(fs->write(handle, data.data(), data.size(), 0));
  REQUIRE_OK(fs->release(handle));

  REQUIRE_OK(fs->collectGarbage());
  auto chunks = fs->chunkStore().listChunks();
  REQUIRE(chunks.ok());
  REQUIRE(chunks.value().size() == 1);
  CHECK(chunks.value()[0] != stray);
  REQUIRE_OK(fs->verifyChunks());
}

LITEFS_TEST(usr_client_resolves_paths) {
  TempDir directory;
  auto fs = open(directory);
  REQUIRE(fs != nullptr);
  Client client(*fs);

  REQUIRE_OK(client.mkdir("/a", 0755).status());
  REQUIRE_OK(client.mkdir("/a/b", 0755).status());
  FileSystem::Handle handle = 0;
  REQUIRE_OK(client.create("/a/b/file", 0644, &handle).status());
  const std::string data = pattern(2000, 4);
  REQUIRE_OK(client.write(handle, data.data(), data.size(), 0).status());
  REQUIRE_OK(client.close(handle));

  auto stat = client.stat("/a/b/file");
  REQUIRE(stat.ok());
  CHECK(stat.value().size == data.size());

  // "." and ".." are resolved while walking.
  auto same = client.stat("/a/./b/../b/file");
  REQUIRE(same.ok());
  CHECK(same.value().id == stat.value().id);

  // A symlink is followed by stat() but not by lstat().
  REQUIRE_OK(client.symlink("/a/b/file", "/link").status());
  auto followed = client.stat("/link");
  REQUIRE(followed.ok());
  CHECK(followed.value().id == stat.value().id);
  auto not_followed = client.lstat("/link");
  REQUIRE(not_followed.ok());
  CHECK(not_followed.value().isSymlink());
  auto target = client.readlink("/link");
  REQUIRE(target.ok());
  CHECK(target.value() == "/a/b/file");

  // A relative symlink is resolved against its own directory.
  REQUIRE_OK(client.symlink("b/file", "/a/relative").status());
  auto relative = client.stat("/a/relative");
  REQUIRE(relative.ok());
  CHECK(relative.value().id == stat.value().id);

  // A symlink loop is reported rather than followed forever.
  REQUIRE_OK(client.symlink("/loop-b", "/loop-a").status());
  REQUIRE_OK(client.symlink("/loop-a", "/loop-b").status());
  CHECK(client.stat("/loop-a").status().code() == ErrorCode::kLoop);

  auto entries = client.readdir("/a/b");
  REQUIRE(entries.ok());
  REQUIRE(entries.value().size() == 1);
  CHECK(entries.value()[0].name == "file");

  auto root = client.stat("/");
  REQUIRE(root.ok());
  CHECK(root.value().isDirectory());
  CHECK(client.stat("/missing").status().code() == ErrorCode::kNotFound);
  CHECK(client.unlink("/missing").code() == ErrorCode::kNotFound);
  CHECK(client.rmdir("/a").code() == ErrorCode::kNotEmpty);
  REQUIRE_OK(client.unlink("/a/b/file"));
  REQUIRE_OK(client.unlink("/a/relative"));
  REQUIRE_OK(client.rmdir("/a/b"));
  REQUIRE_OK(client.rmdir("/a"));
  REQUIRE_OK(client.rename("/link", "/moved"));
  CHECK(client.lstat("/moved").ok());
}

LITEFS_TEST(usr_client_submits_batches) {
  TempDir directory;
  auto fs = open(directory);
  REQUIRE(fs != nullptr);
  Client client(*fs, /*io_threads=*/4);

  constexpr size_t kFiles = 8;
  std::vector<FileSystem::Handle> handles;
  std::vector<std::string> payloads;
  for (size_t i = 0; i < kFiles; ++i) {
    FileSystem::Handle handle = 0;
    REQUIRE_OK(client.create("/file" + std::to_string(i), 0644, &handle).status());
    handles.push_back(handle);
    payloads.push_back(pattern(static_cast<size_t>(2) * kChunkSize + i, static_cast<uint8_t>(i)));
  }

  IoBatch writes;
  for (size_t i = 0; i < kFiles; ++i) {
    writes.addWrite(handles[i], payloads[i].data(), payloads[i].size(), 0);
  }
  client.submit(writes);
  for (const auto& request : writes.requests()) {
    CHECK_OK(request.status);
    CHECK(request.transferred == request.size);
  }

  std::vector<std::string> buffers(kFiles);
  for (std::string& buffer : buffers) {
    buffer.resize(static_cast<size_t>(2) * kChunkSize + kFiles);
  }
  IoBatch reads;
  for (size_t i = 0; i < kFiles; ++i) {
    reads.addRead(handles[i], buffers[i].data(), buffers[i].size(), 0);
  }
  client.submit(reads);
  for (size_t i = 0; i < kFiles; ++i) {
    CHECK_OK(reads.requests()[i].status);
    CHECK(reads.requests()[i].transferred == payloads[i].size());
    CHECK(buffers[i].compare(0, payloads[i].size(), payloads[i]) == 0);
  }

  IoBatch mixed;
  std::string extra = pattern(64, 200);
  mixed.addWrite(handles[0], extra.data(), extra.size(), payloads[0].size());
  mixed.addRead(handles[1], buffers[1].data(), 10, 0);
  client.submit(mixed);
  CHECK_OK(mixed.requests()[0].status);
  CHECK_OK(mixed.requests()[1].status);
  CHECK(mixed.requests()[1].transferred == 10);

  for (const FileSystem::Handle handle : handles) {
    REQUIRE_OK(client.close(handle));
  }
}
