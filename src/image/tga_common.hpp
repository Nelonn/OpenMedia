#pragma once

// Truevision TGA: the header the demuxer, decoder and encoder share.

#include <cstdint>
#include <memory>
#include <openmedia/codec_api.hpp>
#include <span>

namespace openmedia {

auto createTGAEncoder() -> std::unique_ptr<Encoder>;

namespace tga {

struct Header {
  uint8_t id_length = 0;
  uint8_t color_map_type = 0;
  uint8_t image_type = 0; // 1/2/3 raw colour-mapped/true-colour/grey, +8 run-length encoded
  uint16_t map_first = 0;
  uint16_t map_length = 0;
  uint8_t map_entry_bits = 0;
  uint16_t width = 0;
  uint16_t height = 0;
  uint8_t depth = 0;
  uint8_t descriptor = 0; // bits 0-3 alpha bits, 4 right-to-left, 5 top-to-bottom

  auto type() const -> int { return image_type & ~8; }
  auto rle() const -> bool { return (image_type & 8) != 0; }
  auto alphaBits() const -> int { return descriptor & 0x0F; }
};

// The header, checked for the combinations the decoder reads; false when it is not one of them.
inline auto parseHeader(std::span<const uint8_t> d, Header& h) -> bool {
  if (d.size() < 18) return false;
  const auto u16 = [&](size_t at) { return static_cast<uint16_t>(d[at] | (d[at + 1] << 8)); };
  h = {d[0], d[1], d[2], u16(3), u16(5), d[7], u16(12), u16(14), d[16], d[17]};
  const int type = h.type();
  if (type < 1 || type > 3 || (h.image_type & ~11) != 0 || h.color_map_type > 1) return false;
  if (type == 1 && h.color_map_type != 1) return false;
  if (h.width == 0 || h.height == 0) return false;
  if (type == 1 && h.depth != 8 && h.depth != 16) return false;
  if (type == 2 && h.depth != 15 && h.depth != 16 && h.depth != 24 && h.depth != 32) return false;
  if (type == 3 && h.depth != 8 && h.depth != 16) return false;
  if (h.color_map_type == 1 && h.map_entry_bits != 15 && h.map_entry_bits != 16 && h.map_entry_bits != 24 &&
      h.map_entry_bits != 32) {
    return false;
  }
  return (h.descriptor & 0xC0) == 0; // interleaving (TGA 1.0) is not read
}

// Samples per pixel the file holds: grey 1 (2 with alpha), colour 3 (4 with alpha).
inline auto channelsOf(const Header& h) -> int {
  if (h.type() == 3) return h.depth == 16 ? 2 : 1;
  if (h.type() == 1) return h.alphaBits() != 0 || h.map_entry_bits == 32 ? 4 : 3;
  return h.alphaBits() != 0 && (h.depth == 32 || h.depth == 16) ? 4 : 3;
}

} // namespace tga
} // namespace openmedia
