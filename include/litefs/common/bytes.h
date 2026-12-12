// Byte spans and explicit little-endian integer coding.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace litefs {

using ByteSpan = std::span<const uint8_t>;
using MutableByteSpan = std::span<uint8_t>;

inline ByteSpan asBytes(std::string_view text) noexcept {
  return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

inline MutableByteSpan asMutableBytes(std::span<char> buffer) noexcept {
  return {reinterpret_cast<uint8_t*>(buffer.data()), buffer.size()};
}

inline std::string_view asStringView(ByteSpan bytes) noexcept {
  return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

inline void putFixed16(std::string& dst, uint16_t value) {
  dst.push_back(static_cast<char>(value & 0xffU));
  dst.push_back(static_cast<char>((value >> 8) & 0xffU));
}

inline void putFixed32(std::string& dst, uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    dst.push_back(static_cast<char>((value >> shift) & 0xffU));
  }
}

inline void putFixed64(std::string& dst, uint64_t value) {
  for (int shift = 0; shift < 64; shift += 8) {
    dst.push_back(static_cast<char>((value >> shift) & 0xffU));
  }
}

inline uint16_t getFixed16(std::string_view src, size_t offset) noexcept {
  return static_cast<uint16_t>(static_cast<uint8_t>(src[offset]) |
                               (static_cast<uint16_t>(static_cast<uint8_t>(src[offset + 1])) << 8));
}

inline uint32_t getFixed32(std::string_view src, size_t offset) noexcept {
  uint32_t value = 0;
  for (int i = 0; i < 4; ++i) {
    value |= static_cast<uint32_t>(static_cast<uint8_t>(src[offset + static_cast<size_t>(i)]))
             << (8 * i);
  }
  return value;
}

inline uint64_t getFixed64(std::string_view src, size_t offset) noexcept {
  uint64_t value = 0;
  for (int i = 0; i < 8; ++i) {
    value |= static_cast<uint64_t>(static_cast<uint8_t>(src[offset + static_cast<size_t>(i)]))
             << (8 * i);
  }
  return value;
}

inline uint32_t loadFixed32(const uint8_t* src) noexcept {
  uint32_t value = 0;
  for (int i = 0; i < 4; ++i) {
    value |= static_cast<uint32_t>(src[i]) << (8 * i);
  }
  return value;
}

inline void storeFixed32(uint8_t* dst, uint32_t value) noexcept {
  for (int i = 0; i < 4; ++i) {
    dst[i] = static_cast<uint8_t>((value >> (8 * i)) & 0xffU);
  }
}

// Lexicographic successor of a byte string, used to build exclusive range
// ends.  Returns false when the input is all 0xff bytes (no successor).
inline bool incrementBytes(std::string& bytes) {
  for (size_t i = bytes.size(); i > 0; --i) {
    auto& byte = bytes[i - 1];
    if (static_cast<uint8_t>(byte) != 0xffU) {
      byte = static_cast<char>(static_cast<uint8_t>(byte) + 1);
      bytes.resize(i);
      return true;
    }
  }
  return false;
}

}  // namespace litefs
