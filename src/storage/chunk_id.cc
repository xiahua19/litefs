#include "litefs/storage/chunk_id.h"

#include <algorithm>
#include <cstring>

namespace litefs::storage {
namespace {

int hexValue(char character) {
  if (character >= '0' && character <= '9') {
    return character - '0';
  }
  if (character >= 'a' && character <= 'f') {
    return character - 'a' + 10;
  }
  if (character >= 'A' && character <= 'F') {
    return character - 'A' + 10;
  }
  return -1;
}

uint64_t readBigEndian(const uint8_t* data, size_t size) {
  uint64_t value = 0;
  for (size_t i = 0; i < size; ++i) {
    value = (value << 8) | data[i];
  }
  return value;
}

void writeBigEndian(uint8_t* data, size_t size, uint64_t value) {
  for (size_t i = 0; i < size; ++i) {
    data[size - 1 - i] = static_cast<uint8_t>((value >> (8 * i)) & 0xffU);
  }
}

}  // namespace

ChunkId ChunkId::make(uint8_t tenant, uint64_t inode, uint16_t track, uint32_t index) noexcept {
  ChunkId id;
  id.bytes[0] = tenant;
  id.bytes[1] = 0;
  writeBigEndian(id.bytes.data() + 2, 8, inode);
  writeBigEndian(id.bytes.data() + 10, 2, track);
  writeBigEndian(id.bytes.data() + 12, 4, index);
  return id;
}

uint64_t ChunkId::inode() const noexcept {
  return readBigEndian(bytes.data() + 2, 8);
}

uint16_t ChunkId::track() const noexcept {
  return static_cast<uint16_t>(readBigEndian(bytes.data() + 10, 2));
}

uint32_t ChunkId::index() const noexcept {
  return static_cast<uint32_t>(readBigEndian(bytes.data() + 12, 4));
}

bool ChunkId::isValid() const noexcept {
  return std::ranges::any_of(bytes, [](uint8_t byte) { return byte != 0; });
}

std::string ChunkId::toHex() const {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string text;
  text.reserve(kSize * 2);
  for (const uint8_t byte : bytes) {
    text.push_back(kDigits[byte >> 4]);
    text.push_back(kDigits[byte & 0x0fU]);
  }
  return text;
}

Result<ChunkId> ChunkId::fromHex(std::string_view text) {
  if (text.size() != kSize * 2) {
    return Status::invalidArgument("chunk id must be 32 hexadecimal digits");
  }
  ChunkId id;
  for (size_t i = 0; i < kSize; ++i) {
    const int high = hexValue(text[2 * i]);
    const int low = hexValue(text[2 * i + 1]);
    if (high < 0 || low < 0) {
      return Status::invalidArgument("chunk id contains a non-hexadecimal digit");
    }
    id.bytes[i] = static_cast<uint8_t>((high << 4) | low);
  }
  return id;
}

size_t ChunkIdHash::operator()(const ChunkId& id) const noexcept {
  // FNV-1a over the 16 id bytes.
  uint64_t hash = 1469598103934665603ULL;
  for (const uint8_t byte : id.bytes) {
    hash ^= byte;
    hash *= 1099511628211ULL;
  }
  return static_cast<size_t>(hash);
}

}  // namespace litefs::storage
