#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
#define OPENMEDIA_FLAC_SCAN_X64
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#if defined(__clang__) || defined(__GNUC__)
#define OPENMEDIA_TARGET_PCLMUL __attribute__((target("pclmul,ssse3")))
#else
#define OPENMEDIA_TARGET_PCLMUL
#endif
#endif

// The two loops that pass over every byte of a FLAC stream: the frame CRC-16 and the sync search.
namespace openmedia::flac_scan {

inline constexpr size_t NO_SYNC = static_cast<size_t>(-1);

// CRC-16 of RFC 9639 9.3: x^16 + x^15 + x^2 + 1, most significant bit first, starting from 0.
// TABLES[k][b] is the CRC of byte b followed by k zero bytes.
inline constexpr auto CRC16_TABLES = [] {
  std::array<std::array<uint16_t, 256>, 8> t {};
  for (unsigned i = 0; i < 256; i++) {
    unsigned crc = i << 8;
    for (int j = 0; j < 8; j++) crc = (crc & 0x8000) ? ((crc << 1) ^ 0x8005) : (crc << 1);
    t[0][i] = static_cast<uint16_t>(crc);
  }
  for (size_t k = 1; k < t.size(); k++) {
    for (size_t i = 0; i < 256; i++) {
      const unsigned prev = t[k - 1][i];
      t[k][i] = static_cast<uint16_t>((prev << 8) ^ t[0][prev >> 8]);
    }
  }
  return t;
}();

inline auto crc16Tables(const uint8_t* p, size_t n, uint16_t crc = 0) -> uint16_t {
  const auto& t = CRC16_TABLES;
  for (; n >= 8; p += 8, n -= 8) {
    crc = static_cast<uint16_t>(t[7][p[0] ^ (crc >> 8)] ^ t[6][p[1] ^ (crc & 0xFF)] ^
                                t[5][p[2]] ^ t[4][p[3]] ^ t[3][p[4]] ^ t[2][p[5]] ^
                                t[1][p[6]] ^ t[0][p[7]]);
  }
  for (; n > 0; ++p, --n) {
    crc = static_cast<uint16_t>((crc << 8) ^ t[0][(crc >> 8) ^ *p]);
  }
  return crc;
}

#if defined(OPENMEDIA_FLAC_SCAN_X64)
// x^n modulo the CRC polynomial.
constexpr auto crc16PowerOfX(unsigned n) -> int64_t {
  unsigned r = 1;
  for (unsigned i = 0; i < n; i++) r = (r & 0x8000) ? (((r << 1) ^ 0x8005) & 0xFFFF) : (r << 1);
  return r;
}

OPENMEDIA_TARGET_PCLMUL inline auto crc16Load(const uint8_t* p) -> __m128i {
  const __m128i reverse = _mm_set_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
  return _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)), reverse);
}

// Moves `acc` ahead by the distance `powers` was made for, and adds the block found there.
OPENMEDIA_TARGET_PCLMUL inline auto crc16Fold(__m128i acc, __m128i powers, __m128i next) -> __m128i {
  return _mm_xor_si128(next, _mm_xor_si128(_mm_clmulepi64_si128(acc, powers, 0x11),
                                           _mm_clmulepi64_si128(acc, powers, 0x00)));
}

// Folds the message down to 16 bytes that have the same CRC. Needs n >= 64.
OPENMEDIA_TARGET_PCLMUL inline auto crc16Pclmul(const uint8_t* p, size_t n) -> uint16_t {
  constexpr int64_t X128 = crc16PowerOfX(128), X192 = crc16PowerOfX(192);
  constexpr int64_t X512 = crc16PowerOfX(512), X576 = crc16PowerOfX(576);
  const __m128i by_64 = _mm_set_epi64x(X576, X512);
  const __m128i by_16 = _mm_set_epi64x(X192, X128);

  __m128i a = crc16Load(p);
  __m128i b = crc16Load(p + 16);
  __m128i c = crc16Load(p + 32);
  __m128i d = crc16Load(p + 48);
  for (p += 64, n -= 64; n >= 64; p += 64, n -= 64) {
    a = crc16Fold(a, by_64, crc16Load(p));
    b = crc16Fold(b, by_64, crc16Load(p + 16));
    c = crc16Fold(c, by_64, crc16Load(p + 32));
    d = crc16Fold(d, by_64, crc16Load(p + 48));
  }
  a = crc16Fold(a, by_16, b);
  a = crc16Fold(a, by_16, c);
  a = crc16Fold(a, by_16, d);
  for (; n >= 16; p += 16, n -= 16) a = crc16Fold(a, by_16, crc16Load(p));

  alignas(16) uint8_t rest[16];
  _mm_store_si128(reinterpret_cast<__m128i*>(rest), a);
  _mm_store_si128(reinterpret_cast<__m128i*>(rest), crc16Load(rest));
  return crc16Tables(p, n, crc16Tables(rest, sizeof(rest)));
}

inline auto hasPclmul() -> bool {
#if defined(_MSC_VER)
  int info[4] = {};
  __cpuid(info, 1);
  return (info[2] & (1 << 1)) != 0 && (info[2] & (1 << 9)) != 0; // PCLMULQDQ, SSSE3
#else
  return __builtin_cpu_supports("pclmul") && __builtin_cpu_supports("ssse3");
#endif
}
#endif

inline auto crc16(const uint8_t* p, size_t n) -> uint16_t {
#if defined(OPENMEDIA_FLAC_SCAN_X64)
  static const bool PCLMUL = hasPclmul();
  if (PCLMUL && n >= 64) return crc16Pclmul(p, n);
#endif
  return crc16Tables(p, n);
}

// Offset of the next frame sync word, or NO_SYNC. A sync takes two bytes, so
// a trailing 0xFF is never reported as one.
inline auto findSync(const uint8_t* p, size_t n) -> size_t {
  size_t i = 0;
#if defined(OPENMEDIA_FLAC_SCAN_X64)
  // Compressed audio has a 0xFF every 256 bytes, too often for memchr() to get up to speed.
  const __m128i first = _mm_set1_epi8(static_cast<char>(0xFF));
  const __m128i second = _mm_set1_epi8(static_cast<char>(0xF8));
  const __m128i second_mask = _mm_set1_epi8(static_cast<char>(0xFE));
  const auto matches = [&](size_t at) {
    const __m128i lead = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + at));
    const __m128i next = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + at + 1));
    return _mm_and_si128(_mm_cmpeq_epi8(lead, first),
                         _mm_cmpeq_epi8(_mm_and_si128(next, second_mask), second));
  };
  for (; i + 65 <= n; i += 64) {
    const __m128i a = matches(i), b = matches(i + 16), c = matches(i + 32), d = matches(i + 48);
    if (_mm_movemask_epi8(_mm_or_si128(_mm_or_si128(a, b), _mm_or_si128(c, d))) == 0) continue;
    const uint64_t bits = static_cast<uint64_t>(_mm_movemask_epi8(a)) |
                          static_cast<uint64_t>(_mm_movemask_epi8(b)) << 16 |
                          static_cast<uint64_t>(_mm_movemask_epi8(c)) << 32 |
                          static_cast<uint64_t>(_mm_movemask_epi8(d)) << 48;
    return i + static_cast<size_t>(std::countr_zero(bits));
  }
#endif
  while (i + 1 < n) {
    const auto* hit = static_cast<const uint8_t*>(memchr(p + i, 0xFF, n - 1 - i));
    if (!hit) break;
    i = static_cast<size_t>(hit - p);
    if ((p[i + 1] & 0xFE) == 0xF8) return i;
    ++i;
  }
  return NO_SYNC;
}

} // namespace openmedia::flac_scan
