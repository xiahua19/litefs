#include "litefs/storage/local_storage_client.h"

#include <algorithm>
#include <utility>

namespace litefs::storage {
namespace {

// Requests below this size are not worth a thread hand-off.
constexpr size_t kParallelThresholdBytes = size_t{128} * 1024U;

}  // namespace

LocalStorageClient::LocalStorageClient(std::shared_ptr<StorageTarget> target,
                                       std::shared_ptr<ThreadPool> pool)
    : target_(std::move(target)), pool_(std::move(pool)) {
  chunk_size_ = target_->chunkCapacity();
}

uint32_t LocalStorageClient::chunkSize() const {
  return chunk_size_;
}

void LocalStorageClient::batchRead(std::span<ReadIo> requests) {
  if (requests.empty()) {
    return;
  }
  auto run = [this](ReadIo& request) {
    auto result = target_->readChunk(request.chunk, request.offset, request.buffer, ReadOptions{});
    if (!result.ok()) {
      request.status = result.status();
      request.bytes_read = 0;
      return;
    }
    request.status = Status::success();
    request.bytes_read = result.value();
  };

  if (pool_ == nullptr || requests.size() == 1) {
    for (auto& request : requests) {
      run(request);
    }
    return;
  }

  const size_t workers = std::min(requests.size(), pool_->threadCount());
  if (workers <= 1) {
    for (auto& request : requests) {
      run(request);
    }
    return;
  }
  pool_->parallelFor(workers, [&requests, &run, workers](size_t worker) {
    for (size_t i = worker; i < requests.size(); i += workers) {
      run(requests[i]);
    }
  });
}

void LocalStorageClient::batchWrite(std::span<WriteIo> requests) {
  if (requests.empty()) {
    return;
  }
  auto run = [this](WriteIo& request) {
    request.status =
        target_->writeChunk(request.chunk, request.offset, request.data, WriteOptions{});
  };

  if (pool_ == nullptr || requests.size() == 1) {
    for (auto& request : requests) {
      run(request);
    }
    return;
  }

  size_t total_bytes = 0;
  for (const auto& request : requests) {
    total_bytes += request.data.size();
  }
  const size_t workers = std::min(requests.size(), pool_->threadCount());
  if (workers <= 1 || total_bytes < kParallelThresholdBytes) {
    for (auto& request : requests) {
      run(request);
    }
    return;
  }
  pool_->parallelFor(workers, [&requests, &run, workers](size_t worker) {
    for (size_t i = worker; i < requests.size(); i += workers) {
      run(requests[i]);
    }
  });
}

Status LocalStorageClient::removeChunks(std::span<const ChunkId> chunks) {
  Status result = Status::success();
  for (const auto& chunk : chunks) {
    const Status status = target_->removeChunk(chunk);
    if (!status.ok() && result.ok()) {
      result = status;
    }
  }
  return result;
}

Status LocalStorageClient::truncateChunk(const ChunkId& chunk, uint32_t length) {
  return target_->truncateChunk(chunk, length);
}

Status LocalStorageClient::syncChunks(std::span<const ChunkId> chunks) {
  Status result = Status::success();
  for (const auto& chunk : chunks) {
    const Status status = target_->syncChunk(chunk);
    if (!status.ok() && result.ok()) {
      result = status;
    }
  }
  return result;
}

Result<ChunkInfo> LocalStorageClient::queryChunk(const ChunkId& chunk) {
  return target_->queryChunk(chunk);
}

}  // namespace litefs::storage
