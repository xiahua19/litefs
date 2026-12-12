// Metadata service: the namespace of inodes and directory entries.
//
// This is the seam a distributed implementation plugs into.  The local
// implementation stores everything in a transactional key/value store; a
// clustered one would keep the same operations and route them to a
// partitioned, replicated metadata store (FoundationDB in 3FS), turning every
// method below into an RPC.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "litefs/common/status.h"
#include "litefs/meta/inode.h"

namespace litefs::meta {

// rename(2) flags.
inline constexpr uint32_t kRenameNoReplace = 1U << 0;
inline constexpr uint32_t kRenameExchange = 1U << 1;

class MetadataService {
 public:
  virtual ~MetadataService() = default;

  // Creates the root directory.  Fails with kAlreadyExists if the namespace
  // is already formatted.
  virtual Status format() = 0;

  virtual Result<Inode> getattr(InodeId id) = 0;
  virtual Result<InodeId> lookup(InodeId parent, std::string_view name) = 0;

  // Lists directory entries after `after` (empty for the beginning).
  virtual Result<std::vector<DirEntry>> readdir(InodeId parent, std::string_view after,
                                                size_t limit) = 0;

  // Creates a regular file, a directory or a symbolic link.  The attribute
  // template supplies type, mode, owner and (for symlinks) the target; the
  // service assigns the id, link count and timestamps.
  virtual Result<Inode> create(InodeId parent, std::string_view name, const Inode& attributes) = 0;
  virtual Result<Inode> link(InodeId target, InodeId new_parent, std::string_view new_name) = 0;

  virtual Status unlink(InodeId parent, std::string_view name) = 0;
  virtual Status rmdir(InodeId parent, std::string_view name) = 0;
  virtual Status rename(InodeId old_parent, std::string_view old_name, InodeId new_parent,
                        std::string_view new_name, uint32_t flags) = 0;

  virtual Status setattr(InodeId id, const SetAttr& attributes) = 0;

  // Grows a file to `size` if it is currently shorter.  Used by the write
  // path, which must not resurrect a length that a concurrent truncate has
  // already invalidated.
  virtual Status extendSize(InodeId id, uint64_t size) = 0;

  // Inodes whose last link is gone but that are still referenced by an open
  // handle.  Reclaimed by the caller, which also owns the chunk garbage
  // collection.
  virtual Result<std::vector<InodeId>> listOrphans() = 0;
  virtual Status removeInode(InodeId id) = 0;

  virtual Result<InodeId> allocateInodeId() = 0;

  // Makes all metadata committed so far durable.
  virtual Status sync() = 0;
};

}  // namespace litefs::meta
