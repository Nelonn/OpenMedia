#pragma once

#include <util/io_util.hpp>

#include <cassert>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

namespace openmedia::bmff {

// Four-character codes, as the big-endian number a box header stores. `\xA9` spells the
// copyright sign QuickTime's own tag names start with.
consteval auto fourcc(const char (&s)[5]) -> uint32_t {
  return (static_cast<uint32_t>(static_cast<uint8_t>(s[0])) << 24) |
         (static_cast<uint32_t>(static_cast<uint8_t>(s[1])) << 16) |
         (static_cast<uint32_t>(static_cast<uint8_t>(s[2])) << 8) |
         static_cast<uint32_t>(static_cast<uint8_t>(s[3]));
}

inline auto fourccOf(std::string_view s) -> uint32_t {
  uint32_t v = 0;
  for (size_t i = 0; i < 4; ++i) {
    v = (v << 8) | (i < s.size() ? static_cast<uint8_t>(s[i]) : static_cast<uint8_t>(' '));
  }
  return v;
}

// Builds boxes in memory. begin() opens a box whose size end() fills in, so nesting is just
// nesting; a box that outgrows 32 bits is re-headed with a 64-bit size.
class BoxWriter {
  std::vector<uint8_t> buf_;
  std::vector<size_t> open_;

  auto grow(size_t n) -> uint8_t* {
    const size_t at = buf_.size();
    buf_.resize(at + n);
    return buf_.data() + at;
  }

public:
  BoxWriter() = default;

  void begin(uint32_t type) {
    open_.push_back(buf_.size());
    u32(0);
    u32(type);
  }

  // A FullBox: version and 24 bits of flags follow the header.
  void beginFull(uint32_t type, uint8_t version, uint32_t flags = 0) {
    begin(type);
    u8(version);
    u24(flags);
  }

  void end() {
    assert(!open_.empty());
    const size_t start = open_.back();
    open_.pop_back();
    const uint64_t size = buf_.size() - start;
    if (size <= UINT32_MAX) {
      store_u32_be(buf_.data() + start, static_cast<uint32_t>(size));
      return;
    }
    // size = 1 announces a 64-bit largesize after the type.
    buf_.insert(buf_.begin() + static_cast<ptrdiff_t>(start + 8), 8, 0);
    store_u32_be(buf_.data() + start, 1);
    store_u64_be(buf_.data() + start + 8, size + 8);
  }

  auto depth() const noexcept -> size_t { return open_.size(); }

  auto u8(uint8_t v) -> BoxWriter& {
    *grow(1) = v;
    return *this;
  }
  auto u16(uint16_t v) -> BoxWriter& {
    store_u16_be(grow(2), v);
    return *this;
  }
  auto u24(uint32_t v) -> BoxWriter& {
    store_u24_be(grow(3), v);
    return *this;
  }
  auto u32(uint32_t v) -> BoxWriter& {
    store_u32_be(grow(4), v);
    return *this;
  }
  auto u64(uint64_t v) -> BoxWriter& {
    store_u64_be(grow(8), v);
    return *this;
  }
  auto i16(int16_t v) -> BoxWriter& { return u16(static_cast<uint16_t>(v)); }
  auto i32(int32_t v) -> BoxWriter& { return u32(static_cast<uint32_t>(v)); }
  auto i64(int64_t v) -> BoxWriter& { return u64(static_cast<uint64_t>(v)); }

  auto bytes(std::span<const uint8_t> data) -> BoxWriter& {
    if (!data.empty()) std::memcpy(grow(data.size()), data.data(), data.size());
    return *this;
  }
  auto str(std::string_view s) -> BoxWriter& {
    return bytes({reinterpret_cast<const uint8_t*>(s.data()), s.size()});
  }
  // NUL-terminated.
  auto cstr(std::string_view s) -> BoxWriter& {
    str(s);
    return u8(0);
  }
  auto zeros(size_t n) -> BoxWriter& {
    if (n) std::memset(grow(n), 0, n);
    return *this;
  }

  // A whole box from a body built elsewhere.
  auto box(uint32_t type, std::span<const uint8_t> body) -> BoxWriter& {
    begin(type);
    bytes(body);
    end();
    return *this;
  }

  auto size() const noexcept -> size_t { return buf_.size(); }
  auto data() noexcept -> uint8_t* { return buf_.data(); }
  auto view() const noexcept -> std::span<const uint8_t> { return buf_; }

  // Overwrites bytes already written, at an offset size() reported earlier.
  void patch32(size_t at, uint32_t v) { store_u32_be(buf_.data() + at, v); }
  void patch64(size_t at, uint64_t v) { store_u64_be(buf_.data() + at, v); }

  auto take() -> std::vector<uint8_t> {
    assert(open_.empty());
    return std::move(buf_);
  }
};

} // namespace openmedia::bmff
