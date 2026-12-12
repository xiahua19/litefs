#include "litefs/storage/chain_storage_client.h"

#include <algorithm>
#include <ranges>
#include <utility>

#include "litefs/common/log.h"

namespace litefs::storage {

ChainStorageClient::ChainStorageClient(std::vector<std::shared_ptr<StorageTarget>> targets,
                                       std::shared_ptr<PlacementPolicy> placement,
                                       size_t chain_width, uint32_t chunk_size,
                                       std::shared_ptr<ThreadPool> pool)
    : placement_(std::move(placement)),
      chain_width_(chain_width == 0 ? 1 : chain_width),
      chunk_size_(chunk_size),
      pool_(std::move(pool)) {
  for (auto& target : targets) {
    targets_[target->id()] = std::move(target);
  }
}

std::shared_ptr<StorageTarget> ChainStorageClient::findTarget(TargetId id) const {
  const auto it = targets_.find(id);
  return it == targets_.end() ? nullptr : it->second;
}

Result<std::vector<std::shared_ptr<StorageTarget>>> ChainStorageClient::chainFor(
    const ChunkId& chunk) const {
  auto selected = placement_->selectChain(chunk, chain_width_);
  if (!selected.ok()) {
    return selected.status();
  }
  std::vector<std::shared_ptr<StorageTarget>> chain;
  chain.reserve(selected.value().size());
  for (const TargetId id : selected.value()) {
    auto target = findTarget(id);
    if (target != nullptr) {
      chain.push_back(std::move(target));
    }
  }
  if (chain.empty()) {
    return Status::notFound("no reachable storage target for chunk " + chunk.toHex());
  }
  return chain;
}

void ChainStorageClient::batchRead(std::span<ReadIo> requests) {
  auto run = [this](ReadIo& request) {
    auto chain = chainFor(request.chunk);
    if (!chain.ok()) {
      request.status = chain.status();
      request.bytes_read = 0;
      return;
    }
    // Read from the tail: it holds the newest committed version.
    for (const auto& target : std::ranges::reverse_view(chain.value())) {
      auto result = target->readChunk(request.chunk, request.offset, request.buffer, ReadOptions{});
      if (result.ok()) {
        request.status = Status::success();
        request.bytes_read = result.value();
        return;
      }
      LITEFS_LOG(Warn, "read from target %u failed (%s), trying the next replica", target->id(),
                 result.status().toString().c_str());
      request.status = result.status();
    }
    request.bytes_read = 0;
  };

  if (pool_ == nullptr || requests.size() <= 1) {
    for (auto& request : requests) {
      run(request);
    }
    return;
  }
  const size_t workers = std::min(requests.size(), pool_->threadCount());
  pool_->parallelFor(workers, [&requests, &run, workers](size_t worker) {
    for (size_t i = worker; i < requests.size(); i += workers) {
      run(requests[i]);
    }
  });
}

void ChainStorageClient::batchWrite(std::span<WriteIo> requests) {
  auto run = [this](WriteIo& request) {
    auto chain = chainFor(request.chunk);
    if (!chain.ok()) {
      request.status = chain.status();
      return;
    }
    // Write head -> tail; the tail acks the write, as in chain replication.
    Status status = Status::success();
    for (const auto& target : chain.value()) {
      status = target->writeChunk(request.chunk, request.offset, request.data, WriteOptions{});
      if (!status.ok()) {
        LITEFS_LOG(Warn, "write to target %u failed (%s), continuing down the chain", target->id(),
                   status.toString().c_str());
      }
    }
    request.status = status;
  };

  if (pool_ == nullptr || requests.size() <= 1) {
    for (auto& request : requests) {
      run(request);
    }
    return;
  }
  const size_t workers = std::min(requests.size(), pool_->threadCount());
  pool_->parallelFor(workers, [&requests, &run, workers](size_t worker) {
    for (size_t i = worker; i < requests.size(); i += workers) {
      run(requests[i]);
    }
  });
}

Status ChainStorageClient::removeChunks(std::span<const ChunkId> chunks) {
  Status result = Status::success();
  for (const auto& chunk : chunks) {
    auto chain = chainFor(chunk);
    if (!chain.ok()) {
      if (result.ok()) {
        result = chain.status();
      }
      continue;
    }
    for (const auto& target : chain.value()) {
      const Status status = target->removeChunk(chunk);
      if (!status.ok() && result.ok()) {
        result = status;
      }
    }
  }
  return result;
}

Status ChainStorageClient::truncateChunk(const ChunkId& chunk, uint32_t length) {
  auto chain = chainFor(chunk);
  if (!chain.ok()) {
    return chain.status();
  }
  Status result = Status::success();
  for (const auto& target : chain.value()) {
    const Status status = target->truncateChunk(chunk, length);
    if (!status.ok() && result.ok()) {
      result = status;
    }
  }
  return result;
}

Status ChainStorageClient::syncChunks(std::span<const ChunkId> chunks) {
  Status result = Status::success();
  for (const auto& chunk : chunks) {
    auto chain = chainFor(chunk);
    if (!chain.ok()) {
      if (result.ok()) {
        result = chain.status();
      }
      continue;
    }
    for (const auto& target : chain.value()) {
      const Status status = target->syncChunk(chunk);
      if (!status.ok() && result.ok()) {
        result = status;
      }
    }
  }
  return result;
}

Result<ChunkInfo> ChainStorageClient::queryChunk(const ChunkId& chunk) {
  auto chain = chainFor(chunk);
  if (!chain.ok()) {
    return chain.status();
  }
  for (const auto& target : std::ranges::reverse_view(chain.value())) {
    auto info = target->queryChunk(chunk);
    if (info.ok()) {
      return info;
    }
  }
  return Status::notFound("chunk " + chunk.toHex() + " is not readable from any target");
}

}  // namespace litefs::storage
