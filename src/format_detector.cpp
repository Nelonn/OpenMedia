#include <util/io_util.hpp>
#include <openmedia/format_detector.hpp>
#include <string>

namespace openmedia {

FormatDetector::FormatDetector() = default;

auto FormatDetector::detect(std::span<const uint8_t> data) const -> DetectedFormat {
  if (data.size() < 4) return DetectedFormat::unknown();
  for (const auto& detector : detectors_) {
    DetectedFormat format = detector(data);
    if (!format.isUnknown()) return format;
  }
  return DetectedFormat::unknown();
}

namespace {

auto lowerExtension(std::string_view path) -> std::string {
  const size_t slash = path.find_last_of("/\\");
  const std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
  const size_t dot = name.find_last_of('.');
  const std::string_view ext = dot == std::string_view::npos ? name : name.substr(dot + 1);
  std::string out(ext);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

// TGA has no magic number: an 18-byte header whose fields agree with each other.
auto plausibleTga(std::span<const uint8_t> data) -> bool {
  if (data.size() < 18) return false;
  const uint8_t color_map_type = data[1];
  const uint8_t type = data[2];
  const uint8_t depth = data[16];
  if (color_map_type > 1) return false;
  if (type != 1 && type != 2 && type != 3 && type != 9 && type != 10 && type != 11) return false;
  if ((type == 1 || type == 9) && color_map_type != 1) return false;
  if (depth != 8 && depth != 15 && depth != 16 && depth != 24 && depth != 32) return false;
  const uint16_t width = static_cast<uint16_t>(data[12] | (data[13] << 8));
  const uint16_t height = static_cast<uint16_t>(data[14] | (data[15] << 8));
  return width != 0 && height != 0;
}

} // namespace

auto FormatDetector::detect(std::span<const uint8_t> data, std::string_view path) const -> DetectedFormat {
  const DetectedFormat by_content = detect(data);
  if (!by_content.isUnknown()) return by_content;
  const std::string ext = lowerExtension(path);
  if ((ext == "tga" || ext == "targa" || ext == "icb" || ext == "vda" || ext == "vst") && plausibleTga(data)) {
    return DetectedFormat::fromContainer(OM_CONTAINER_TGA);
  }
  return DetectedFormat::unknown();
}

void FormatDetector::addDetector(FormatDetectFn detector) {
  detectors_.push_back(std::move(detector));
}

// No magic number: the root element may sit behind a BOM, declaration, doctype, comments and
// whitespace. A prefixed `<dash:MPD` is the same element.
static auto isDashManifest(std::span<const uint8_t> data) -> bool {
  size_t i = 0;
  if (data.size() >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) i = 3;
  while (i < data.size() && (data[i] == ' ' || data[i] == '\t' || data[i] == '\r' ||
                             data[i] == '\n')) {
    ++i;
  }
  if (i >= data.size() || data[i] != '<') return false;

  static constexpr std::string_view ROOT = "MPD";
  const std::string_view text(reinterpret_cast<const char*>(data.data()), data.size());
  for (size_t at = text.find(ROOT, i); at != std::string_view::npos;
       at = text.find(ROOT, at + 1)) {
    if (at == 0) continue;
    const char before = text[at - 1];
    if (before != '<' && before != ':') continue;
    // The element name ends here; `MPDSomething` is a different element.
    if (at + ROOT.size() < text.size()) {
      const char after = text[at + ROOT.size()];
      const bool name_continues = (after >= 'a' && after <= 'z') ||
                                  (after >= 'A' && after <= 'Z') ||
                                  (after >= '0' && after <= '9') || after == '-' || after == '_';
      if (name_continues) continue;
    }
    return true;
  }
  return false;
}

// A `.m3u` without `#EXTM3U` is a music player's playlist, not a stream.
static auto isHlsPlaylist(std::span<const uint8_t> data) -> bool {
  size_t i = 0;
  if (data.size() >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) i = 3;
  const std::string_view text(reinterpret_cast<const char*>(data.data()), data.size());
  return text.substr(i).starts_with("#EXTM3U");
}

void FormatDetector::addStandardContainers() {
  addDetector([](std::span<const uint8_t> data) -> DetectedFormat {
    const uint32_t v0 = load_u32(data.data());
    if (v0 == magic_u32(0x1A, 0x45, 0xDF, 0xA3)) return DetectedFormat::fromContainer(OM_CONTAINER_MKV);
    if (data.size() >= 8 && load_u32(data.data() + 4) == magic_u32('f', 't', 'y', 'p')) {
      const uint32_t brand = data.size() >= 12 ? load_u32(data.data() + 8) : 0;
      if (brand == magic_u32('w', 'e', 'b', 'm')) return DetectedFormat::fromContainer(OM_CONTAINER_WEBM);
      return DetectedFormat::fromContainer(OM_CONTAINER_MP4);
    }
    if (v0 == magic_u32('O', 'g', 'g', 'S')) return DetectedFormat::fromContainer(OM_CONTAINER_OGG);
    if (v0 == magic_u32('R', 'I', 'F', 'F') && data.size() >= 12) {
      uint32_t v8 = load_u32(data.data() + 8);
      if (v8 == magic_u32('A', 'V', 'I', ' ')) return DetectedFormat::fromContainer(OM_CONTAINER_AVI);
    }
    if (v0 == magic_u32(0x00, 0x00, 0x01, 0xBA)) return DetectedFormat::fromContainer(OM_CONTAINER_MPEG_PS);
    if (v0 == 0x47 && data.size() >= 189 && data[188] == 0x47) return DetectedFormat::fromContainer(OM_CONTAINER_MPEG_TS);
    if (v0 == magic_u32(0x30, 0x26, 0xB2, 0x75)) return DetectedFormat::fromContainer(OM_CONTAINER_ASF);
    if (isDashManifest(data)) return DetectedFormat::fromContainer(OM_CONTAINER_DASH);
    if (isHlsPlaylist(data)) return DetectedFormat::fromContainer(OM_CONTAINER_HLS);
    if (v0 == magic_u32('F', 'L', 'V', 0x01)) return DetectedFormat::fromContainer(OM_CONTAINER_FLV);
    if (v0 == magic_u32('N', 'U', 'T', 'S')) return DetectedFormat::fromContainer(OM_CONTAINER_NUT);
    return DetectedFormat::unknown();
  });
}

static auto skipId3v2(std::span<const uint8_t> data) -> size_t {
  if (data.size() < 10) return 0;
  if (data[0] != 'I' || data[1] != 'D' || data[2] != '3') return 0;
  if (data[3] == 0xFF || data[4] == 0xFF) return 0;
  if (data[6] & 0x80 || data[7] & 0x80 || data[8] & 0x80 || data[9] & 0x80) return 0;
  size_t tag_size = (static_cast<size_t>(data[6] & 0x7F) << 21) |
                    (static_cast<size_t>(data[7] & 0x7F) << 14) |
                    (static_cast<size_t>(data[8] & 0x7F) << 7) |
                    static_cast<size_t>(data[9] & 0x7F);
  tag_size += 10;
  if (data[5] & 0x10) tag_size += 10;
  return tag_size;
}

static auto isMpegAudioFrame(std::span<const uint8_t> data) -> bool {
  if (data.size() < 3) return false;
  if (data[0] != 0xFF || (data[1] & 0xE0) != 0xE0) return false;
  const uint8_t version = (data[1] >> 3) & 0x03;       // 01 is reserved
  const uint8_t layer = (data[1] >> 1) & 0x03;         // 00 is reserved, and is what ADTS has here
  const uint8_t bitrate_index = (data[2] >> 4) & 0x0F; // 1111 is invalid
  const uint8_t rate_index = (data[2] >> 2) & 0x03;    // 11 is reserved
  return version != 0x01 && layer != 0x00 && bitrate_index != 0x0F && rate_index != 0x03;
}

void FormatDetector::addStandardAudio() {
  addDetector([](std::span<const uint8_t> data) -> DetectedFormat {
    const uint32_t v0 = load_u32(data.data());
    if (v0 == magic_u32('f', 'L', 'a', 'C')) return DetectedFormat::fromContainer(OM_CONTAINER_FLAC);
    if (v0 == magic_u32('R', 'I', 'F', 'F') && data.size() >= 12 && load_u32(data.data() + 8) == magic_u32('W', 'A', 'V', 'E')) return DetectedFormat::fromContainer(OM_CONTAINER_WAV);
    if ((v0 & 0x00FFFFFF) == magic_u32('I', 'D', '3', 0)) {
      size_t skip = skipId3v2(data);
      if (skip > 0 && skip + 4 <= data.size()) {
        uint32_t v_after = load_u32(data.data() + skip);
        if (v_after == magic_u32('f', 'L', 'a', 'C')) return DetectedFormat::fromContainer(OM_CONTAINER_FLAC);
      }
      return DetectedFormat::fromContainer(OM_CONTAINER_MP3);
    }
    if (isMpegAudioFrame(data)) return DetectedFormat::fromContainer(OM_CONTAINER_MP3);
    if (data.size() >= 8 && load_u32(data.data() + 4) == magic_u32('f', 't', 'y', 'p')) {
      uint32_t v8 = data.size() >= 12 ? load_u32(data.data() + 8) : 0;
      if (v8 == magic_u32('M', '4', 'A', ' ')) return DetectedFormat::fromContainer(OM_CONTAINER_M4A);
    }
    if (v0 == magic_u32('M', 'a', 'c', ' ')) return DetectedFormat::fromContainer(OM_CONTAINER_APE);
    // A raw TrueHD stream opens on an access unit with a major sync behind its 4-byte header.
    if (data.size() >= 8 && data[4] == 0xF8 && data[5] == 0x72 && data[6] == 0x6F &&
        data[7] == 0xBA) {
      return DetectedFormat::fromContainer(OM_CONTAINER_TRUEHD);
    }
    return DetectedFormat::unknown();
  });
}

void FormatDetector::addStandardImages() {
  addDetector([](std::span<const uint8_t> data) -> DetectedFormat {
    const uint32_t v0 = load_u32(data.data());
    if (data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) return DetectedFormat::fromContainer(OM_CONTAINER_JPEG);
    if (v0 == magic_u32(0x89, 'P', 'N', 'G')) return DetectedFormat::fromContainer(OM_CONTAINER_PNG);
    if (v0 == magic_u32('G', 'I', 'F', '8') && data.size() >= 6 &&
        (data[4] == '7' || data[4] == '9') && data[5] == 'a') return DetectedFormat::fromContainer(OM_CONTAINER_GIF);
    if (v0 == magic_u32('R', 'I', 'F', 'F') && data.size() >= 12 && load_u32(data.data() + 8) == magic_u32('W', 'E', 'B', 'P')) return DetectedFormat::fromContainer(OM_CONTAINER_WEBP);
    if ((v0 & 0xFFFF) == magic_u32('B', 'M', 0, 0)) return DetectedFormat::fromContainer(OM_CONTAINER_BMP);
    if (v0 == magic_u32(0x49, 0x49, 0x2A, 0x00) || v0 == magic_u32(0x4D, 0x4D, 0x00, 0x2A)) {
      bool le = (data[0] == 'I');
      if (data.size() >= 8) {
        uint32_t ifd_offset = le ? (static_cast<uint32_t>(data[4]) | (static_cast<uint32_t>(data[5]) << 8) |
                                    (static_cast<uint32_t>(data[6]) << 16) | (static_cast<uint32_t>(data[7]) << 24))
                                 : ((static_cast<uint32_t>(data[4]) << 24) | (static_cast<uint32_t>(data[5]) << 16) |
                                    (static_cast<uint32_t>(data[6]) << 8) | static_cast<uint32_t>(data[7]));
        if (ifd_offset + 2 <= data.size()) {
          uint16_t num_tags = le ? (static_cast<uint16_t>(data[ifd_offset]) | (static_cast<uint16_t>(data[ifd_offset + 1]) << 8))
                                 : ((static_cast<uint16_t>(data[ifd_offset]) << 8) | static_cast<uint16_t>(data[ifd_offset + 1]));
          size_t tag_ptr = ifd_offset + 2;
          for (uint16_t i = 0; i < num_tags && tag_ptr + 12 <= data.size(); ++i, tag_ptr += 12) {
            uint16_t tag_id = le ? (static_cast<uint16_t>(data[tag_ptr]) | (static_cast<uint16_t>(data[tag_ptr + 1]) << 8))
                                 : ((static_cast<uint16_t>(data[tag_ptr]) << 8) | static_cast<uint16_t>(data[tag_ptr + 1]));
            if (tag_id == 50706 || tag_id == 50707 || tag_id == 50708 || tag_id == 50709 || tag_id == 50721 || tag_id == 50778) {
              return DetectedFormat::fromContainer(OM_CONTAINER_DNG);
            }
          }
        }
      }
      return DetectedFormat::fromContainer(OM_CONTAINER_TIFF);
    }
    if (v0 == magic_u32(0x76, 0x2F, 0x31, 0x01)) return DetectedFormat::fromContainer(OM_CONTAINER_EXR);
    // DPX: "SDPX" in the file's byte order.
    if (v0 == magic_u32('S', 'D', 'P', 'X') || v0 == magic_u32('X', 'P', 'D', 'S')) return DetectedFormat::fromContainer(OM_CONTAINER_DPX);
    // Cineon: 0x802A5FD7, either byte order.
    if (v0 == magic_u32(0x80, 0x2A, 0x5F, 0xD7) || v0 == magic_u32(0xD7, 0x5F, 0x2A, 0x80)) return DetectedFormat::fromContainer(OM_CONTAINER_CINEON);
    // Netpbm: "P2", "P3", "P5", "P6" (and the float map's "PF" / "Pf"), then whitespace.
    if (data[0] == 'P' && (data[2] == ' ' || data[2] == '\t' || data[2] == '\r' || data[2] == '\n')) {
      if (data[1] == '2' || data[1] == '3' || data[1] == '5' || data[1] == '6') return DetectedFormat::fromContainer(OM_CONTAINER_PNM);
      if (data[1] == 'F' || data[1] == 'f') return DetectedFormat::fromContainer(OM_CONTAINER_PFM);
    }
    if (v0 == magic_u32('i', 'c', 'n', 's')) return DetectedFormat::fromContainer(OM_CONTAINER_ICNS);
    if (v0 == magic_u32('D', 'D', 'S', ' ')) return DetectedFormat::fromContainer(OM_CONTAINER_DDS);
    if (v0 == magic_u32('#', '?', 'R', 'A') || v0 == magic_u32('#', '?', 'R', 'G'))
      return DetectedFormat::fromContainer(OM_CONTAINER_HDR);
    if (data.size() >= 12 && load_u32(data.data() + 4) == magic_u32('f', 't', 'y', 'p')) {
      uint32_t brand = load_u32(data.data() + 8);
      if (brand == magic_u32('a', 'v', 'i', 'f')) return DetectedFormat::fromContainer(OM_CONTAINER_HEIF);
      if (brand == magic_u32('h', 'e', 'i', 'c') || brand == magic_u32('h', 'e', 'v', 'c')) return DetectedFormat::fromContainer(OM_CONTAINER_HEIF);
    }
    return DetectedFormat::unknown();
  });
}

void FormatDetector::addStandardVideoBitstreams() {
  addDetector([](std::span<const uint8_t> data) -> DetectedFormat {
    const uint32_t v0 = load_u32(data.data());
    if (v0 == magic_u32(0x00, 0x00, 0x00, 0x01) || (v0 & 0x00FFFFFF) == magic_u32(0x00, 0x00, 0x01, 0)) {
      uint8_t nalu = (v0 == 0x01000000) ? data[4] : data[3];
      if ((nalu & 0x1F) == 7) return DetectedFormat::fromCodec(OM_CODEC_H264);
      if (((nalu >> 1) & 0x3F) == 32) return DetectedFormat::fromCodec(OM_CODEC_H265);
    }
    return DetectedFormat::unknown();
  });
}

void FormatDetector::addAllStandard() {
  addStandardContainers();
  addStandardAudio();
  addStandardImages();
  addStandardVideoBitstreams();
}

} // namespace openmedia
