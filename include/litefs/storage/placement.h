// Chunk placement: which targets store a chunk.
//
// This is the second extension point of the storage layer.  A single-node
// deployment returns one local target; a clustered one returns a chain of
// targets (head -> tail) that the chain client writes through.
#pragma once

#include <cstddef>
#include <shared_mutex>
#include <vector>

#include "litefs/common/status.h"
#include "litefs/storage/chunk_id.h"
#include "litefs/storage/storage_target.h"

namespace litefs::storage {

class PlacementPolicy {
 public:
  virtual ~PlacementPolicy() = default;

  // Returns `width` targets for `chunk`, ordered head first.  Returns an error
  // when fewer targets than requested are available.
  [[nodiscard]] virtual Result<std::vector<TargetId>> selectChain(const ChunkId& chunk,
                                                                  size_t width) const = 0;
};

// Rendezvous (highest random weight) hashing: adding or removing a target only
// moves the chunks that were assigned to it.
class RendezvousPlacement final : public PlacementPolicy {
 public:
  void addTarget(TargetId target);
  void removeTarget(TargetId target);
  [[nodiscard]] std::vector<TargetId> targets() const;

  [[nodiscard]] Result<std::vector<TargetId>> selectChain(const ChunkId& chunk,
                                                          size_t width) const override;

 private:
  [[nodiscard]] static uint64_t score(const ChunkId& chunk, TargetId target) noexcept;

  mutable std::shared_mutex mutex_;
  std::vector<TargetId> targets_;
};

}  // namespace litefs::storage
