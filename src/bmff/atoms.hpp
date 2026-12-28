#pragma once

// Box types and other four-character codes.

#include <cstddef>
#include <cstdint>
#include <util/io_util.hpp>

namespace openmedia::bmff {

consteval auto ATOM(char a, char b, char c, char d) -> uint32_t {
  return magic_u32(a, b, c, d);
}

template<std::size_t N>
constexpr auto containsAtom(const uint32_t (&table)[N], uint32_t type) -> bool {
  for (const uint32_t t : table) {
    if (t == type) return true;
  }
  return false;
}

} // namespace openmedia::bmff
