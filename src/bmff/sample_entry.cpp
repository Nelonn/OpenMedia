#include <bmff/sample_entry.hpp>

#include <bmff/atoms.hpp>
#include <util/io_util.hpp>

namespace openmedia::bmff {

auto detectFontCodec(std::string_view mime, std::string_view name) -> OMCodecId {
  std::string lower_mime;
  lower_mime.reserve(mime.size());
  for (char c : mime) lower_mime.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
  std::string lower_name;
  lower_name.reserve(name.size());
  for (char c : name) lower_name.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);

  if (lower_mime == "font/ttf" || lower_mime == "font/sfnt" ||
      lower_mime == "application/x-truetype-font" || lower_mime == "application/x-font-ttf") {
    return OM_CODEC_TTF;
  }
  if (lower_mime == "font/otf" || lower_mime == "application/vnd.ms-opentype" ||
      lower_mime == "application/x-font-otf" || lower_mime == "application/x-font-opentype") {
    return OM_CODEC_OTF;
  }
  if (lower_mime == "font/woff" || lower_mime == "application/font-woff" ||
      lower_mime == "application/x-font-woff") {
    return OM_CODEC_WOFF;
  }
  if (lower_mime == "font/woff2" || lower_mime == "application/font-woff2") {
    return OM_CODEC_WOFF2;
  }
  if (lower_name.ends_with(".ttf") || lower_name.ends_with(".ttc")) return OM_CODEC_TTF;
  if (lower_name.ends_with(".otf")) return OM_CODEC_OTF;
  if (lower_name.ends_with(".woff")) return OM_CODEC_WOFF;
  if (lower_name.ends_with(".woff2")) return OM_CODEC_WOFF2;
  if (lower_mime.starts_with("font/") || lower_mime.starts_with("application/x-font")) return OM_CODEC_TTF;
  return OM_CODEC_BIN_DATA;
}

auto isAvcVariant(uint32_t fmt) -> bool {
  static constexpr uint32_t TABLE[] = {
      ATOM('a', 'v', 'c', '1'),
      ATOM('a', 'v', 'c', '2'),
      ATOM('a', 'v', 'c', '3'),
      ATOM('a', 'v', 'c', '4'),
      ATOM('d', 'v', 'a', '1'),
      ATOM('d', 'v', 'a', 'v'),
      ATOM('H', '2', '6', '4'),
      ATOM('X', '2', '6', '4'),
  };
  return containsAtom(TABLE, fmt);
}

auto isDolbyVisionAvcVariant(uint32_t fmt) -> bool {
  return fmt == ATOM('d', 'v', 'a', '1') || fmt == ATOM('d', 'v', 'a', 'v');
}

auto isHevcVariant(uint32_t fmt) -> bool {
  static constexpr uint32_t TABLE[] = {
      ATOM('h', 'v', 'c', '1'),
      ATOM('h', 'e', 'v', '1'),
      ATOM('d', 'v', 'h', '1'),
      ATOM('d', 'v', 'h', 'e'),
      ATOM('H', 'E', 'V', 'C'),
  };
  return containsAtom(TABLE, fmt);
}

auto isDolbyVisionHevcVariant(uint32_t fmt) -> bool {
  return fmt == ATOM('d', 'v', 'h', '1') || fmt == ATOM('d', 'v', 'h', 'e');
}

auto isVvcVariant(uint32_t fmt) -> bool {
  static constexpr uint32_t TABLE[] = {
      ATOM('v', 'v', 'c', '1'),
      ATOM('v', 'v', 'i', '1'),
  };
  return containsAtom(TABLE, fmt);
}

auto isEncryptedEntry(uint32_t fmt) -> bool {
  return fmt == ATOM('e', 'n', 'c', 'v') || fmt == ATOM('e', 'n', 'c', 'a') ||
         fmt == ATOM('e', 'n', 'c', 's');
}

auto isMp4aVariant(uint32_t fmt) -> bool {
  return fmt == ATOM('m', 'p', '4', 'a') || fmt == ATOM('M', 'P', '4', 'A');
}

auto isPcmVariant(uint32_t fmt) -> bool {
  static constexpr uint32_t TABLE[] = {
      ATOM('r', 'a', 'w', ' '),
      ATOM('t', 'w', 'o', 's'),
      ATOM('s', 'o', 'w', 't'),
      ATOM('i', 'n', '2', '4'),
      ATOM('i', 'n', '3', '2'),
      ATOM('f', 'l', '3', '2'),
      ATOM('f', 'l', '6', '4'),
  };
  return containsAtom(TABLE, fmt);
}

auto pcmLayoutOf(uint32_t fmt) -> PcmLayout {
  switch (fmt) {
    case ATOM('r', 'a', 'w', ' '): return PcmLayout::U8;
    case ATOM('t', 'w', 'o', 's'):
    case ATOM('s', 'o', 'w', 't'): return PcmLayout::S16;
    case ATOM('i', 'n', '2', '4'): return PcmLayout::S24;
    case ATOM('i', 'n', '3', '2'): return PcmLayout::S32;
    case ATOM('f', 'l', '3', '2'): return PcmLayout::F32;
    case ATOM('f', 'l', '6', '4'): return PcmLayout::F64;
    default: return PcmLayout::Unknown;
  }
}

auto pcmDefaultLittleEndian(uint32_t fmt) -> bool {
  return fmt == ATOM('s', 'o', 'w', 't') || fmt == ATOM('r', 'a', 'w', ' ');
}

auto pcmCodecId(PcmLayout layout, bool little_endian) -> OMCodecId {
  switch (layout) {
    case PcmLayout::U8: return OM_CODEC_PCM_U8; // endian-neutral
    case PcmLayout::S16: return little_endian ? OM_CODEC_PCM_S16LE : OM_CODEC_PCM_S16BE;
    case PcmLayout::S32: return little_endian ? OM_CODEC_PCM_S32LE : OM_CODEC_PCM_S32BE;
    case PcmLayout::F32: return little_endian ? OM_CODEC_PCM_F32LE : OM_CODEC_NONE;
    case PcmLayout::F64: return little_endian ? OM_CODEC_PCM_F64LE : OM_CODEC_NONE;
    case PcmLayout::S24: return little_endian ? OM_CODEC_PCM_S24LE : OM_CODEC_PCM_S24BE;
    case PcmLayout::Unknown:
    default: return OM_CODEC_NONE;
  }
}

auto pcmBitDepth(PcmLayout layout) -> uint32_t {
  switch (layout) {
    case PcmLayout::U8: return 8;
    case PcmLayout::S16: return 16;
    case PcmLayout::S24: return 24;
    case PcmLayout::S32:
    case PcmLayout::F32: return 32;
    case PcmLayout::F64: return 64;
    default: return 0;
  }
}

void parsePcmC(std::span<const uint8_t> body, uint32_t entry_fmt, Track& track) {
  const bool is_float = entry_fmt == ATOM('f', 'p', 'c', 'm');
  if (body.size() < 6 || (!is_float && entry_fmt != ATOM('i', 'p', 'c', 'm'))) return;

  const bool little = (body[4] & 1) != 0;
  const uint8_t bits = body[5];
  PcmLayout layout = PcmLayout::Unknown;
  if (is_float) {
    layout = bits == 32 ? PcmLayout::F32 : bits == 64 ? PcmLayout::F64
                                                      : PcmLayout::Unknown;
  } else {
    layout = bits == 16   ? PcmLayout::S16
             : bits == 24 ? PcmLayout::S24
             : bits == 32 ? PcmLayout::S32
                          : PcmLayout::Unknown;
  }
  track.format.codec_id = pcmCodecId(layout, little);
  track.format.audio.bit_depth = bits;
}

auto dtsProfile(uint32_t fmt) -> std::optional<OMProfile> {
  switch (fmt) {
    case ATOM('d', 't', 's', 'c'): return OM_PROFILE_DTS;
    case ATOM('d', 't', 's', 'h'): return OM_PROFILE_DTS_HD_HRA;
    case ATOM('d', 't', 's', 'l'): return OM_PROFILE_DTS_HD_MA;
    case ATOM('d', 't', 's', 'e'): return OM_PROFILE_DTS_EXPRESS;
    default: return std::nullopt;
  }
}

auto vc3Profile(uint32_t cid) -> OMProfile {
  switch (cid) {
    case 1270: return OM_PROFILE_DNXHR_444;
    case 1271: return OM_PROFILE_DNXHR_HQX;
    case 1272: return OM_PROFILE_DNXHR_HQ;
    case 1273: return OM_PROFILE_DNXHR_SQ;
    case 1274: return OM_PROFILE_DNXHR_LB;
    default: return cid >= 1235 && cid <= 1260 ? OM_PROFILE_DNXHD : OM_PROFILE_NONE;
  }
}

auto proresProfile(uint32_t fmt) -> std::optional<OMProfile> {
  switch (fmt) {
    case ATOM('a', 'p', 'c', 'o'): return OM_PROFILE_PRORES_PROXY;
    case ATOM('a', 'p', 'c', 's'): return OM_PROFILE_PRORES_LT;
    case ATOM('a', 'p', 'c', 'n'): return OM_PROFILE_PRORES_STANDARD;
    case ATOM('a', 'p', 'c', 'h'): return OM_PROFILE_PRORES_HQ;
    case ATOM('a', 'p', '4', 'h'): return OM_PROFILE_PRORES_4444;
    case ATOM('a', 'p', '4', 'x'): return OM_PROFILE_PRORES_XQ;
    default: return std::nullopt;
  }
}

auto isLinearPcm(OMCodecId codec) -> bool {
  switch (codec) {
    case OM_CODEC_PCM_U8:
    case OM_CODEC_PCM_S16LE:
    case OM_CODEC_PCM_S16BE:
    case OM_CODEC_PCM_S24LE:
    case OM_CODEC_PCM_S24BE:
    case OM_CODEC_PCM_S32LE:
    case OM_CODEC_PCM_S32BE:
    case OM_CODEC_PCM_F32LE:
    case OM_CODEC_PCM_F64LE: return true;
    default: return false;
  }
}

auto isAudioEntry(SampleEntryKind kind) -> bool {
  return kind == SampleEntryKind::Mp4aAudio || kind == SampleEntryKind::AlacAudio ||
         kind == SampleEntryKind::Pcm || kind == SampleEntryKind::OtherAudio;
}

} // namespace openmedia::bmff
