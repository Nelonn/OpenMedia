#pragma once

#include <cstdint>

namespace openmedia {

/** Rescales a timestamp between two timescales without going through a wider
 * type: a nanosecond figure multiplied by a timescale overflows int64 after a few
 * hours, and media timestamps get that big routinely. */
inline auto rescaleTime(int64_t value, int64_t from, int64_t to) -> int64_t {
  if (from <= 0 || to <= 0) return 0;
  const int64_t whole = value / from;
  const int64_t remainder = value % from;
  return whole * to + (remainder * to) / from;
}

/** floor(value * mul / div), exact for mul >= 0 and 0 < div < 2^31 without a 128-bit type, which
 * MSVC has none of and clang targeting it cannot divide without compiler-rt. With
 * value = q * div + r and mul = a * div + b, r and b both below div:
 * value * mul / div = q * mul + r * a + r * b / div, where r * b < 2^62. */
inline auto mulDivFloor(int64_t value, int64_t mul, int64_t div) -> int64_t {
  if (div <= 0 || mul < 0) return 0;
  int64_t q = value / div;
  int64_t r = value % div;
  if (r < 0) {
    r += div;
    --q;
  }
  return q * mul + r * (mul / div) + r * (mul % div) / div;
}

inline auto nsToScale(int64_t ns, uint32_t timescale) -> int64_t {
  return rescaleTime(ns, 1'000'000'000, timescale);
}

inline auto scaleToNs(int64_t value, uint32_t timescale) -> int64_t {
  return rescaleTime(value, timescale, 1'000'000'000);
}

} // namespace openmedia
