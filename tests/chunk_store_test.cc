// Tests for the storage layer: the local chunk target, the placement policy
// and the chain-replicating client.

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "litefs/common/bytes.h"
#include "litefs/storage/chain_storage_client.h"
#include "litefs/storage/chunk_id.h"
#include "litefs/storage/local_chunk_store.h"
#include "litefs/storage/local_storage_client.h"
#include "litefs/storage/placement.h"
#include "test_framework.h"

namespace {

using litefs::ByteSpan;
using litefs::ErrorCode;
using litefs::MutableByteSpan;
using litefs::Result;
using litefs::Status;
using litefs::storage::ChainStorageClient;
using litefs::storage::ChunkId;
using litefs::storage::ChunkInfo;
using litefs::storage::LocalChunkStore;
using litefs::storage::LocalChunkStoreOptions;
using litefs::storage::LocalStorageClient;
using litefs::storage::ReadIo;
using litefs::storage::ReadOptions;
using litefs::storage::RendezvousPlacement;
using litefs::storage::StorageTarget;
using litefs::storage::TargetId;
using litefs::storage::WriteIo;
using litefs::storage::WriteOptions;
using litefs::testing::TempDir;

constexpr uint32_t kBlockSize = 4096;
constexpr uint32_t kChunkSize = 16 * kBlockSize;

std::string pattern(size_t size, uint8_t seed = 0) {
  std::string data(size, '\0');
  for (size_t i = 0; i < size; ++i) {
    data[i] = static_cast<char>((i * 31 + seed) & 0xff);
  }
  return data;
}

std::shared_ptr<LocalChunkStore> openStore(const TempDir& directory, const std::string& name,
                                           TargetId id) {
  LocalChunkStoreOptions options;
  options.directory = directory.sub(name);
  options.chunk_size = kChunkSize;
  options.block_size = kBlockSize;
  auto store = std::make_shared<LocalChunkStore>(id, options);
  const Status status = store->open();
  if (!status.ok()) {
    litefs::testing::reportFailure(__FILE__, __LINE__, status.toString());
    return nullptr;
  }
  return store;
}

// Finds the single chunk file below `<directory>/shards`.
std::string findChunkFile(const std::string& directory) {
  const std::string shards = directory + "/shards";
  DIR* root = ::opendir(shards.c_str());
  if (root == nullptr) {
    return {};
  }
  std::string found;
  // NOLINTNEXTLINE(concurrency-mt-unsafe) private DIR handle
  while (const struct dirent* shard = ::readdir(root)) {
    const std::string shard_path = shards + "/" + shard->d_name;
    DIR* inner = ::opendir(shard_path.c_str());
    if (inner == nullptr) {
      continue;
    }
    // NOLINTNEXTLINE(concurrency-mt-unsafe) private DIR handle
    while (const struct dirent* entry = ::readdir(inner)) {
      const std::string name = entry->d_name;
      if (name.size() > 4 && name.ends_with(".chk")) {
        found.assign(shard_path).append("/").append(name);
      }
    }
    ::closedir(inner);
  }
  ::closedir(root);
  return found;
}

// A target that can be switched off, to exercise failover.
class FaultyTarget final : public StorageTarget {
 public:
  explicit FaultyTarget(std::shared_ptr<StorageTarget> inner) : inner_(std::move(inner)) {}

  void setFailing(bool failing) { failing_ = failing; }

  [[nodiscard]] TargetId id() const override { return inner_->id(); }
  [[nodiscard]] uint32_t chunkCapacity() const override { return inner_->chunkCapacity(); }

  Result<ChunkInfo> queryChunk(const ChunkId& chunk) override {
    if (failing_) {
      return Status::ioError("target is down");
    }
    return inner_->queryChunk(chunk);
  }
  Status writeChunk(const ChunkId& chunk, uint32_t offset, ByteSpan data,
                    const WriteOptions& options) override {
    if (failing_) {
      return Status::ioError("target is down");
    }
    return inner_->writeChunk(chunk, offset, data, options);
  }
  Result<uint32_t> readChunk(const ChunkId& chunk, uint32_t offset, MutableByteSpan out,
                             const ReadOptions& options) override {
    if (failing_) {
      return Status::ioError("target is down");
    }
    return inner_->readChunk(chunk, offset, out, options);
  }
  Status truncateChunk(const ChunkId& chunk, uint32_t length) override {
    if (failing_) {
      return Status::ioError("target is down");
    }
    return inner_->truncateChunk(chunk, length);
  }
  Status removeChunk(const ChunkId& chunk) override {
    if (failing_) {
      return Status::ioError("target is down");
    }
    return inner_->removeChunk(chunk);
  }
  Status syncChunk(const ChunkId& chunk) override {
    if (failing_) {
      return Status::ioError("target is down");
    }
    return inner_->syncChunk(chunk);
  }

 private:
  std::shared_ptr<StorageTarget> inner_;
  bool failing_{false};
};

}  // namespace

LITEFS_TEST(chunk_write_and_read_round_trip) {
  TempDir directory;
  auto store = openStore(directory, "data", 1);
  REQUIRE(store != nullptr);
  const ChunkId chunk = ChunkId::make(0, 42, 0, 7);
  CHECK(chunk.inode() == 42);
  CHECK(chunk.index() == 7);

  const std::string data = pattern(3 * kBlockSize + 17, 3);
  REQUIRE_OK(store->writeChunk(chunk, 0, litefs::asBytes(data), WriteOptions{}));

  auto info = store->queryChunk(chunk);
  REQUIRE(info.ok());
  CHECK(info.value().length == data.size());
  CHECK(info.value().capacity == kChunkSize);

  std::string read_back(data.size(), '\0');
  auto bytes = store->readChunk(chunk, 0, litefs::asMutableBytes(read_back), ReadOptions{});
  REQUIRE(bytes.ok());
  CHECK(bytes.value() == data.size());
  CHECK(read_back == data);

  // A partial read starting in the middle of a block.
  std::string middle(100, '\0');
  auto partial =
      store->readChunk(chunk, kBlockSize + 5, litefs::asMutableBytes(middle), ReadOptions{});
  REQUIRE(partial.ok());
  CHECK(partial.value() == 100);
  CHECK(middle == data.substr(kBlockSize + 5, 100));
}

LITEFS_TEST(chunk_holes_read_as_zeroes) {
  TempDir directory;
  auto store = openStore(directory, "data", 1);
  REQUIRE(store != nullptr);
  const ChunkId chunk = ChunkId::make(0, 1, 0, 0);

  // Nothing written yet: the chunk is a hole.
  std::string nothing(64, 'x');
  auto empty = store->readChunk(chunk, 0, litefs::asMutableBytes(nothing), ReadOptions{});
  REQUIRE(empty.ok());
  CHECK(empty.value() == 0);

  const std::string tail = pattern(128, 9);
  REQUIRE_OK(store->writeChunk(chunk, 2 * kBlockSize, litefs::asBytes(tail), WriteOptions{}));

  std::string gap(2 * kBlockSize + 128, '\xff');
  auto read = store->readChunk(chunk, 0, litefs::asMutableBytes(gap), ReadOptions{});
  REQUIRE(read.ok());
  CHECK(read.value() == 2 * kBlockSize + 128);
  CHECK(std::all_of(gap.begin(), gap.begin() + 2 * static_cast<long>(kBlockSize),
                    [](char value) { return value == '\0'; }));
  CHECK(gap.compare(static_cast<size_t>(2) * kBlockSize, 128, tail) == 0);
}

LITEFS_TEST(chunk_reads_are_clamped_to_the_length) {
  TempDir directory;
  auto store = openStore(directory, "data", 1);
  REQUIRE(store != nullptr);
  const ChunkId chunk = ChunkId::make(0, 1, 0, 1);

  const std::string data = pattern(1000, 1);
  REQUIRE_OK(store->writeChunk(chunk, 0, litefs::asBytes(data), WriteOptions{}));

  std::string buffer(kChunkSize, '\0');
  auto read = store->readChunk(chunk, 0, litefs::asMutableBytes(buffer), ReadOptions{});
  REQUIRE(read.ok());
  CHECK(read.value() == 1000);

  auto past = store->readChunk(chunk, 1000, litefs::asMutableBytes(buffer), ReadOptions{});
  REQUIRE(past.ok());
  CHECK(past.value() == 0);

  CHECK(
      store->writeChunk(chunk, kChunkSize - 4, litefs::asBytes(std::string(8, 'x')), WriteOptions{})
          .code() == ErrorCode::kInvalidArgument);
}

LITEFS_TEST(chunk_truncate_and_remove) {
  TempDir directory;
  auto store = openStore(directory, "data", 1);
  REQUIRE(store != nullptr);
  const ChunkId chunk = ChunkId::make(0, 5, 0, 2);

  const std::string data = pattern(static_cast<size_t>(4) * kBlockSize, 5);
  REQUIRE_OK(store->writeChunk(chunk, 0, litefs::asBytes(data), WriteOptions{}));

  REQUIRE_OK(store->truncateChunk(chunk, kBlockSize));
  auto info = store->queryChunk(chunk);
  REQUIRE(info.ok());
  CHECK(info.value().length == kBlockSize);

  std::string buffer(kChunkSize, '\0');
  auto read = store->readChunk(chunk, 0, litefs::asMutableBytes(buffer), ReadOptions{});
  REQUIRE(read.ok());
  CHECK(read.value() == kBlockSize);
  CHECK(buffer.compare(0, kBlockSize, data.substr(0, kBlockSize)) == 0);

  // Growing the chunk exposes a hole rather than stale data.
  REQUIRE_OK(store->truncateChunk(chunk, 2 * kBlockSize));
  std::string grown(static_cast<size_t>(2) * kBlockSize, '\xff');
  read = store->readChunk(chunk, 0, litefs::asMutableBytes(grown), ReadOptions{});
  REQUIRE(read.ok());
  CHECK(read.value() == 2 * kBlockSize);
  CHECK(std::all_of(grown.begin() + kBlockSize, grown.end(),
                    [](char value) { return value == '\0'; }));

  REQUIRE_OK(store->removeChunk(chunk));
  info = store->queryChunk(chunk);
  REQUIRE(info.ok());
  CHECK(info.value().length == 0);
  CHECK(store->listChunks().value().empty());
}

LITEFS_TEST(chunk_detects_corruption) {
  TempDir directory;
  auto store = openStore(directory, "data", 1);
  REQUIRE(store != nullptr);
  const ChunkId chunk = ChunkId::make(0, 9, 0, 0);

  const std::string data = pattern(kBlockSize, 11);
  REQUIRE_OK(store->writeChunk(chunk, 0, litefs::asBytes(data), WriteOptions{}));
  REQUIRE_OK(store->verifyChunk(chunk));

  const std::string path = findChunkFile(directory.sub("data"));
  REQUIRE(!path.empty());
  const int fd = ::open(path.c_str(), O_RDWR);
  REQUIRE(fd >= 0);
  const uint8_t poisoned = 0xaa;
  REQUIRE(::pwrite(fd, &poisoned, 1, 40) == 1);
  ::close(fd);

  std::string buffer(kBlockSize, '\0');
  auto read = store->readChunk(chunk, 0, litefs::asMutableBytes(buffer), ReadOptions{});
  CHECK(read.status().code() == ErrorCode::kCorruption);
  CHECK(store->verifyChunk(chunk).code() == ErrorCode::kCorruption);

  // Verification can be turned off for recovery tooling.
  ReadOptions unverified;
  unverified.verify_checksum = false;
  auto raw = store->readChunk(chunk, 0, litefs::asMutableBytes(buffer), unverified);
  REQUIRE(raw.ok());
  CHECK(raw.value() == kBlockSize);
}

LITEFS_TEST(chunk_store_validates_its_configuration) {
  TempDir directory;
  LocalChunkStoreOptions options;
  options.directory = directory.sub("data");
  options.chunk_size = 4096;
  options.block_size = 3000;
  LocalChunkStore store(1, options);
  CHECK(store.open().code() == ErrorCode::kInvalidArgument);

  options.chunk_size = 4096;
  options.block_size = 4096;
  LocalChunkStore good(1, options);
  REQUIRE_OK(good.open());
  CHECK(good.open().code() == ErrorCode::kInvalidArgument);  // already open
  CHECK(good.chunkCapacity() == 4096);
}

LITEFS_TEST(chunk_ids_are_ordered_and_hex_encodable) {
  const ChunkId low = ChunkId::make(0, 1, 0, 1);
  const ChunkId high = ChunkId::make(0, 1, 0, 2);
  CHECK(low < high);
  CHECK(low != high);

  const std::string hex = low.toHex();
  CHECK(hex.size() == 2 * ChunkId::kSize);
  auto parsed = ChunkId::fromHex(hex);
  REQUIRE(parsed.ok());
  CHECK(parsed.value() == low);
  CHECK(!ChunkId::fromHex("zz").ok());
  CHECK(!ChunkId::fromHex(hex.substr(0, 10)).ok());
}

LITEFS_TEST(placement_is_stable_and_spreads_chunks) {
  RendezvousPlacement placement;
  placement.addTarget(1);
  placement.addTarget(2);
  placement.addTarget(3);
  CHECK(placement.targets().size() == 3);

  const ChunkId chunk = ChunkId::make(0, 77, 0, 3);
  auto chain = placement.selectChain(chunk, 3);
  REQUIRE(chain.ok());
  REQUIRE(chain.value().size() == 3);
  std::vector<TargetId> sorted = chain.value();
  std::sort(sorted.begin(), sorted.end());
  CHECK(sorted == (std::vector<TargetId>{1, 2, 3}));

  // The same chunk always lands on the same chain.
  auto again = placement.selectChain(chunk, 3);
  REQUIRE(again.ok());
  CHECK(again.value() == chain.value());

  CHECK(placement.selectChain(chunk, 4).status().code() == ErrorCode::kNotFound);

  // Removing a target only moves the chunks it owned.
  placement.removeTarget(2);
  auto reduced = placement.selectChain(chunk, 2);
  REQUIRE(reduced.ok());
  CHECK(reduced.value().size() == 2);
  CHECK(std::find(reduced.value().begin(), reduced.value().end(), 2U) == reduced.value().end());
}

LITEFS_TEST(local_client_batches_requests) {
  TempDir directory;
  auto store = openStore(directory, "data", 1);
  REQUIRE(store != nullptr);
  auto pool = std::make_shared<litefs::ThreadPool>(4);
  LocalStorageClient client(store, pool);
  CHECK(client.chunkSize() == kChunkSize);

  constexpr size_t kChunks = 8;
  std::vector<std::string> payloads;
  std::vector<WriteIo> writes;
  for (size_t i = 0; i < kChunks; ++i) {
    payloads.push_back(pattern(static_cast<size_t>(3) * kBlockSize, static_cast<uint8_t>(i)));
    WriteIo request;
    request.chunk = ChunkId::make(0, 1, 0, static_cast<uint32_t>(i));
    request.offset = 0;
    request.data = litefs::asBytes(payloads.back());
    writes.push_back(request);
  }
  client.batchWrite(writes);
  for (const WriteIo& request : writes) {
    CHECK_OK(request.status);
  }

  std::vector<std::string> buffers(kChunks, std::string(static_cast<size_t>(3) * kBlockSize, '\0'));
  std::vector<ReadIo> reads;
  for (size_t i = 0; i < kChunks; ++i) {
    ReadIo request;
    request.chunk = ChunkId::make(0, 1, 0, static_cast<uint32_t>(i));
    request.offset = 0;
    request.buffer = litefs::asMutableBytes(buffers[i]);
    reads.push_back(request);
  }
  client.batchRead(reads);
  for (size_t i = 0; i < kChunks; ++i) {
    CHECK_OK(reads[i].status);
    CHECK(reads[i].bytes_read == payloads[i].size());
    CHECK(buffers[i] == payloads[i]);
  }

  std::vector<ChunkId> chunks;
  for (size_t i = 0; i < kChunks; ++i) {
    chunks.push_back(ChunkId::make(0, 1, 0, static_cast<uint32_t>(i)));
  }
  CHECK_OK(client.syncChunks(chunks));
  CHECK_OK(client.removeChunks(chunks));
  for (const ChunkId& chunk : chunks) {
    auto info = client.queryChunk(chunk);
    REQUIRE(info.ok());
    CHECK(info.value().length == 0);
  }
}

LITEFS_TEST(chain_client_replicates_and_fails_over) {
  TempDir directory;
  std::vector<std::shared_ptr<StorageTarget>> targets;
  std::vector<std::shared_ptr<FaultyTarget>> wrappers;
  auto placement = std::make_shared<RendezvousPlacement>();
  for (TargetId id = 1; id <= 3; ++id) {
    auto store = openStore(directory, "target" + std::to_string(id), id);
    REQUIRE(store != nullptr);
    auto wrapper = std::make_shared<FaultyTarget>(store);
    wrappers.push_back(wrapper);
    targets.push_back(wrapper);
    placement->addTarget(id);
  }
  auto pool = std::make_shared<litefs::ThreadPool>(2);
  ChainStorageClient client(targets, placement, /*chain_width=*/3, kChunkSize, pool);

  const ChunkId chunk = ChunkId::make(0, 31, 0, 0);
  const std::string data = pattern(2 * kBlockSize + 100, 21);

  WriteIo write;
  write.chunk = chunk;
  write.offset = 0;
  write.data = litefs::asBytes(data);
  client.batchWrite(std::span<WriteIo>(&write, 1));
  REQUIRE_OK(write.status);

  // Every replica holds the chunk.
  for (const auto& wrapper : wrappers) {
    auto info = wrapper->queryChunk(chunk);
    REQUIRE(info.ok());
    CHECK(info.value().length == data.size());
  }

  std::string buffer(data.size(), '\0');
  ReadIo read;
  read.chunk = chunk;
  read.offset = 0;
  read.buffer = litefs::asMutableBytes(buffer);
  client.batchRead(std::span<ReadIo>(&read, 1));
  REQUIRE_OK(read.status);
  CHECK(read.bytes_read == data.size());
  CHECK(buffer == data);

  // Kill the tail: reads fall back to the next replica in the chain.
  auto chain = placement->selectChain(chunk, 3);
  REQUIRE(chain.ok());
  const TargetId tail = chain.value().back();
  for (const auto& wrapper : wrappers) {
    if (wrapper->id() == tail) {
      wrapper->setFailing(true);
    }
  }

  std::string fallback(data.size(), '\0');
  ReadIo second;
  second.chunk = chunk;
  second.offset = 0;
  second.buffer = litefs::asMutableBytes(fallback);
  client.batchRead(std::span<ReadIo>(&second, 1));
  REQUIRE_OK(second.status);
  CHECK(fallback == data);

  auto info = client.queryChunk(chunk);
  REQUIRE(info.ok());
  CHECK(info.value().length == data.size());

  // A write that cannot reach the tail is not acknowledged.
  const std::string update = pattern(kBlockSize, 33);
  WriteIo second_write;
  second_write.chunk = chunk;
  second_write.offset = 0;
  second_write.data = litefs::asBytes(update);
  client.batchWrite(std::span<WriteIo>(&second_write, 1));
  CHECK(!second_write.status.ok());

  // ... and once the tail is back, the chain converges again.
  for (const auto& wrapper : wrappers) {
    wrapper->setFailing(false);
  }
  WriteIo third;
  third.chunk = chunk;
  third.offset = 0;
  third.data = litefs::asBytes(update);
  client.batchWrite(std::span<WriteIo>(&third, 1));
  REQUIRE_OK(third.status);
  for (const auto& wrapper : wrappers) {
    std::string replica(kBlockSize, '\0');
    auto bytes = wrapper->readChunk(chunk, 0, litefs::asMutableBytes(replica), ReadOptions{});
    REQUIRE(bytes.ok());
    CHECK(replica == update);
  }

  std::vector<ChunkId> chunks = {chunk};
  CHECK_OK(client.removeChunks(chunks));
  for (const auto& wrapper : wrappers) {
    auto remaining = wrapper->queryChunk(chunk);
    REQUIRE(remaining.ok());
    CHECK(remaining.value().length == 0);
  }
}
