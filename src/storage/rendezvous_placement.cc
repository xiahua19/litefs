#include <algorithm>
#include <mutex>
#include <utility>

#include "litefs/storage/placement.h"

namespace litefs::storage {
namespace {

uint64_t mix64(uint64_t value) noexcept {
  value ^= value >> 33;
  value *= 0xff51afd7ed558ccdULL;
  value ^= value >> 33;
  value *= 0xc4ceb9fe1a85ec53ULL;
  value ^= value >> 33;
  return value;
}

}  // namespace

void RendezvousPlacement::addTarget(TargetId target) {
  std::unique_lock<std::shared_mutex> lock(mutex_);
  if (std::find(targets_.begin(), targets_.end(), target) == targets_.end()) {
    targets_.push_back(target);
  }
}

void RendezvousPlacement::removeTarget(TargetId target) {
  std::unique_lock<std::shared_mutex> lock(mutex_);
  targets_.erase(std::remove(targets_.begin(), targets_.end(), target), targets_.end());
}

std::vector<TargetId> RendezvousPlacement::targets() const {
  std::shared_lock<std::shared_mutex> lock(mutex_);
  return targets_;
}

uint64_t RendezvousPlacement::score(const ChunkId& chunk, TargetId target) noexcept {
  uint64_t hash = 0xcbf29ce484222325ULL;
  for (const uint8_t byte : chunk.bytes) {
    hash = mix64(hash ^ byte);
  }
  return mix64(hash ^ (static_cast<uint64_t>(target) + 0x9e3779b97f4a7c15ULL));
}

Result<std::vector<TargetId>> RendezvousPlacement::selectChain(const ChunkId& chunk,
                                                               size_t width) const {
  std::shared_lock<std::shared_mutex> lock(mutex_);
  if (targets_.empty()) {
    return Status::notFound("no storage target is available");
  }
  if (width == 0) {
    return Status::invalidArgument("chain width must be positive");
  }
  if (width > targets_.size()) {
    return Status::notFound("not enough storage targets for the requested chain width");
  }

  std::vector<std::pair<uint64_t, TargetId>> scored;
  scored.reserve(targets_.size());
  for (const TargetId target : targets_) {
    scored.emplace_back(score(chunk, target), target);
  }
  // Highest score first; ties broken by target id to keep the order stable.
  std::sort(scored.begin(), scored.end(), [](const auto& left, const auto& right) {
    if (left.first != right.first) {
      return left.first > right.first;
    }
    return left.second < right.second;
  });

  std::vector<TargetId> chain;
  chain.reserve(width);
  for (size_t i = 0; i < width; ++i) {
    chain.push_back(scored[i].second);
  }
  return chain;
}

}  // namespace litefs::storage
