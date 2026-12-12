#include "litefs/meta/inode_id_allocator.h"

#include "litefs/common/bytes.h"
#include "litefs/meta/keys.h"

namespace litefs::meta {

InodeIdAllocator::InodeIdAllocator(kv::Store& store, InodeId first_id, uint32_t block_size)
    : store_(store), first_id_(first_id), block_size_(block_size == 0 ? 1 : block_size) {}

InodeId InodeIdAllocator::peek() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return next_ >= limit_ ? limit_ : next_;
}

Status InodeIdAllocator::refill() {
  auto txn_result = store_.begin(/*read_only=*/false);
  if (!txn_result.ok()) {
    return txn_result.status();
  }
  auto txn = std::move(txn_result).value();

  InodeId base = first_id_;
  auto stored = txn->snapshotGet(kNextInodeIdKey);
  if (!stored.ok()) {
    return stored.status();
  }
  if (stored.value().has_value() && stored.value()->size() == sizeof(InodeId)) {
    base = getFixed64(*stored.value(), 0);
  }
  if (base < first_id_) {
    base = first_id_;
  }

  std::string value;
  putFixed64(value, base + block_size_);
  LITEFS_RETURN_IF_ERROR(txn->put(kNextInodeIdKey, value));
  LITEFS_RETURN_IF_ERROR(txn->commit());

  next_ = base;
  limit_ = base + block_size_;
  return Status::success();
}

Result<InodeId> InodeIdAllocator::allocate() {
  std::lock_guard<std::mutex> guard(mutex_);
  if (next_ >= limit_) {
    LITEFS_RETURN_IF_ERROR(refill());
  }
  return next_++;
}

}  // namespace litefs::meta
