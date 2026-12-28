#pragma once

// Descriptive metadata: iTunes-style `ilst` items and QuickTime `udta`.

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include <openmedia/dictionary.hpp>
#include <openmedia/track.hpp>

namespace openmedia::bmff {

// The `data` box states how to read its payload. Only the forms that actually
// appear in these containers are listed.
enum : uint32_t {
  DATA_TYPE_IMPLICIT = 0,
  DATA_TYPE_UTF8 = 1,
  DATA_TYPE_UTF16BE = 2,
  DATA_TYPE_JPEG = 13,
  DATA_TYPE_PNG = 14,
  DATA_TYPE_SIGNED_INT = 21,
  DATA_TYPE_UNSIGNED_INT = 22,
  DATA_TYPE_BMP = 27,
};

auto textMetadataKey(uint32_t atom) -> const Key*;

// iTunes text may be UTF-16BE; everything downstream expects UTF-8.
auto utf16BeToUtf8(std::span<const uint8_t> bytes) -> std::string;

// Text tags are normally UTF-8, occasionally UTF-16BE, and sometimes carry
// the implicit type, which for a tag that is known to be text means UTF-8.
auto decodeText(uint32_t data_type, std::span<const uint8_t> value) -> std::string;

// Only the names a player levels and trims by; the vocabulary has no key for the rest.
void applyFreeformItem(std::string_view name, std::span<const uint8_t> data_box,
                       Dictionary& metadata);

// `data` box body: version(8), well-known type(24), locale(32), then value.
void applyMetadataItem(uint32_t atom, std::span<const uint8_t> data_box, Dictionary& dict);

// Directly in a track's `udta`.
auto parseTrackUserData(uint32_t type, std::span<const uint8_t> body, Track& track) -> bool;

} // namespace openmedia::bmff
