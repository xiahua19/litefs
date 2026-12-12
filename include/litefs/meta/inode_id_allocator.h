// Inode id allocator.
//
// Ids are handed out from blocks reserved in the key/value store: the high
// water mark is persisted once per block, so the store is touched once every
// `block_size` allocations.  Ids burned by aborted transactions are simply
// skipped.
#pragma once

#include <cstdint>
#include <mutex>

#include "litefs/common/status.h"
#include "litefs/kv/kv_store.h"
#include "litefs/meta/inode.h"

namespace litefs::meta {

class InodeIdAllocator {
 public:
  InodeIdAllocator(kv::Store& store, InodeId first_id, uint32_t block_size = 4096);

  [[nodiscard]] Result<InodeId> allocate();
  // Next id that would be handed out; useful for diagnostics.
  [[nodiscard]] InodeId peek() const;

 private:
  Status refill();

  kv::Store& store_;
  const InodeId first_id_;
  const uint32_t block_size_;
  mutable std::mutex mutex_;
  InodeId next_{0};
  InodeId limit_{0};
};

}  // namespace litefs::meta
