// Performance benchmarks for litefs.
//
// Every group runs against a fresh temporary directory.  Run the whole suite
// with `litefs_bench`, or a single group with `litefs_bench <substring>`.
//
// The numbers are meant to be read as "what this machine does with this code",
// not as a claim about any particular hardware.

#include <dirent.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "litefs/common/bytes.h"
#include "litefs/common/thread_pool.h"
#include "litefs/fuse/ufuse_server.h"
#include "litefs/kv/mvcc_store.h"
#include "litefs/meta/local_metadata_service.h"
#include "litefs/storage/local_chunk_store.h"
#include "litefs/storage/local_storage_client.h"
#include "litefs/usr/client.h"
#include "litefs/vfs/file_system.h"

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kChunkSize = 1U << 20;
constexpr uint32_t kBlockSize = 64U << 10;
constexpr size_t kPageSize = 4096;

double elapsedSeconds(Clock::time_point start) {
  return std::chrono::duration<double>(Clock::now() - start).count();
}

struct Measurement {
  std::string name;
  double seconds{0};
  uint64_t operations{0};
  uint64_t bytes{0};
};

void report(const Measurement& measurement) {
  const double per_second = measurement.seconds > 0
                                ? static_cast<double>(measurement.operations) / measurement.seconds
                                : 0.0;
  std::printf("  %-44s %8.3f s  %12.0f ops/s", measurement.name.c_str(), measurement.seconds,
              per_second);
  if (measurement.bytes > 0) {
    const double mib = static_cast<double>(measurement.bytes) / (1024.0 * 1024.0);
    std::printf("  %9.1f MiB/s", mib / measurement.seconds);
  }
  std::printf("\n");
  std::fflush(stdout);
}

[[noreturn]] void fail(const std::string& what) {
  std::fprintf(stderr, "benchmark failed: %s\n", what.c_str());
  std::exit(1);  // NOLINT(concurrency-mt-unsafe) the benchmark harness is single threaded
}

void check(const litefs::Status& status, const char* what) {
  if (!status.ok()) {
    fail(std::string(what) + ": " + status.toString());
  }
}

template<typename T>
void check(const litefs::Result<T>& result, const char* what) {
  if (!result.ok()) {
    fail(std::string(what) + ": " + result.status().toString());
  }
}

std::string pattern(size_t size, uint8_t seed = 0) {
  std::string data(size, '\0');
  for (size_t i = 0; i < size; ++i) {
    data[i] = static_cast<char>((i * 131 + seed) & 0xff);
  }
  return data;
}

void removeTree(const std::string& path) {
  DIR* dir = ::opendir(path.c_str());
  if (dir == nullptr) {
    ::unlink(path.c_str());
    return;
  }
  // NOLINTNEXTLINE(concurrency-mt-unsafe) private DIR handle
  while (const struct dirent* entry = ::readdir(dir)) {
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
  ::closedir(dir);
  ::rmdir(path.c_str());
}

class ScopedDirectory {
 public:
  ScopedDirectory() {
    std::string template_path = "/tmp/litefs-bench-XXXXXX";
    if (::mkdtemp(template_path.data()) == nullptr) {
      fail("mkdtemp");
    }
    path_ = template_path;
  }
  ~ScopedDirectory() { removeTree(path_); }

  ScopedDirectory(const ScopedDirectory&) = delete;
  ScopedDirectory& operator=(const ScopedDirectory&) = delete;

  [[nodiscard]] const std::string& path() const noexcept { return path_; }
  [[nodiscard]] std::string sub(const std::string& name) const { return path_ + "/" + name; }

 private:
  std::string path_;
};

std::unique_ptr<litefs::vfs::FileSystem> openFileSystem(const ScopedDirectory& directory) {
  litefs::vfs::FileSystemOptions options;
  options.meta_directory = directory.sub("meta");
  options.data_directory = directory.sub("data");
  options.chunk_size = kChunkSize;
  options.block_size = kBlockSize;
  options.sync_metadata = false;
  options.io_threads = 8;
  auto opened = litefs::vfs::FileSystem::open(options);
  check(opened, "open file system");
  return std::move(opened).value();
}

// ---------------------------------------------------------------------------
// Metadata key/value store
// ---------------------------------------------------------------------------

void benchKeyValueStore() {
  std::printf("[kv] transactional key/value store\n");
  using litefs::kv::MvccStore;
  using litefs::kv::MvccStoreOptions;

  for (const bool sync : {false, true}) {
    ScopedDirectory directory;
    MvccStoreOptions options;
    options.directory = directory.path();
    options.sync_on_commit = sync;
    MvccStore store(options);
    check(store.open(), "open store");

    const int transactions = sync ? 20000 : 200000;
    const auto start = Clock::now();
    for (int i = 0; i < transactions; ++i) {
      auto txn = store.begin();
      check(txn, "begin");
      check(txn.value()->put("key" + std::to_string(i), "value"), "put");
      check(txn.value()->commit(), "commit");
    }
    report(Measurement{sync ? "commit, fsync per batch" : "commit, no fsync", elapsedSeconds(start),
                       static_cast<uint64_t>(transactions), 0});

    const int reads = 200000;
    const auto read_start = Clock::now();
    for (int i = 0; i < reads; ++i) {
      auto txn = store.begin(/*read_only=*/true);
      check(txn, "begin");
      auto value = txn.value()->get("key" + std::to_string(i % transactions));
      check(value, "get");
      check(txn.value()->commit(), "commit");
    }
    report(Measurement{"read-only transaction", elapsedSeconds(read_start),
                       static_cast<uint64_t>(reads), 0});
  }

  // Group commit under concurrency: eight writers, disjoint keys.
  {
    ScopedDirectory directory;
    MvccStoreOptions options;
    options.directory = directory.path();
    options.sync_on_commit = true;
    MvccStore store(options);
    check(store.open(), "open store");

    constexpr int kThreads = 8;
    constexpr int kPerThread = 5000;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    const auto start = Clock::now();
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([&store, t] {
        for (int i = 0; i < kPerThread; ++i) {
          auto txn = store.begin();
          check(txn, "begin");
          check(txn.value()->put("t" + std::to_string(t) + "-" + std::to_string(i), "value"),
                "put");
          check(txn.value()->commit(), "commit");
        }
      });
    }
    for (std::thread& thread : threads) {
      thread.join();
    }
    report(Measurement{"8 threads, fsync per batch", elapsedSeconds(start),
                       static_cast<uint64_t>(kThreads * kPerThread), 0});
  }

  // A single hot key: every commit conflicts with its neighbours and retries.
  {
    ScopedDirectory directory;
    MvccStoreOptions options;
    options.directory = directory.path();
    options.sync_on_commit = false;
    MvccStore store(options);
    check(store.open(), "open store");
    {
      auto txn = store.begin();
      check(txn, "begin");
      check(txn.value()->put("counter", "0"), "put");
      check(txn.value()->commit(), "commit");
    }

    constexpr int kThreads = 8;
    constexpr int kPerThread = 2000;
    std::atomic<uint64_t> retries{0};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    const auto start = Clock::now();
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([&store, &retries] {
        for (int i = 0; i < kPerThread; ++i) {
          for (;;) {
            auto txn = store.begin();
            check(txn, "begin");
            auto current = txn.value()->get("counter");
            check(current, "get");
            const long value = std::stol(*current.value()) + 1;
            check(txn.value()->put("counter", std::to_string(value)), "put");
            const litefs::Status status = txn.value()->commit();
            if (status.ok()) {
              break;
            }
            retries.fetch_add(1, std::memory_order_relaxed);
            txn.value()->reset();
          }
        }
      });
    }
    for (std::thread& thread : threads) {
      thread.join();
    }
    const double seconds = elapsedSeconds(start);
    report(Measurement{"8 threads, one hot key (with retries)", seconds,
                       static_cast<uint64_t>(kThreads * kPerThread), 0});
    std::printf("  %-44s %12llu retries\n", "conflicts",
                static_cast<unsigned long long>(retries.load()));
  }
}

// ---------------------------------------------------------------------------
// Metadata namespace
// ---------------------------------------------------------------------------

void benchMetadata() {
  std::printf("[metadata] namespace operations\n");
  using litefs::kv::MvccStore;
  using litefs::kv::MvccStoreOptions;
  using litefs::meta::FileType;
  using litefs::meta::Inode;
  using litefs::meta::LocalMetadataService;

  ScopedDirectory directory;
  MvccStoreOptions options;
  options.directory = directory.path();
  options.sync_on_commit = false;
  MvccStore store(options);
  check(store.open(), "open store");
  LocalMetadataService metadata(store);
  check(metadata.format(), "format");

  const litefs::meta::InodeId root = litefs::meta::kRootInodeId;
  Inode attributes;
  attributes.type = FileType::kRegular;
  attributes.mode = 0644;

  constexpr int kFiles = 20000;
  const auto create_start = Clock::now();
  for (int i = 0; i < kFiles; ++i) {
    check(metadata.create(root, "file" + std::to_string(i), attributes), "create");
  }
  report(Measurement{"create", elapsedSeconds(create_start), kFiles, 0});

  const auto lookup_start = Clock::now();
  for (int i = 0; i < kFiles; ++i) {
    check(metadata.lookup(root, "file" + std::to_string(i)), "lookup");
  }
  report(Measurement{"lookup", elapsedSeconds(lookup_start), kFiles, 0});

  const auto getattr_start = Clock::now();
  for (int i = 0; i < kFiles; ++i) {
    check(metadata.getattr(litefs::meta::kRootInodeId + 1 + static_cast<uint64_t>(i)), "getattr");
  }
  report(Measurement{"getattr", elapsedSeconds(getattr_start), kFiles, 0});

  const auto readdir_start = Clock::now();
  std::string cursor;
  uint64_t entries = 0;
  for (;;) {
    auto page = metadata.readdir(root, cursor, 1024);
    check(page, "readdir");
    if (page.value().empty()) {
      break;
    }
    entries += page.value().size();
    cursor = page.value().back().name;
    if (page.value().size() < 1024) {
      break;
    }
  }
  report(Measurement{"readdir (paged)", elapsedSeconds(readdir_start), entries, 0});

  const auto unlink_start = Clock::now();
  for (int i = 0; i < kFiles; ++i) {
    check(metadata.unlink(root, "file" + std::to_string(i)), "unlink");
  }
  report(Measurement{"unlink", elapsedSeconds(unlink_start), kFiles, 0});
}

// ---------------------------------------------------------------------------
// Chunk storage
// ---------------------------------------------------------------------------

void benchChunkStore() {
  std::printf("[storage] chunk store (%u KiB chunks, %u KiB blocks)\n", kChunkSize / 1024,
              kBlockSize / 1024);
  using litefs::storage::ChunkId;
  using litefs::storage::LocalChunkStore;
  using litefs::storage::LocalChunkStoreOptions;
  using litefs::storage::LocalStorageClient;
  using litefs::storage::ReadIo;
  using litefs::storage::ReadOptions;
  using litefs::storage::WriteIo;
  using litefs::storage::WriteOptions;

  ScopedDirectory directory;
  LocalChunkStoreOptions options;
  options.directory = directory.path();
  options.chunk_size = kChunkSize;
  options.block_size = kBlockSize;
  auto store = std::make_shared<LocalChunkStore>(1, options);
  check(store->open(), "open chunk store");
  auto pool = std::make_shared<litefs::ThreadPool>(8);
  LocalStorageClient client(store, pool);

  constexpr size_t kChunks = 256;
  constexpr size_t kBatch = 16;
  const std::string payload = pattern(kChunkSize, 7);

  const auto write_start = Clock::now();
  for (size_t base = 0; base < kChunks; base += kBatch) {
    std::vector<WriteIo> writes;
    writes.reserve(kBatch);
    for (size_t i = 0; i < kBatch; ++i) {
      WriteIo request;
      request.chunk = ChunkId::make(0, 1, 0, static_cast<uint32_t>(base + i));
      request.offset = 0;
      request.data = litefs::asBytes(payload);
      writes.push_back(request);
    }
    client.batchWrite(writes);
    for (const WriteIo& request : writes) {
      check(request.status, "write chunk");
    }
  }
  report(Measurement{"sequential write, 16 chunks per batch", elapsedSeconds(write_start), kChunks,
                     kChunks * kChunkSize});

  std::vector<std::string> buffers(kBatch, std::string(kChunkSize, '\0'));
  const auto read_start = Clock::now();
  for (size_t base = 0; base < kChunks; base += kBatch) {
    std::vector<ReadIo> reads;
    reads.reserve(kBatch);
    for (size_t i = 0; i < kBatch; ++i) {
      ReadIo request;
      request.chunk = ChunkId::make(0, 1, 0, static_cast<uint32_t>(base + i));
      request.offset = 0;
      request.buffer = litefs::asMutableBytes(buffers[i]);
      reads.push_back(request);
    }
    client.batchRead(reads);
    for (const ReadIo& request : reads) {
      check(request.status, "read chunk");
    }
  }
  report(Measurement{"sequential read, 16 chunks per batch", elapsedSeconds(read_start), kChunks,
                     kChunks * kChunkSize});

  // Random 4 KiB accesses spread over the same chunks.
  constexpr int kOperations = 40000;
  std::mt19937 rng(1234);  // NOLINT(cert-msc32-c,cert-msc51-cpp) fixed seed keeps runs comparable
  const auto random_read_start = Clock::now();
  for (int done = 0; done < kOperations; done += static_cast<int>(kBatch)) {
    std::vector<ReadIo> reads;
    reads.reserve(kBatch);
    for (size_t i = 0; i < kBatch; ++i) {
      ReadIo request;
      request.chunk = ChunkId::make(0, 1, 0, static_cast<uint32_t>(rng() % kChunks));
      request.offset = (rng() % (kChunkSize / kPageSize)) * kPageSize;
      request.buffer = litefs::asMutableBytes(buffers[i]);
      reads.push_back(request);
    }
    client.batchRead(reads);
    for (const ReadIo& request : reads) {
      check(request.status, "random read");
    }
  }
  report(Measurement{"random 4 KiB read", elapsedSeconds(random_read_start), kOperations,
                     kOperations * kPageSize});

  const std::string page = pattern(kPageSize, 11);
  const auto random_write_start = Clock::now();
  for (int done = 0; done < kOperations; done += static_cast<int>(kBatch)) {
    std::vector<WriteIo> writes;
    writes.reserve(kBatch);
    for (size_t i = 0; i < kBatch; ++i) {
      WriteIo request;
      request.chunk = ChunkId::make(0, 1, 0, static_cast<uint32_t>(rng() % kChunks));
      request.offset = (rng() % (kChunkSize / kPageSize)) * kPageSize;
      request.data = litefs::asBytes(page);
      writes.push_back(request);
    }
    client.batchWrite(writes);
    for (const WriteIo& request : writes) {
      check(request.status, "random write");
    }
  }
  report(Measurement{"random 4 KiB write", elapsedSeconds(random_write_start), kOperations,
                     kOperations * kPageSize});

  const auto verify_start = Clock::now();
  for (size_t i = 0; i < kChunks; ++i) {
    check(store->verifyChunk(ChunkId::make(0, 1, 0, static_cast<uint32_t>(i))), "verify chunk");
  }
  report(Measurement{"verify every block of every chunk", elapsedSeconds(verify_start), kChunks,
                     kChunks * kChunkSize});
}

// ---------------------------------------------------------------------------
// File system
// ---------------------------------------------------------------------------

void benchFileSystem() {
  std::printf("[vfs] file system data path\n");
  using litefs::vfs::FileSystem;

  ScopedDirectory directory;
  auto file_system = openFileSystem(directory);
  const litefs::meta::InodeId root = litefs::meta::kRootInodeId;

  // One large file, written and read back in chunk-sized pieces.
  {
    FileSystem::Handle handle = 0;
    check(file_system->create(root, "big", 0644, 0, 0, &handle), "create");
    constexpr size_t kSize = 128U << 20;
    const std::string payload = pattern(kChunkSize, 3);

    const auto write_start = Clock::now();
    for (size_t offset = 0; offset < kSize; offset += kChunkSize) {
      check(file_system->write(handle, payload.data(), payload.size(), offset), "write");
    }
    report(
        Measurement{"write 128 MiB file", elapsedSeconds(write_start), kSize / kChunkSize, kSize});

    std::string buffer(kChunkSize, '\0');
    const auto read_start = Clock::now();
    for (size_t offset = 0; offset < kSize; offset += kChunkSize) {
      check(file_system->read(handle, buffer.data(), buffer.size(), offset), "read");
    }
    report(Measurement{"read 128 MiB file", elapsedSeconds(read_start), kSize / kChunkSize, kSize});

    const auto sync_start = Clock::now();
    check(file_system->fsync(handle), "fsync");
    report(Measurement{"fsync", elapsedSeconds(sync_start), 1, 0});
    check(file_system->release(handle), "release");
  }

  // Many small files: create, write, read, unlink.
  {
    constexpr int kFiles = 2000;
    const std::string payload = pattern(kPageSize, 5);
    std::string buffer(kPageSize, '\0');
    const auto start = Clock::now();
    for (int i = 0; i < kFiles; ++i) {
      const std::string name = "small" + std::to_string(i);
      FileSystem::Handle handle = 0;
      check(file_system->create(root, name, 0644, 0, 0, &handle), "create");
      check(file_system->write(handle, payload.data(), payload.size(), 0), "write");
      check(file_system->read(handle, buffer.data(), buffer.size(), 0), "read");
      check(file_system->release(handle), "release");
      check(file_system->unlink(root, name), "unlink");
    }
    report(Measurement{"create+write+read+unlink 4 KiB file", elapsedSeconds(start), kFiles,
                       static_cast<uint64_t>(kFiles) * kPageSize});
  }
}

void benchUserspaceClient() {
  std::printf("[usr] in-process client with batched IO\n");
  using litefs::usr::Client;
  using litefs::usr::IoBatch;
  using litefs::vfs::FileSystem;

  ScopedDirectory directory;
  auto file_system = openFileSystem(directory);
  Client client(*file_system, /*io_threads=*/8);

  constexpr size_t kFiles = 64;
  constexpr size_t kRequestSize = 256U << 10;
  std::vector<FileSystem::Handle> handles;
  std::vector<std::string> payloads;
  handles.reserve(kFiles);
  payloads.reserve(kFiles);
  for (size_t i = 0; i < kFiles; ++i) {
    FileSystem::Handle handle = 0;
    check(client.create("/file" + std::to_string(i), 0644, &handle).status(), "create");
    handles.push_back(handle);
    payloads.push_back(pattern(kRequestSize, static_cast<uint8_t>(i)));
  }

  IoBatch writes;
  for (size_t i = 0; i < kFiles; ++i) {
    writes.addWrite(handles[i], payloads[i].data(), payloads[i].size(), 0);
  }
  const auto write_start = Clock::now();
  client.submit(writes);
  for (const auto& request : writes.requests()) {
    check(request.status, "batched write");
  }
  report(Measurement{"64 x 256 KiB writes in one batch", elapsedSeconds(write_start), kFiles,
                     kFiles * kRequestSize});

  std::vector<std::string> buffers(kFiles, std::string(kRequestSize, '\0'));
  IoBatch reads;
  for (size_t i = 0; i < kFiles; ++i) {
    reads.addRead(handles[i], buffers[i].data(), buffers[i].size(), 0);
  }
  const auto read_start = Clock::now();
  client.submit(reads);
  for (const auto& request : reads.requests()) {
    check(request.status, "batched read");
  }
  report(Measurement{"64 x 256 KiB reads in one batch", elapsedSeconds(read_start), kFiles,
                     kFiles * kRequestSize});

  for (const FileSystem::Handle handle : handles) {
    check(client.close(handle), "close");
  }
}

// ---------------------------------------------------------------------------
// FUSE wire protocol
// ---------------------------------------------------------------------------

class ProtocolClient {
 public:
  explicit ProtocolClient(int fd) : fd_(fd), buffer_(4U << 20) {}

  void send(uint32_t opcode, uint64_t nodeid, const std::string& payload) {
    struct fuse_in_header header {};
    header.len = static_cast<uint32_t>(sizeof(header) + payload.size());
    header.opcode = opcode;
    header.unique = next_unique_++;
    header.nodeid = nodeid;
    header.pid = static_cast<uint32_t>(::getpid());
    std::string message;
    message.reserve(header.len);
    message.append(reinterpret_cast<const char*>(&header), sizeof(header));
    message.append(payload);
    const ssize_t written = ::send(fd_, message.data(), message.size(), MSG_NOSIGNAL);
    if (written != static_cast<ssize_t>(message.size())) {
      fail("send");
    }
  }

  int32_t receive(std::vector<uint8_t>* body) {
    const ssize_t size = ::recv(fd_, buffer_.data(), buffer_.size(), 0);
    if (size < static_cast<ssize_t>(sizeof(struct fuse_out_header))) {
      fail("receive");
    }
    struct fuse_out_header header {};
    std::memcpy(&header, buffer_.data(), sizeof(header));
    if (body != nullptr) {
      body->assign(buffer_.begin() + static_cast<long>(sizeof(header)),
                   buffer_.begin() + static_cast<long>(size));
    }
    return header.error;
  }

  int32_t call(uint32_t opcode, uint64_t nodeid, const std::string& payload,
               std::vector<uint8_t>* body = nullptr) {
    send(opcode, nodeid, payload);
    return receive(body);
  }

 private:
  int fd_;
  uint64_t next_unique_{1};
  std::vector<uint8_t> buffer_;
};

template<typename T>
std::string encode(const T& value, std::string_view tail = {}) {
  std::string out;
  out.append(reinterpret_cast<const char*>(&value), sizeof(T));
  out.append(tail);
  return out;
}

void benchProtocol() {
  std::printf("[fuse] wire protocol over a socketpair (no kernel mount)\n");
  using litefs::fuse::UfuseOptions;
  using litefs::fuse::UfuseServer;

  ::signal(SIGPIPE, SIG_IGN);
  ScopedDirectory directory;
  auto file_system = openFileSystem(directory);

  int pair[2] = {-1, -1};
  if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) != 0) {
    fail("socketpair");
  }
  const int buffer_bytes = 8 << 20;
  for (const int fd : pair) {
    ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer_bytes, sizeof(buffer_bytes));
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer_bytes, sizeof(buffer_bytes));
  }

  UfuseOptions options;
  options.worker_threads = 8;
  options.max_write = kChunkSize;
  options.max_read = kChunkSize;
  options.max_readahead = kChunkSize;
  UfuseServer server(*file_system, options);
  std::thread thread([&server, fd = pair[0]] {
    const litefs::Status status = server.serve(fd);
    if (!status.ok()) {
      std::fprintf(stderr, "ufuse server stopped: %s\n", status.toString().c_str());
    }
  });
  ProtocolClient client(pair[1]);

  struct fuse_init_in init {};
  init.major = FUSE_KERNEL_VERSION;
  init.minor = FUSE_KERNEL_MINOR_VERSION;
  init.max_readahead = kChunkSize;
  init.flags = FUSE_ASYNC_READ | FUSE_MAX_PAGES | FUSE_DO_READDIRPLUS;
  if (client.call(FUSE_INIT, 0, encode(init)) != 0) {
    fail("init");
  }

  struct fuse_create_in create {};
  create.flags = O_RDWR;
  create.mode = 0644;
  std::vector<uint8_t> body;
  const std::string name = "file";
  if (client.call(FUSE_CREATE, FUSE_ROOT_ID,
                  encode(create, std::string_view(name).substr(0, name.size() + 1)), &body) != 0) {
    fail("create");
  }
  struct {
    struct fuse_entry_out entry;
    struct fuse_open_out open;
  } created{};
  std::memcpy(&created, body.data(), sizeof(created));
  const uint64_t nodeid = created.entry.nodeid;
  const uint64_t handle = created.open.fh;

  // Fill the file with a chunk of data.
  const std::string payload = pattern(kChunkSize, 13);
  struct fuse_write_in write_in {};
  write_in.fh = handle;
  write_in.offset = 0;
  write_in.size = static_cast<uint32_t>(payload.size());
  std::string write_payload;
  write_payload.append(reinterpret_cast<const char*>(&write_in), sizeof(write_in));
  write_payload.append(payload);
  if (client.call(FUSE_WRITE, 0, write_payload) != 0) {
    fail("write");
  }

  constexpr int kOperations = 20000;
  const struct fuse_getattr_in getattr_in {};
  const auto getattr_start = Clock::now();
  for (int i = 0; i < kOperations; ++i) {
    if (client.call(FUSE_GETATTR, nodeid, encode(getattr_in)) != 0) {
      fail("getattr");
    }
  }
  report(Measurement{"GETATTR round trip", elapsedSeconds(getattr_start), kOperations, 0});

  struct fuse_read_in read_in {};
  read_in.fh = handle;
  read_in.offset = 0;
  read_in.size = kPageSize;
  const std::string read_payload = encode(read_in);
  const auto read_start = Clock::now();
  for (int i = 0; i < kOperations; ++i) {
    if (client.call(FUSE_READ, 0, read_payload) != 0) {
      fail("read");
    }
  }
  report(Measurement{"READ 4 KiB round trip", elapsedSeconds(read_start), kOperations,
                     static_cast<uint64_t>(kOperations) * kPageSize});

  struct fuse_write_in small_write {};
  small_write.fh = handle;
  small_write.offset = 0;
  small_write.size = kPageSize;
  std::string small_payload;
  small_payload.append(reinterpret_cast<const char*>(&small_write), sizeof(small_write));
  small_payload.append(pattern(kPageSize, 17));
  const auto write_start = Clock::now();
  for (int i = 0; i < kOperations; ++i) {
    if (client.call(FUSE_WRITE, 0, small_payload) != 0) {
      fail("write");
    }
  }
  report(Measurement{"WRITE 4 KiB round trip", elapsedSeconds(write_start), kOperations,
                     static_cast<uint64_t>(kOperations) * kPageSize});

  // Pipelined: send a window of requests before collecting any reply.
  constexpr int kWindow = 32;
  const auto pipelined_start = Clock::now();
  for (int i = 0; i < kOperations; i += kWindow) {
    for (int j = 0; j < kWindow; ++j) {
      client.send(FUSE_READ, 0, read_payload);
    }
    for (int j = 0; j < kWindow; ++j) {
      if (client.receive(nullptr) != 0) {
        fail("pipelined read");
      }
    }
  }
  report(Measurement{"READ 4 KiB, 32 in flight", elapsedSeconds(pipelined_start), kOperations,
                     static_cast<uint64_t>(kOperations) * kPageSize});

  client.call(FUSE_DESTROY, 0, {});
  server.requestStop();
  thread.join();
  ::close(pair[0]);
  ::close(pair[1]);
}

}  // namespace

int main(int argc, char** argv) {
  const std::string filter = argc > 1 ? argv[1] : "";
  struct Group {
    const char* name;
    void (*run)();
  };
  const Group groups[] = {
      {"kv", benchKeyValueStore}, {"metadata", benchMetadata},   {"storage", benchChunkStore},
      {"vfs", benchFileSystem},   {"usr", benchUserspaceClient}, {"fuse", benchProtocol},
  };

  for (const Group& group : groups) {
    if (!filter.empty() && std::string(group.name).find(filter) == std::string::npos) {
      continue;
    }
    group.run();
  }
  return 0;
}
