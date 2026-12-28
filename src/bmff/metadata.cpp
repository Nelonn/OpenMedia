#include <bmff/metadata.hpp>

#include <algorithm>

#include <bmff/atoms.hpp>
#include <openmedia/metadata_keys.hpp>
#include <util/id3_genres.hpp>
#include <util/io_util.hpp>
#include <util/loudness_tags.hpp>

namespace openmedia::bmff {

namespace {

struct MetadataTag {
  uint32_t atom;
  Key key;
};

// Tags whose payload is text and needs no further interpretation. The leading
// 0xA9 byte is the copyright sign that marks QuickTime's own tag names.
constexpr MetadataTag TEXT_TAGS[] = {
    {ATOM('\xA9', 'n', 'a', 'm'), TITLE},
    {ATOM('\xA9', 'A', 'R', 'T'), ARTIST},
    {ATOM('a', 'A', 'R', 'T'), ALBUM_ARTIST},
    {ATOM('\xA9', 'a', 'l', 'b'), ALBUM},
    {ATOM('\xA9', 'd', 'a', 'y'), DATE},
    {ATOM('\xA9', 'g', 'e', 'n'), GENRE},
    {ATOM('\xA9', 'c', 'm', 't'), COMMENT},
    {ATOM('\xA9', 'w', 'r', 't'), COMPOSER},
    {ATOM('\xA9', 'c', 'o', 'm'), COMPOSER},
    {ATOM('\xA9', 't', 'o', 'o'), ENCODER},
    {ATOM('\xA9', 'l', 'y', 'r'), LYRICS},
    {ATOM('\xA9', 'g', 'r', 'p'), GROUPING},
    {ATOM('c', 'p', 'r', 't'), COPYRIGHT},
    {ATOM('\xA9', 'c', 'p', 'y'), COPYRIGHT},
    {ATOM('d', 'e', 's', 'c'), DESCRIPTION},
    {ATOM('l', 'd', 'e', 's'), DESCRIPTION},
    {ATOM('s', 'o', 'n', 'm'), SORT_TITLE},
    {ATOM('s', 'o', 'a', 'r'), SORT_ARTIST},
    {ATOM('s', 'o', 'a', 'l'), SORT_ALBUM},
    {ATOM('s', 'o', 'a', 'a'), SORT_ALBUM_ARTIST},
};

} // namespace

auto textMetadataKey(uint32_t atom) -> const Key* {
  for (const MetadataTag& tag : TEXT_TAGS) {
    if (tag.atom == atom) return &tag.key;
  }
  return nullptr;
}

auto utf16BeToUtf8(std::span<const uint8_t> bytes) -> std::string {
  std::string out;
  out.reserve(bytes.size());

  const auto emit = [&out](uint32_t cp) {
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000) {
      out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
      out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
  };

  for (size_t i = 0; i + 1 < bytes.size(); i += 2) {
    uint32_t cp = (static_cast<uint32_t>(bytes[i]) << 8) | bytes[i + 1];

    if (cp >= 0xD800 && cp <= 0xDBFF) {
      // High surrogate: pair it with the low one, or substitute if it is alone,
      // since a bare surrogate has no valid UTF-8 encoding.
      const uint32_t low = (i + 3 < bytes.size())
                               ? ((static_cast<uint32_t>(bytes[i + 2]) << 8) | bytes[i + 3])
                               : 0u;
      if (low >= 0xDC00 && low <= 0xDFFF) {
        cp = 0x10000u + ((cp - 0xD800u) << 10) + (low - 0xDC00u);
        i += 2;
      } else {
        cp = 0xFFFDu;
      }
    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
      cp = 0xFFFDu; // low surrogate with nothing before it
    }

    emit(cp);
  }
  return out;
}

namespace {

// Big-endian integer of whatever width the payload happens to be.
auto readBigEndianInt(std::span<const uint8_t> bytes, bool is_signed) -> int64_t {
  const size_t width = std::min<size_t>(bytes.size(), 8);
  if (width == 0) return 0;

  uint64_t value = 0;
  for (size_t i = 0; i < width; ++i) {
    value = (value << 8) | bytes[i];
  }
  if (is_signed && width < 8) {
    const uint64_t sign_bit = 1ull << (width * 8 - 1);
    if (value & sign_bit) value |= ~((1ull << (width * 8)) - 1);
  }
  return static_cast<int64_t>(value);
}

} // namespace

auto decodeText(uint32_t data_type, std::span<const uint8_t> value) -> std::string {
  if (data_type == DATA_TYPE_UTF16BE) return utf16BeToUtf8(value);
  if (data_type != DATA_TYPE_UTF8 && data_type != DATA_TYPE_IMPLICIT) return {};

  std::string text(reinterpret_cast<const char*>(value.data()), value.size());
  // Some writers pad to a fixed width with NULs, which would otherwise end up
  // inside the string.
  text.resize(text.find_last_not_of('\0') + 1);
  return text;
}

namespace {

auto imageMimeForDataType(uint32_t data_type) -> const char* {
  switch (data_type) {
    case DATA_TYPE_JPEG: return "image/jpeg";
    case DATA_TYPE_PNG: return "image/png";
    case DATA_TYPE_BMP: return "image/bmp";
    default: return nullptr;
  }
}

void setNumberPair(Dictionary& dict, std::span<const uint8_t> value,
                   const Key& index_key, const Key& total_key) {
  if (value.size() < 4) return;
  if (const uint16_t index = load_u16_be(value.data() + 2)) {
    dict.setInt32(index_key, index);
  }
  if (value.size() >= 6) {
    if (const uint16_t total = load_u16_be(value.data() + 4)) {
      dict.setInt32(total_key, total);
    }
  }
}

} // namespace

void applyFreeformItem(std::string_view name, std::span<const uint8_t> data_box,
                       Dictionary& metadata) {
  constexpr size_t DATA_HEADER_SIZE = 8;
  const Key* key = loudnessKeyForTagName(name);
  if (!key || data_box.size() <= DATA_HEADER_SIZE) return;
  std::string_view value(reinterpret_cast<const char*>(data_box.data() + DATA_HEADER_SIZE),
                         data_box.size() - DATA_HEADER_SIZE);
  while (!value.empty() && value.back() == '\0') value.remove_suffix(1);
  if (!value.empty()) metadata.setString(*key, value);
}

void applyMetadataItem(uint32_t atom, std::span<const uint8_t> data_box, Dictionary& dict) {
  constexpr size_t DATA_HEADER_SIZE = 8;
  if (data_box.size() < DATA_HEADER_SIZE) return;

  const uint32_t data_type = load_u24_be(data_box.data() + 1);
  const auto value = data_box.subspan(DATA_HEADER_SIZE);
  if (value.empty()) return;

  switch (atom) {
    case ATOM('t', 'r', 'k', 'n'):
      // reserved(16), index(16), total(16), reserved(16)
      setNumberPair(dict, value, TRACK_NUMBER, TRACK_TOTAL);
      return;
    case ATOM('d', 'i', 's', 'k'):
      setNumberPair(dict, value, DISC_NUMBER, DISC_TOTAL);
      return;
    case ATOM('t', 'm', 'p', 'o'):
      dict.setInt32(BPM, static_cast<int32_t>(readBigEndianInt(value, false)));
      return;
    case ATOM('c', 'p', 'i', 'l'):
      dict.setBool(COMPILATION, readBigEndianInt(value, false) != 0);
      return;
    case ATOM('g', 'n', 'r', 'e'): {
      // One past the ID3v1 index. A textual `©gen` is the better answer, so it is not overwritten.
      const int64_t index = readBigEndianInt(value, false);
      if (index <= 0 || dict.contains(GENRE)) return;
      if (const auto name = id3v1GenreName(static_cast<size_t>(index - 1)); !name.empty()) {
        dict.setString(GENRE, name);
      }
      return;
    }
    case ATOM('c', 'o', 'v', 'r'):
      dict.setBinary(COVER_ART, value);
      if (const char* mime = imageMimeForDataType(data_type)) {
        dict.setString(COVER_ART_MIME, std::string_view(mime));
      }
      return;
    default:
      break;
  }

  if (const Key* key = textMetadataKey(atom)) {
    if (auto text = decodeText(data_type, value); !text.empty()) {
      dict.setString(*key, text);
    }
  }
}

auto parseTrackUserData(uint32_t type, std::span<const uint8_t> body, Track& track) -> bool {
  switch (type) {
    // A track's name, as plain text to the end of the box.
    case ATOM('n', 'a', 'm', 'e'): {
      std::string name(reinterpret_cast<const char*>(body.data()), body.size());
      name.resize(name.find_last_not_of('\0') + 1);
      if (!name.empty() && !track.metadata.contains(TITLE)) track.metadata.setString(TITLE, name);
      return true;
    }
    // Roles in the DASH scheme: what the track is for.
    case ATOM('k', 'i', 'n', 'd'): {
      if (body.size() < 5) return true;
      const std::string_view text(reinterpret_cast<const char*>(body.data()) + 4, body.size() - 4);
      const size_t nul = text.find('\0');
      if (nul == std::string_view::npos || text.substr(0, nul) != "urn:mpeg:dash:role:2011") return true;
      std::string_view value = text.substr(nul + 1);
      value = value.substr(0, value.find('\0'));
      if (value == "commentary")
        track.disposition |= OM_DISPOSITION_COMMENT;
      else if (value == "caption")
        track.disposition |= OM_DISPOSITION_CAPTIONS;
      else if (value == "description")
        track.disposition |= OM_DISPOSITION_DESCRIPTIONS;
      else if (value == "dub")
        track.disposition |= OM_DISPOSITION_DUB;
      else if (value == "forced-subtitle")
        track.disposition |= OM_DISPOSITION_FORCED;
      else if (value == "main")
        track.disposition |= OM_DISPOSITION_ORIGINAL;
      return true;
    }
    default: return false;
  }
}

} // namespace openmedia::bmff
