// CRC32C (Castagnoli) checksums, used for chunk blocks, WAL records and
// checkpoints.  Uses the SSE4.2 instruction when the CPU supports it and falls
// back to a slice-by-8 table implementation otherwise.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "litefs/common/bytes.h"

#if defined(__x86_64__)
#include <nmmintrin.h>
#define LITEFS_CRC32C_X86 1
#endif

namespace litefs::detail {

constexpr std::array<std::array<uint32_t, 256>, 8> makeCrc32cTables() {
  std::array<std::array<uint32_t, 256>, 8> tables{};
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t crc = i;
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc & 1U) != 0U ? (crc >> 1) ^ 0x82f63b78U : crc >> 1;
    }
    tables[0][i] = crc;
  }
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t crc = tables[0][i];
    for (size_t slice = 1; slice < 8; ++slice) {
      crc = tables[0][crc & 0xffU] ^ (crc >> 8);
      tables[slice][i] = crc;
    }
  }
  return tables;
}

inline constexpr auto kCrc32cTables = makeCrc32cTables();

inline uint32_t crc32cSoftware(uint32_t crc, const uint8_t* data, size_t size) noexcept {
  const auto& t = kCrc32cTables;
  while (size >= 8) {
    const uint32_t low = loadFixed32(data) ^ crc;
    const uint32_t high = loadFixed32(data + 4);
    crc = t[7][low & 0xffU] ^ t[6][(low >> 8) & 0xffU] ^ t[5][(low >> 16) & 0xffU] ^
          t[4][low >> 24] ^ t[3][high & 0xffU] ^ t[2][(high >> 8) & 0xffU] ^
          t[1][(high >> 16) & 0xffU] ^ t[0][high >> 24];
    data += 8;
    size -= 8;
  }
  while (size > 0) {
    crc = t[0][(crc ^ *data) & 0xffU] ^ (crc >> 8);
    ++data;
    --size;
  }
  return crc;
}

#ifdef LITEFS_CRC32C_X86
inline bool cpuHasSse42() noexcept {
  static const bool supported = __builtin_cpu_supports("sse4.2") != 0;
  return supported;
}

// The target attribute lets the intrinsics inline without forcing -msse4.2 on
// the whole build; callers stay portable and are dispatched at run time.
__attribute__((target("sse4.2"))) inline uint32_t crc32cHardware(uint32_t crc, const uint8_t* data,
                                                                 size_t size) noexcept {
  uint64_t wide = crc;
  while (size >= 8) {
    uint64_t word = 0;
    std::memcpy(&word, data, sizeof(word));
    wide = _mm_crc32_u64(wide, word);
    data += 8;
    size -= 8;
  }
  crc = static_cast<uint32_t>(wide);
  while (size > 0) {
    crc = _mm_crc32_u8(crc, *data);
    ++data;
    --size;
  }
  return crc;
}
#endif

}  // namespace litefs::detail

namespace litefs {

// Extends a running CRC32C value (already in its inverted working form).
inline uint32_t crc32cExtend(uint32_t crc, ByteSpan data) noexcept {
#ifdef LITEFS_CRC32C_X86
  if (detail::cpuHasSse42()) {
    return detail::crc32cHardware(crc, data.data(), data.size());
  }
#endif
  return detail::crc32cSoftware(crc, data.data(), data.size());
}

inline uint32_t crc32c(ByteSpan data) noexcept {
  return ~crc32cExtend(0xffffffffU, data);
}

inline uint32_t crc32c(std::string_view text) noexcept {
  return crc32c(asBytes(text));
}

}  // namespace litefs
