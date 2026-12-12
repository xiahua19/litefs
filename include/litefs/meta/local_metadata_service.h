// Metadata service backed by a single-node transactional key/value store.
#pragma once

#include <functional>
#include <optional>

#include "litefs/kv/kv_store.h"
#include "litefs/meta/inode_id_allocator.h"
#include "litefs/meta/metadata_service.h"

namespace litefs::meta {

class LocalMetadataService final : public MetadataService {
 public:
  // `store` must outlive the service.  `first_inode_id` is the first id handed
  // out by a freshly formatted namespace.
  LocalMetadataService(kv::Store& store, InodeId first_inode_id = kRootInodeId + 1);

  Status format() override;
  Result<Inode> getattr(InodeId id) override;
  Result<InodeId> lookup(InodeId parent, std::string_view name) override;
  Result<std::vector<DirEntry>> readdir(InodeId parent, std::string_view after,
                                        size_t limit) override;
  Result<Inode> create(InodeId parent, std::string_view name, const Inode& attributes) override;
  Result<Inode> link(InodeId target, InodeId new_parent, std::string_view new_name) override;
  Status unlink(InodeId parent, std::string_view name) override;
  Status rmdir(InodeId parent, std::string_view name) override;
  Status rename(InodeId old_parent, std::string_view old_name, InodeId new_parent,
                std::string_view new_name, uint32_t flags) override;
  Status setattr(InodeId id, const SetAttr& attributes) override;
  Status extendSize(InodeId id, uint64_t size) override;
  Result<std::vector<InodeId>> listOrphans() override;
  Status removeInode(InodeId id) override;
  Result<InodeId> allocateInodeId() override;
  Status sync() override;

 private:
  // Runs `body` in a transaction, retrying on conflicts.
  Status runTransaction(bool read_only, const std::function<Status(kv::Transaction&)>& body);

  static Result<Inode> loadInode(kv::Transaction& txn, InodeId id);
  static Result<Inode> requireInode(kv::Transaction& txn, InodeId id);
  static Status storeInode(kv::Transaction& txn, const Inode& inode);
  static Result<DirEntry> requireDirEntry(kv::Transaction& txn, InodeId parent,
                                          std::string_view name);
  static Result<std::optional<DirEntry>> findDirEntry(kv::Transaction& txn, InodeId parent,
                                                      std::string_view name);
  static Status removeDirEntry(kv::Transaction& txn, InodeId parent, std::string_view name);

  Result<Inode> createInDirectory(InodeId parent, std::string_view name, const Inode& attributes);
  Status removeEntry(InodeId parent, std::string_view name, bool directory);

  kv::Store& store_;
  InodeIdAllocator allocator_;
};

}  // namespace litefs::meta
