// Chunk addressing.
//
// A chunk is the unit of allocation, checksumming and (in a clustered
// deployment) replication.  Its 16-byte id is laid out exactly like the 3FS
// chunk id:
//
//   [ tenant 1B ][ reserved 1B ][ inode 8B ][ track 2B ][ index 4B ]
//
// with every field stored big endian so that byte-wise comparison equals
// numeric comparison.  The mapping from a file offset to a chunk is pure
// arithmetic (offset / chunk_size), so the metadata layer never stores
// per-chunk records.
#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "litefs/common/status.h"

namespace litefs::storage {

struct ChunkId {
  static constexpr size_t kSize = 16;

  std::array<uint8_t, kSize> bytes{};

  [[nodiscard]] static ChunkId make(uint8_t tenant, uint64_t inode, uint16_t track,
                                    uint32_t index) noexcept;

  [[nodiscard]] uint8_t tenant() const noexcept { return bytes[0]; }
  [[nodiscard]] uint64_t inode() const noexcept;
  [[nodiscard]] uint16_t track() const noexcept;
  [[nodiscard]] uint32_t index() const noexcept;

  [[nodiscard]] bool isValid() const noexcept;
  [[nodiscard]] std::string toHex() const;
  [[nodiscard]] static Result<ChunkId> fromHex(std::string_view text);

  friend bool operator==(const ChunkId& left, const ChunkId& right) noexcept = default;
  friend auto operator<=>(const ChunkId& left, const ChunkId& right) noexcept = default;
};

struct ChunkIdHash {
  [[nodiscard]] size_t operator()(const ChunkId& id) const noexcept;
};

}  // namespace litefs::storage
