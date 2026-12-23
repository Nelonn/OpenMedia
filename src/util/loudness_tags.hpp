#pragma once

#include <cctype>
#include <openmedia/metadata_keys.hpp>
#include <string_view>

namespace openmedia {

// The key for a loudness or gapless tag's name as files spell it, in any case: Vorbis comments and
// ID3 TXXX descriptions are upper case by custom, MP4 freeform names often are not. Null for every
// other name. The tag parsers each map their own vocabulary and ask this for what is left, so the
// names a player levels and trims by are read the same way from every container.
inline auto loudnessKeyForTagName(std::string_view name) -> const Key* {
  static constexpr struct {
    std::string_view name;
    Key key;
  } TABLE[] = {
      {"REPLAYGAIN_TRACK_GAIN", REPLAYGAIN_TRACK_GAIN},
      {"REPLAYGAIN_TRACK_PEAK", REPLAYGAIN_TRACK_PEAK},
      {"REPLAYGAIN_ALBUM_GAIN", REPLAYGAIN_ALBUM_GAIN},
      {"REPLAYGAIN_ALBUM_PEAK", REPLAYGAIN_ALBUM_PEAK},
      {"R128_TRACK_GAIN", R128_TRACK_GAIN},
      {"R128_ALBUM_GAIN", R128_ALBUM_GAIN},
      {"ITUNSMPB", ITUNSMPB},
  };
  const auto same = [](std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
      if (std::toupper(static_cast<unsigned char>(a[i])) != static_cast<unsigned char>(b[i])) return false;
    }
    return true;
  };
  for (const auto& entry : TABLE) {
    if (same(name, entry.name)) return &entry.key;
  }
  return nullptr;
}

} // namespace openmedia
