#include <bmff/muxer.hpp>
#include <algorithm>
#include <array>
#include <numeric>
#include <annexb.hpp>
#include <audio/truehd/truehd.hpp>
#include <bmff_fragment.hpp>
#include <nal_config.hpp>
#include <cstdint>
#include <cstring>
#include <optional>
#include <openmedia/audio.hpp>
#include <openmedia/encryption.hpp>
#include <openmedia/format_api.hpp>
#include <openmedia/io.hpp>
#include <openmedia/packet.hpp>
#include <openmedia/track.hpp>
#include <openmedia/metadata_keys.hpp>
#include <span>
#include <string>
#include <util/bit_reader.hpp>
#include <util/byte_reader.hpp>
#include <util/color_codes.hpp>
#include <util/date_time.hpp>
#include <util/demuxer_base.hpp>
#include <util/id3_genres.hpp>
#include <util/io_util.hpp>
#include <util/loudness_tags.hpp>
#include <vector>

namespace openmedia {
namespace {

static constexpr uint32_t AAC_SAMPLE_RATES[] = {
    96000, 88200, 64000, 48000, 44100, 32000,
    24000, 22050, 16000, 12000, 11025, 8000, 7350};

static constexpr uint8_t AAC_CHANNELS[] = {0, 1, 2, 3, 4, 5, 6, 8};

static consteval auto ATOM(char a, char b, char c, char d) -> uint32_t {
  return magic_u32(a, b, c, d);
}

template<std::size_t N>
static constexpr auto containsAtom(const uint32_t (&table)[N], uint32_t type) -> bool {
  for (const uint32_t t : table) {
    if (t == type) return true;
  }
  return false;
}

static auto isContainerBox(uint32_t type) -> bool {
  static constexpr uint32_t TABLE[] = {
      ATOM('m', 'o', 'o', 'v'),
      ATOM('t', 'r', 'a', 'k'),
      ATOM('e', 'd', 't', 's'),
      ATOM('m', 'd', 'i', 'a'),
      ATOM('m', 'i', 'n', 'f'),
      ATOM('d', 'i', 'n', 'f'),
      ATOM('s', 't', 'b', 'l'),
      ATOM('w', 'a', 'v', 'e'),
      ATOM('s', 'i', 'n', 'f'), // protection scheme information
      ATOM('s', 'c', 'h', 'i'), // scheme information
                                // `udta`, `meta` and `ilst` are containers too, but each needs something
                                // done on the way in, so handleBox takes them itself.
  };
  return containsAtom(TABLE, type);
}

static auto isIgnoredBox(uint32_t type) -> bool {
  static constexpr uint32_t TABLE[] = {
      ATOM('f', 't', 'y', 'p'),
      ATOM('f', 'r', 'e', 'e'),
      ATOM('s', 'k', 'i', 'p'),
      ATOM('w', 'i', 'd', 'e'),
      ATOM('p', 'n', 'o', 't'),
      ATOM('j', 'P', '2', ' '),
      // Addressed to a reader choosing what to fetch, which here is the caller. Naming them
      // keeps their bodies from being read in only to be dropped.
      ATOM('s', 't', 'y', 'p'),
      ATOM('s', 'i', 'd', 'x'),
      ATOM('s', 's', 'i', 'x'),
      ATOM('p', 'r', 'f', 't'),
      ATOM('m', 'f', 'r', 'a'),
  };
  return containsAtom(TABLE, type);
}

static auto detectFontCodec(std::string_view mime, std::string_view name) -> OMCodecId {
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

static auto isAvcVariant(uint32_t fmt) -> bool {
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

static auto isDolbyVisionAvcVariant(uint32_t fmt) -> bool {
  return fmt == ATOM('d', 'v', 'a', '1') || fmt == ATOM('d', 'v', 'a', 'v');
}

static auto isHevcVariant(uint32_t fmt) -> bool {
  static constexpr uint32_t TABLE[] = {
      ATOM('h', 'v', 'c', '1'),
      ATOM('h', 'e', 'v', '1'),
      ATOM('d', 'v', 'h', '1'),
      ATOM('d', 'v', 'h', 'e'),
      ATOM('H', 'E', 'V', 'C'),
  };
  return containsAtom(TABLE, fmt);
}

static auto isDolbyVisionHevcVariant(uint32_t fmt) -> bool {
  return fmt == ATOM('d', 'v', 'h', '1') || fmt == ATOM('d', 'v', 'h', 'e');
}

static auto isVvcVariant(uint32_t fmt) -> bool {
  static constexpr uint32_t TABLE[] = {
      ATOM('v', 'v', 'c', '1'),
      ATOM('v', 'v', 'i', '1'),
  };
  return containsAtom(TABLE, fmt);
}

static auto isEncryptedEntry(uint32_t fmt) -> bool {
  return fmt == ATOM('e', 'n', 'c', 'v') || fmt == ATOM('e', 'n', 'c', 'a') ||
         fmt == ATOM('e', 'n', 'c', 's');
}

// --- Common encryption, ISO/IEC 23001-7 ------------------------------------

// Widevine's DRM system id, singled out so a caller driving a Widevine CDM need not
// walk the headers of every system the content was packaged for.
static constexpr uint8_t WIDEVINE_SYSTEM_ID[16] = {
    0xED, 0xEF, 0x8B, 0xA9, 0x79, 0xD6, 0x4A, 0xCE,
    0xA3, 0xC8, 0x27, 0xDC, 0xD5, 0x1D, 0x21, 0xED};

// Four bytes wide, matching AnnexBFilter -- and the width a protected sample's
// subsample map has to be shifted by.
static constexpr uint32_t START_CODE_SIZE = 4;

// SampleEncryptionBox flag: every record carries a subsample map.
static constexpr uint32_t SENC_SUBSAMPLES = 0x000002;

// Above this, a 'seig' group description index names one in the enclosing `traf`
// rather than in `stbl` (ISO/IEC 14496-12 8.9.2.3).
static constexpr uint32_t FRAGMENT_GROUP_BASE = 0x10000;

static auto encryptionSchemeOf(uint32_t scheme_type) -> OMEncryptionScheme {
  switch (scheme_type) {
    case ATOM('c', 'e', 'n', 'c'): return OM_ENCRYPTION_CENC;
    case ATOM('c', 'b', 'c', '1'): return OM_ENCRYPTION_CBC1;
    case ATOM('c', 'e', 'n', 's'): return OM_ENCRYPTION_CENS;
    case ATOM('c', 'b', 'c', 's'): return OM_ENCRYPTION_CBCS;
    // PIFF predates common encryption and is `cenc` by another name, so files
    // carrying a standard `tenc` and `senc` are readable as they stand.
    case ATOM('p', 'i', 'f', 'f'): return OM_ENCRYPTION_CENC;
    default: return OM_ENCRYPTION_NONE;
  }
}

static auto isMp4aVariant(uint32_t fmt) -> bool {
  return fmt == ATOM('m', 'p', '4', 'a') || fmt == ATOM('M', 'P', '4', 'A');
}

static auto isPcmVariant(uint32_t fmt) -> bool {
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

// QuickTime sound four-CCs carry the layout. A `wave/enda` box may flip the endianness,
// so that is resolved separately.
enum class PcmLayout : uint8_t { Unknown,
                                 U8,
                                 S16,
                                 S24,
                                 S32,
                                 F32,
                                 F64 };

static auto pcmLayoutOf(uint32_t fmt) -> PcmLayout {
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

// `sowt` ("twos" reversed) is the only inherently little-endian code; every
// other QuickTime PCM four-CC is big-endian unless `enda` says otherwise.
static auto pcmDefaultLittleEndian(uint32_t fmt) -> bool {
  return fmt == ATOM('s', 'o', 'w', 't') || fmt == ATOM('r', 'a', 'w', ' ');
}

// OM_CODEC_NONE for layouts this codec set has no id for (big-endian float).
// Reporting the track as unsupported beats decoding it as noise.
static auto pcmCodecId(PcmLayout layout, bool little_endian) -> OMCodecId {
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

static auto pcmBitDepth(PcmLayout layout) -> uint32_t {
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

// --- AC-3 family, ETSI TS 102 366 -----------------------------------------

static auto ac3SampleRate(uint32_t fscod) -> uint32_t {
  static constexpr uint32_t RATES[] = {48000, 44100, 32000};
  return fscod < std::size(RATES) ? RATES[fscod] : 0u;
}

// acmod names the main audio-service channel arrangement; 0 is dual mono.
static auto ac3Channels(uint32_t acmod) -> uint32_t {
  static constexpr uint8_t CHANNELS[] = {2, 1, 2, 3, 3, 4, 4, 5};
  return acmod < std::size(CHANNELS) ? CHANNELS[acmod] : 0u;
}

static auto ac3BitRateKbps(uint32_t bit_rate_code) -> uint32_t {
  static constexpr uint16_t RATES[] = {32, 40, 48, 56, 64, 80, 96,
                                       112, 128, 160, 192, 224, 256, 320,
                                       384, 448, 512, 576, 640};
  return bit_rate_code < std::size(RATES) ? RATES[bit_rate_code] : 0u;
}

// chan_loc marks which extra channels the dependent substreams add on top of
// the independent substream's own acmod/lfeon arrangement.
static auto eac3DependentChannels(uint32_t chan_loc) -> uint32_t {
  static constexpr uint8_t PER_BIT[] = {
      2, // Lc/Rc
      2, // Lrs/Rrs
      1, // Cs
      1, // Ts
      2, // Lsd/Rsd
      2, // Lw/Rw
      2, // Lvh/Rvh
      1, // Cvh
      1, // LFE2
  };
  uint32_t extra = 0;
  for (size_t bit = 0; bit < std::size(PER_BIT); ++bit) {
    if (chan_loc & (1u << bit)) extra += PER_BIT[bit];
  }
  return extra;
}

static auto dtsProfile(uint32_t fmt) -> std::optional<OMProfile> {
  switch (fmt) {
    case ATOM('d', 't', 's', 'c'): return OM_PROFILE_DTS;
    case ATOM('d', 't', 's', 'h'): return OM_PROFILE_DTS_HD_HRA;
    case ATOM('d', 't', 's', 'l'): return OM_PROFILE_DTS_HD_MA;
    case ATOM('d', 't', 's', 'e'): return OM_PROFILE_DTS_EXPRESS;
    default: return std::nullopt;
  }
}

// --- Descriptive metadata (iTunes-style `ilst`, and QuickTime `udta`) -------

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

static auto textMetadataKey(uint32_t atom) -> const Key* {
  for (const MetadataTag& tag : TEXT_TAGS) {
    if (tag.atom == atom) return &tag.key;
  }
  return nullptr;
}

// iTunes text may be UTF-16BE; everything downstream expects UTF-8.
inline auto utf16BeToUtf8(std::span<const uint8_t> bytes) -> std::string {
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

// Big-endian integer of whatever width the payload happens to be.
inline auto readBigEndianInt(std::span<const uint8_t> bytes, bool is_signed) -> int64_t {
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

// Empty for "und" and for the Macintosh code-page form, which sets the top bit.
inline auto decodeIso639(uint16_t packed) -> std::string {
  if (packed == 0 || (packed & 0x8000u) != 0) return {};

  std::string code(3, '\0');
  for (int i = 0; i < 3; ++i) {
    const auto letter = static_cast<char>(0x60u + ((packed >> (10 - 5 * i)) & 0x1Fu));
    if (letter < 'a' || letter > 'z') return {};
    code[static_cast<size_t>(i)] = letter;
  }
  return code == "und" ? std::string {} : code;
}

// `esds` and friends appear under both audio and video entries, so the kind travels with
// the recursion.
enum class SampleEntryKind : uint8_t { None,
                                       Mp4aAudio,
                                       AlacAudio,
                                       Pcm,
                                       OtherAudio,
                                       Mpeg4Video,
                                       OtherVideo };

static auto isAudioEntry(SampleEntryKind kind) -> bool {
  return kind == SampleEntryKind::Mp4aAudio || kind == SampleEntryKind::AlacAudio ||
         kind == SampleEntryKind::Pcm || kind == SampleEntryKind::OtherAudio;
}

// Object types whose config continues with a GASpecificConfig: the plain AAC
// coders and their error-resilient counterparts, which reuse the same layout.
static constexpr auto usesGaSpecificConfig(uint32_t aot) -> bool {
  return (aot >= 1 && aot <= 4) || aot == 6 || aot == 7 || aot == 17 ||
         (aot >= 19 && aot <= 23);
}

static auto parseAudioSpecificConfig(std::span<const uint8_t> asc,
                                     uint32_t& out_sample_rate,
                                     uint32_t& out_channels,
                                     OMProfile& out_profile) -> bool {
  if (asc.empty()) return false;

  BitReader r(asc);

  // 0 rather than a truncated value when the config runs out: BitReader reads past the end
  // as zeroes, and a zero AOT or frequency index is meaningful.
  auto readAot = [&]() -> uint32_t {
    if (r.bitsLeft() < 5) return 0;
    const uint32_t aot = r.readBits(5);
    if (aot != 31) return aot;
    return r.bitsLeft() >= 6 ? 32u + r.readBits(6) : 0u;
  };

  // samplingFrequencyIndex (4), with an escape to an explicit 24-bit rate.
  auto readSampleRate = [&]() -> uint32_t {
    if (r.bitsLeft() < 4) return 0;
    const uint32_t idx = r.readBits(4);
    if (idx == 0xF) return r.bitsLeft() >= 24 ? r.readBits(24) : 0u;
    return idx < std::size(AAC_SAMPLE_RATES) ? AAC_SAMPLE_RATES[idx] : 0u;
  };

  uint32_t aot = readAot();
  const uint32_t sample_rate = readSampleRate();

  const uint32_t ch_cfg = r.readBits(4);
  const uint32_t channels = (ch_cfg < std::size(AAC_CHANNELS)) ? AAC_CHANNELS[ch_cfg] : 0u;

  uint32_t ext_sr = 0;
  bool sbr_found = false;
  bool ps_found = false;

  if (aot == 5 || aot == 29) {
    if (aot == 29) ps_found = true;
    ext_sr = readSampleRate();
    aot = readAot();
    sbr_found = true;
  }

  // GASpecificConfig must be consumed before the 0x2B7 extension scan.
  if (usesGaSpecificConfig(aot)) {
    r.skipBits(1);                    // frameLengthFlag
    if (r.readFlag()) r.skipBits(14); // dependsOnCoreCoder → coreCoderDelay
    r.skipBits(1);                    // extensionFlag
  }

  // Implicit SBR/PS signalling. Speculative: without the sync word or the SBR flag the cursor
  // must stay where it was.
  auto scanExtension = [&](uint32_t want_aot) -> bool {
    const size_t saved = r.bitPosition();
    if (r.bitsLeft() >= 11 && r.readBits(11) == 0x2B7u && readAot() == want_aot &&
        r.readFlag()) {
      return true;
    }
    r.seekBits(saved);
    return false;
  };

  if (!sbr_found && scanExtension(5)) {
    sbr_found = true;
    ext_sr = readSampleRate();
    if (scanExtension(29)) ps_found = true;
  }

  // --- Write outputs ---

  if (sample_rate) out_sample_rate = sample_rate;
  if (sbr_found && ext_sr) out_sample_rate = ext_sr;
  if (channels) out_channels = channels;
  if (ps_found && out_channels == 1) out_channels = 2; // PS always upmixes mono → stereo

  uint32_t final_aot = aot;
  if (ps_found)
    final_aot = 29;
  else if (sbr_found)
    final_aot = 5;
  if (final_aot > 0) out_profile = static_cast<OMProfile>(final_aot);

  return true;
}

struct STSCEntry {
  uint32_t first_chunk;
  uint32_t samples_per_chunk;
  uint32_t sample_description_index;
};

struct STTSEntry {
  uint32_t sample_count;
  uint32_t sample_delta;
};

struct CTTSEntry {
  uint32_t sample_count;
  int32_t sample_offset;
};

struct ELSTEntry {
  int64_t segment_duration = 0;
  int64_t media_time = 0;
  int32_t media_rate = 1;
};

struct TREXEntry {
  uint32_t track_id = 0;
  uint32_t default_sample_description_index = 0;
  uint32_t default_sample_duration = 0;
  uint32_t default_sample_size = 0;
  uint32_t default_sample_flags = 0;
};

// A sample's protection except its own initialization vector. `tenc` states one for
// the whole track; a 'seig' group may state others where keys rotate mid-flight.
struct CencKey {
  bool is_protected = false;
  // Width of the per-sample initialization vector. 0 means `constant_iv` stands in
  // for it, which is how `cbcs` is normally packaged.
  uint8_t iv_size = 0;
  uint8_t constant_iv_size = 0;
  uint8_t crypt_byte_block = 0;
  uint8_t skip_byte_block = 0;
  uint8_t key_id[16] = {};
  uint8_t constant_iv[16] = {};

  // Written out rather than defaulted: a defaulted one makes the type trivially comparable, and
  // MSVC's std::find then takes it for a machine word to compare and fails to build.
  auto operator==(const CencKey& o) const -> bool {
    return is_protected == o.is_protected && iv_size == o.iv_size && constant_iv_size == o.constant_iv_size &&
           crypt_byte_block == o.crypt_byte_block && skip_byte_block == o.skip_byte_block &&
           std::memcmp(key_id, o.key_id, sizeof(key_id)) == 0 &&
           std::memcmp(constant_iv, o.constant_iv, sizeof(constant_iv)) == 0;
  }
};

// Indices rather than carried data: a sample table runs to hundreds of thousands, and only
// the samples read need a SampleEncryption built.
struct CencSample {
  uint32_t key_index = 0;
  uint32_t subsample_first = 0;
  uint32_t subsample_count = 0;
  uint8_t iv[16] = {};
  uint8_t iv_size = 0;
  // A sample can be in the clear inside a protected track, which is how a stream's
  // clear lead is packaged.
  bool is_protected = true;
};

// A track's protection, assembled across scopes: the sample entry's `sinf` for the
// keys, each `traf` or the `stbl` for the per-sample records.
struct TrackCrypto {
  OMEncryptionScheme scheme = OM_ENCRYPTION_NONE;
  // [0] is the `tenc` default; the rest are what 'seig' groups named. Empty for a
  // track common encryption does not apply to.
  std::vector<CencKey> keys;
  std::vector<CencSample> samples;
  // Flat, addressed by CencSample: one allocation per fragment, not per sample.
  std::vector<SubsampleEntry> subsamples;
};

// Held until the box is read out: these may arrive in any order, in a `traf` even after the
// `trun`s the samples come from.
struct CryptoScope {
  // Raw body: reading it needs each sample's IV width, settled by this scope's 'seig' groups.
  std::vector<uint8_t> senc;
  // `saiz`: each auxiliary record's length, the fallback for a container that states
  // the same information outside a `senc`.
  std::vector<uint8_t> aux_sizes;
  uint32_t aux_default_size = 0;
  uint32_t aux_sample_count = 0;
  // `saio`: where those records are. Only the first offset is used, since the records
  // are stored back to back from there.
  std::vector<uint64_t> aux_offsets;
  // 'seig' group descriptions, in the box's order, so index 0 is its first.
  std::vector<CencKey> group_keys;
  // 'seig' SampleToGroup runs: {sample_count, group_description_index}.
  std::vector<std::pair<uint32_t, uint32_t>> group_runs;

  auto hasAuxInfo() const -> bool {
    return !aux_offsets.empty() && aux_sample_count != 0 &&
           (aux_default_size != 0 || !aux_sizes.empty());
  }
};

// Counts are 32-bit fields from the file, so corrupt bytes can ask for tens of gigabytes.
inline auto clampEntryCount(const ByteReader& r, uint32_t count,
                            size_t bytes_per_entry) -> uint32_t {
  const size_t max_entries = r.remaining() / bytes_per_entry;
  return static_cast<uint32_t>(std::min<size_t>(count, max_entries));
}

// Split rather than multiplied first, so a long file cannot overflow.
inline auto toNanoseconds(int64_t value, uint32_t timescale) -> int64_t {
  if (timescale == 0) return value;
  const int64_t scale = static_cast<int64_t>(timescale);
  return (value / scale) * 1'000'000'000LL + ((value % scale) * 1'000'000'000LL) / scale;
}

inline auto rescaleTime(int64_t value, uint32_t from, uint32_t to) -> int64_t {
  if (from == 0 || to == 0 || from == to) return value;
  const auto from_scale = static_cast<int64_t>(from);
  const auto to_scale = static_cast<int64_t>(to);
  return (value / from_scale) * to_scale + ((value % from_scale) * to_scale) / from_scale;
}

struct Sample {
  int64_t offset = 0;
  uint32_t size = 0;
  int64_t pts = 0;
  int64_t dts = 0;
  uint32_t duration = 0;
  int32_t stream_index = 0;
  bool is_keyframe = false;
  // Index into TrackCrypto::samples, or -1. Until applyCryptoScope(), the sample's number
  // within its `traf` or `stbl`, which is how auxiliary records address it.
  int32_t crypto = -1;
};

struct BMFFTrack {
  uint32_t timescale = 0;
  uint32_t handler = 0;
  int32_t index = -1;
  int64_t start_dts = 0;
  int64_t track_duration = 0;
  // For a fragment with no `tfdt`. Segment-at-a-time only: the previous fragment's samples
  // are gone by then, so the running decode time cannot be recovered from them.
  int64_t next_fragment_dts = 0;
  Track track = {};
  std::unique_ptr<BitStreamFilter> bsf;

  // Reframing a protected sample needs this: it locates the prefixes the subsample map moves over.
  uint8_t nal_length_size = 0;

  TrackCrypto crypto;
  // The `stbl`'s own scope, for a file that is not fragmented and states its
  // auxiliary records there.
  CryptoScope stbl_crypto;
  // Whether each `stsd` entry is protected, by 1-based description index. A stream
  // with a clear lead describes it with a second, unprotected entry.
  std::vector<uint8_t> protected_entries;

  std::vector<uint32_t> sample_sizes;
  // The constant-size form of `stsz`, which leaves `sample_sizes` empty: hours of PCM are
  // hundreds of millions of samples, all of one size.
  uint32_t constant_sample_size = 0;
  uint32_t constant_sample_count = 0;
  std::vector<int64_t> chunk_offsets;
  std::vector<uint32_t> sync_samples;
  // Runs of samples in a 'rap ' / 'sync' sample group: {first (1-based), count}.
  std::vector<std::pair<uint64_t, uint32_t>> rap_ranges;
  std::vector<STSCEntry> stsc_entries;
  std::vector<STTSEntry> stts_entries;
  std::vector<CTTSEntry> ctts_entries;
  std::vector<ELSTEntry> elst_entries;
  std::vector<Sample> samples;
  // Track ids of QuickTime chapter tracks, from `tref/chap`.
  std::vector<uint32_t> chapter_refs;

  // Only means the samples take the crypto path: a clear lead or 'seig' override decides per sample.
  auto hasCrypto() const -> bool { return !crypto.keys.empty(); }

  auto sampleCount() const -> size_t {
    return constant_sample_count > 0 ? constant_sample_count : sample_sizes.size();
  }
  auto sampleSize(size_t i) const -> uint32_t {
    return constant_sample_count > 0 ? constant_sample_size : sample_sizes[i];
  }

  // Nothing said leaves the `tenc` default: a file of only protected samples need not repeat itself.
  auto entryIsProtected(uint32_t description_index) const -> bool {
    if (description_index >= 1 && description_index <= protected_entries.size()) {
      return protected_entries[description_index - 1] != 0;
    }
    return hasCrypto();
  }
};

// MovieHeaderBox: creation and modification times, then the timescale. The
// times count seconds from 1904-01-01 UTC rather than the Unix epoch.
inline void parseMvhd(std::span<const uint8_t> body, uint32_t& out_movie_timescale,
                      Dictionary& metadata) {
  constexpr int64_t EPOCH_1904_UNIX = -2'082'844'800LL;

  ByteReader r(body);
  const uint8_t version = r.u8();
  r.skip(3);

  const int64_t creation_time = (version == 1) ? static_cast<int64_t>(r.u64be())
                                               : static_cast<int64_t>(r.u32be());
  r.skip(version == 1 ? 8 : 4); // modification_time
  out_movie_timescale = r.u32be();

  if (creation_time > 0 && r.ok()) {
    metadata.setString(CREATION_TIME,
                       date_time::formatIso8601Utc(creation_time + EPOCH_1904_UNIX));
  }
}

inline void parseTkhd(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  const uint8_t version = r.u8();
  r.skip(3);
  r.skip(version == 1 ? 16 : 8);
  track.track.id = static_cast<int32_t>(r.u32be());

  // The display matrix, as far as it turns the picture by a quarter: a b / c d in 16.16.
  r.skip(4 + (version == 1 ? 8 : 4) + 8 + 8); // reserved, duration, reserved, layer..volume
  const auto a = static_cast<int32_t>(r.u32be());
  const auto b = static_cast<int32_t>(r.u32be());
  r.skip(4);
  const auto c = static_cast<int32_t>(r.u32be());
  const auto d = static_cast<int32_t>(r.u32be());
  if (!r.ok()) return;
  constexpr int32_t ONE = 0x10000;
  int32_t rotation = 0;
  if (a == 0 && d == 0 && b == ONE && c == -ONE) rotation = 90;
  else if (a == -ONE && d == -ONE && b == 0 && c == 0) rotation = 180;
  else if (a == 0 && d == 0 && b == -ONE && c == ONE) rotation = 270;
  if (rotation) track.track.metadata.setInt32(ROTATION, rotation);
}

inline void parseMdhd(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  const uint8_t version = r.u8();
  r.skip(3);
  if (version == 1) {
    r.skip(16);
    track.timescale = static_cast<uint32_t>(r.u64be());
    track.track_duration = r.i64be();
  } else {
    r.skip(8);
    track.timescale = r.u32be();
    track.track_duration = static_cast<int64_t>(r.u32be());
  }

  if (const std::string language = decodeIso639(r.u16be()); !language.empty()) {
    track.track.metadata.setString(LANGUAGE, language);
  }
}

inline void parseHdlr(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  r.skip(4); // version + flags
  // ISO's pre_defined is QuickTime's component type. QuickTime also puts a
  // data-handler `hdlr` (`dhlr`, subtype `alis`/`url `) in `minf`; it must not
  // overwrite the media handler from `mdia`.
  const auto component_bytes = r.bytes(4);
  if (component_bytes.size() < 4 || load_u32(component_bytes.data()) == ATOM('d', 'h', 'l', 'r')) return;
  // ATOM() packs four-CCs in native order, so the raw bytes must be loaded the
  // same way; a fixed-endian read only matches on little-endian hosts.
  const auto handler_bytes = r.bytes(4);
  if (handler_bytes.size() < 4) return;
  const uint32_t h = load_u32(handler_bytes.data());
  track.handler = h;
  switch (h) {
    case ATOM('s', 'o', 'u', 'n'): track.track.format.type = OM_MEDIA_AUDIO; break;
    case ATOM('v', 'i', 'd', 'e'): track.track.format.type = OM_MEDIA_VIDEO; break;
    case ATOM('s', 'u', 'b', 't'):
    case ATOM('t', 'e', 'x', 't'):
    case ATOM('s', 'b', 't', 'l'):
    case ATOM('c', 'l', 'c', 'p'): track.track.format.type = OM_MEDIA_SUBTITLE; break;
    default: track.track.format.type = OM_MEDIA_NONE; break;
  }
}

inline void parseElst(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  const uint8_t version = r.u8();
  r.skip(3);
  const uint32_t count = clampEntryCount(r, r.u32be(), version == 1 ? 20 : 12);

  track.elst_entries.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    ELSTEntry e;
    if (version == 1) {
      e.segment_duration = r.i64be();
      e.media_time = r.i64be();
    } else {
      e.segment_duration = static_cast<int64_t>(r.u32be());
      e.media_time = static_cast<int64_t>(r.i32be());
    }
    e.media_rate = r.i32be() >> 16;
    track.elst_entries.push_back(e);
  }
}

// Subtracted from every decode timestamp, in the track's timescale. Folds a leading empty
// edit and the first playable edit into one number, as FFmpeg does. Empty-edit durations
// are in the movie timescale, so they are rescaled first.
inline auto getEditListStartDts(const BMFFTrack& track, uint32_t movie_timescale) -> int64_t {
  int64_t empty_duration = 0; // movie timescale

  for (const ELSTEntry& entry : track.elst_entries) {
    if (entry.media_time < 0) {
      empty_duration += entry.segment_duration;
      continue;
    }
    if (entry.media_rate != 1) continue; // a speed-altering segment, not a start point
    return entry.media_time - rescaleTime(empty_duration, movie_timescale, track.timescale);
  }

  // Only empty edits: the track is delayed and then plays from its own start.
  return -rescaleTime(empty_duration, movie_timescale, track.timescale);
}

inline void applyEditList(BMFFTrack& track, uint32_t movie_timescale) {
  track.start_dts = getEditListStartDts(track, movie_timescale);
}

inline void parseColr(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 4) return;
  ByteReader r(body);
  const uint32_t colour_type = load_u32(r.bytes(4).data());

  uint16_t primaries = 0, transfer = 0, matrix = 0;
  OMColorRange range = OM_COLOR_RANGE_UNSPECIFIED;
  switch (colour_type) {
    case ATOM('n', 'c', 'l', 'x'):
      if (body.size() < 11) return;
      primaries = r.u16be();
      transfer = r.u16be();
      matrix = r.u16be();
      range = (r.u8() & 0x80u) ? OM_COLOR_RANGE_FULL : OM_COLOR_RANGE_LIMITED;
      break;
    case ATOM('n', 'c', 'l', 'c'):
    case ATOM('r', 'I', 'C', 'C'):
    case ATOM('p', 'r', 'o', 'f'):
      if (body.size() < 10) return;
      primaries = r.u16be();
      transfer = r.u16be();
      matrix = r.u16be();
      break;
    default:
      return;
  }

  track.track.format.video.color_primaries = color_codes::primariesFromCode(primaries);
  track.track.format.video.color_space = color_codes::colorSpaceFromMatrix(matrix);
  track.track.format.video.transfer_char = color_codes::transferFromCode(transfer);
  track.track.format.video.color_range = range;
}

// Absent leaves {0,0}, which also means square pixels.
inline void parsePasp(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 8) return;
  const uint32_t h_spacing = load_u32_be(body.data());
  const uint32_t v_spacing = load_u32_be(body.data() + 4);
  if (h_spacing == 0 || v_spacing == 0) return;

  track.track.format.video.sample_aspect_ratio = {static_cast<int>(h_spacing),
                                                  static_cast<int>(v_spacing)};
}

// FieldHandlingBox: fields(8), detail(8). `detail` only means anything for
// interlaced content, where it says which field leads in coding and in display.
inline void parseFiel(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 1) return;

  auto& field_order = track.track.format.video.field_order;
  const uint8_t fields = body[0];

  if (fields == 1) {
    field_order = OM_FIELD_PROGRESSIVE;
    return;
  }
  if (fields != 2 || body.size() < 2) return;

  switch (body[1]) {
    case 1: field_order = OM_FIELD_TT; break;
    case 6: field_order = OM_FIELD_BB; break;
    case 9: field_order = OM_FIELD_BT; break;
    case 14: field_order = OM_FIELD_TB; break;
    default: field_order = OM_FIELD_UNKNOWN; break;
  }
}

// Centre-relative in the box, but cropping wants edges. Runs after width and height are
// known: the entry's fixed fields are read before its children.
inline void parseClap(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 32) return;

  auto& video = track.track.format.video;
  const uint32_t width = video.width;
  const uint32_t height = video.height;
  if (width == 0 || height == 0) return;

  ByteReader r(body);
  const int64_t clean_width_n = r.i32be();
  const int64_t clean_width_d = r.i32be();
  const int64_t clean_height_n = r.i32be();
  const int64_t clean_height_d = r.i32be();
  const int64_t horiz_off_n = r.i32be();
  const int64_t horiz_off_d = r.i32be();
  const int64_t vert_off_n = r.i32be();
  const int64_t vert_off_d = r.i32be();
  if (clean_width_d <= 0 || clean_height_d <= 0 || horiz_off_d <= 0 || vert_off_d <= 0) {
    return;
  }

  const int64_t clean_width = clean_width_n / clean_width_d;
  const int64_t clean_height = clean_height_n / clean_height_d;
  if (clean_width <= 0 || clean_height <= 0 ||
      clean_width > width || clean_height > height) {
    return;
  }

  // Centres are expressed in half-pixels to keep the odd-size case exact.
  const int64_t centre_x2 = static_cast<int64_t>(width) - 1 + 2 * (horiz_off_n / horiz_off_d);
  const int64_t centre_y2 = static_cast<int64_t>(height) - 1 + 2 * (vert_off_n / vert_off_d);
  const int64_t left2 = centre_x2 - (clean_width - 1);
  const int64_t top2 = centre_y2 - (clean_height - 1);
  if (left2 < 0 || top2 < 0 || (left2 % 2) != 0 || (top2 % 2) != 0) return;

  const int64_t left = left2 / 2;
  const int64_t top = top2 / 2;
  if (left + clean_width > width || top + clean_height > height) return;

  video.crop.left = static_cast<uint32_t>(left);
  video.crop.top = static_cast<uint32_t>(top);
  video.crop.right = static_cast<uint32_t>(width - clean_width - left);
  video.crop.bottom = static_cast<uint32_t>(height - clean_height - top);
}

inline void parseMdcv(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 24) return;
  ByteReader r(body);
  auto& md = track.track.format.video.mastering_display;
  for (int i = 0; i < 3; ++i) {
    md.display_primaries[i][0] = r.u16be();
    md.display_primaries[i][1] = r.u16be();
  }
  md.white_point[0] = r.u16be();
  md.white_point[1] = r.u16be();
  md.max_display_mastering_luminance = r.u32be();
  md.min_display_mastering_luminance = r.u32be();
  md.has_value = true;
}

inline void parseClli(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 4) return;
  ByteReader r(body);
  auto& cll = track.track.format.video.content_light_level;
  cll.max_content_light_level = r.u16be();
  cll.max_pic_average_light_level = r.u16be();
  cll.has_value = true;
}

inline void parseBtrt(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 12) return;
  ByteReader r(body);
  r.skip(8);
  if (const uint32_t avg = r.u32be(); avg) {
    track.track.bitrate = avg;
  }
}

inline auto parseAvcc(std::span<const uint8_t> body,
                      BMFFTrack& track) -> bool {
  auto config = parseAvcDecoderConfig(body);
  if (!config) return false;

  track.track.format.profile = config->constrained_baseline
                                   ? OM_PROFILE_H264_CONSTRAINED_BASELINE
                                   : static_cast<OMProfile>(config->profile_idc);
  track.track.extradata = config->annexb_extradata;
  track.nal_length_size = config->nal_length_size;
  track.bsf = std::make_unique<AnnexBFilter>(
      config->nal_length_size, std::move(config->annexb_extradata));

  return true;
}

inline auto parseHvcc(std::span<const uint8_t> body,
                      BMFFTrack& track) -> bool {
  auto config = parseHevcDecoderConfig(body);
  if (!config) return false;

  if (config->profile_idc) {
    track.track.format.profile = static_cast<OMProfile>(config->profile_idc);
  }
  track.track.extradata = config->annexb_extradata;
  track.nal_length_size = config->nal_length_size;
  track.bsf = std::make_unique<AnnexBFilter>(
      config->nal_length_size, std::move(config->annexb_extradata));

  return true;
}

inline auto parseDolbyVisionConfiguration(std::span<const uint8_t> body,
                                          BMFFTrack& track) -> bool {
  if (body.size() < 4) return false;

  ByteReader r(body);
  const uint8_t major = r.u8();
  const uint8_t minor = r.u8();
  const uint8_t profile_level = r.u8();
  const uint8_t flags = r.u8();
  if (!r.ok()) return false;

  track.track.metadata.setBool(DOLBY_VISION_PRESENT, true);
  track.track.metadata.setBinary(DOLBY_VISION_CONFIG, body);
  track.track.metadata.setInt32(DOLBY_VISION_VERSION_MAJOR, major);
  track.track.metadata.setInt32(DOLBY_VISION_VERSION_MINOR, minor);
  track.track.metadata.setInt32(DOLBY_VISION_PROFILE, profile_level >> 1u);
  track.track.metadata.setInt32(DOLBY_VISION_LEVEL, ((profile_level & 0x01u) << 5u) | (flags >> 3u));
  track.track.metadata.setBool(DOLBY_VISION_RPU_PRESENT, (flags & 0x04u) != 0);
  track.track.metadata.setBool(DOLBY_VISION_EL_PRESENT, (flags & 0x02u) != 0);
  track.track.metadata.setBool(DOLBY_VISION_BL_PRESENT, (flags & 0x01u) != 0);

  if (body.size() >= 5) {
    track.track.metadata.setInt32(DOLBY_VISION_BL_SIGNAL_COMPATIBILITY_ID, body[4] >> 4u);
  }

  return true;
}

inline auto parseVvcc(std::span<const uint8_t> body,
                      BMFFTrack& track) -> bool {
  // VvcConfigurationBox is a FullBox: version(8) | flags(24) precede the record.
  if (body.size() < 4 || body[0] != 0) return false;
  auto config = parseVvcDecoderConfig(body.subspan(4));
  if (!config) return false;

  if (config->profile_idc) {
    track.track.format.profile = static_cast<OMProfile>(config->profile_idc);
  }
  track.track.extradata = config->annexb_extradata;
  track.nal_length_size = config->nal_length_size;
  track.bsf = std::make_unique<AnnexBFilter>(
      config->nal_length_size, std::move(config->annexb_extradata));

  return true;
}

// Luma depth has nowhere to live in MediaFormat's video arm, so it is left out rather than
// written into the audio arm of the same union.
inline void parseEvcc(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 12) return;

  track.track.format.profile = static_cast<OMProfile>(body[1]);
  track.track.format.level = body[2];
  track.track.extradata.assign(body.begin(), body.end());
}

// Extradata keeps everything from `profile` on, which is what VP9 consumers expect.
inline void parseVpcc(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 5) return;
  track.track.format.profile = static_cast<OMProfile>(body[4]);
  track.track.extradata.assign(body.begin() + 4, body.end());

  if (body.size() < 10) return;
  auto& video = track.track.format.video;
  video.color_range = (body[6] & 0x01u) ? OM_COLOR_RANGE_FULL : OM_COLOR_RANGE_LIMITED;
  video.color_primaries = color_codes::primariesFromCode(body[7]);
  video.transfer_char = color_codes::transferFromCode(body[8]);
  video.color_space = color_codes::colorSpaceFromMatrix(body[9]);
}

inline void parseAv1c(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 2) return;
  track.track.format.profile = static_cast<OMProfile>((body[1] >> 5) & 0x07);
  track.track.extradata.assign(body.begin(), body.end());
}

// InputSampleRate only records what the encoder was fed; Opus always decodes at 48 kHz.
// dOps is the big-endian twin of Ogg's OpusHead (RFC 7845 5.1). Everything in OpenMedia that
// takes Opus extradata (the decoder, the Matroska muxer's CodecPrivate) wants the OpusHead, so
// the box is rewritten into one here; the BMFF muxer turns it back into dOps.
inline void parseDops(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 11 || body[0] != 0) return;
  const uint8_t channels = body[1];
  const uint8_t family = body[10];
  const size_t table = family != 0 ? 2u + channels : 0u;
  if (body.size() < 11u + table) return;
  track.track.format.audio.channels = channels;
  track.track.format.audio.sample_rate = 48000u;

  std::vector<uint8_t> head(19 + table);
  std::memcpy(head.data(), "OpusHead", 8);
  head[8] = 1; // OpusHead version
  head[9] = channels;
  head[10] = body[3]; // pre-skip, BE -> LE
  head[11] = body[2];
  head[12] = body[7]; // input sample rate
  head[13] = body[6];
  head[14] = body[5];
  head[15] = body[4];
  head[16] = body[9]; // output gain
  head[17] = body[8];
  head[18] = family;
  if (table) std::memcpy(head.data() + 19, body.data() + 11, table);
  track.track.extradata = std::move(head);
}

// AudioSampleEntry habitually claims two channels even for 5.1, so only this box is
// trustworthy for the count.
inline void parseDac3(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 3) return;
  BitReader r(body);

  const uint32_t fscod = r.readBits(2);
  r.skipBits(5 + 3); // bsid + bsmod
  const uint32_t acmod = r.readBits(3);
  const uint32_t lfeon = r.readBits(1);
  const uint32_t bit_rate_code = r.readBits(5);
  if (!r.ok()) return;

  if (const uint32_t rate = ac3SampleRate(fscod)) {
    track.track.format.audio.sample_rate = rate;
  }
  if (const uint32_t channels = ac3Channels(acmod)) {
    track.track.format.audio.channels = channels + lfeon;
  }
  if (const uint32_t kbps = ac3BitRateKbps(bit_rate_code)) {
    track.track.bitrate = kbps * 1000u;
  }
}

// The first substream is the main programme; the rest are alternatives.
inline void parseDec3(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 5) return;
  BitReader r(body);

  const uint32_t data_rate = r.readBits(13);
  const uint32_t num_ind_sub = r.readBits(3) + 1u;

  uint32_t sample_rate = 0;
  uint32_t channels = 0;

  for (uint32_t i = 0; i < num_ind_sub && r.ok(); ++i) {
    const uint32_t fscod = r.readBits(2);
    r.skipBits(5 + 1 + 1 + 3); // bsid + reserved + asvc + bsmod
    const uint32_t acmod = r.readBits(3);
    const uint32_t lfeon = r.readBits(1);
    r.skipBits(3); // reserved
    const uint32_t num_dep_sub = r.readBits(4);

    uint32_t chan_loc = 0;
    if (num_dep_sub > 0) {
      chan_loc = r.readBits(9);
    } else {
      r.skipBits(1); // reserved
    }

    if (i == 0 && r.ok()) {
      sample_rate = ac3SampleRate(fscod);
      channels = ac3Channels(acmod) + lfeon + eac3DependentChannels(chan_loc);
    }
  }

  if (sample_rate) track.track.format.audio.sample_rate = sample_rate;
  if (channels) track.track.format.audio.channels = channels;
  if (data_rate) track.track.bitrate = data_rate * 1000u;
}

// Dolby TrueHD in ISOBMFF: format_info(32) peak_data_rate(15) reserved. The `mlpa` entry
// writes its rate as a plain 32-bit integer rather than 16.16, so this box is what holds it.
inline void parseDmlp(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 6) return;
  const auto info = truehd::describeFormatInfo(load_u32_be(body.data()));
  if (!info) return;
  auto& audio = track.track.format.audio;
  audio.sample_rate = info->sample_rate;
  if (info->channels) audio.channels = info->channels;
  const uint32_t peak = static_cast<uint32_t>(load_u16_be(body.data() + 4)) >> 1;
  if (peak) {
    track.track.bitrate =
        static_cast<uint32_t>(((static_cast<uint64_t>(peak) * info->sample_rate) + 8) >> 4);
  }
}

// The ChannelLayout mask needs the extension substream's asset tables to decode, so the
// sample entry's channel count stands.
inline void parseDdts(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 13) return;

  if (const uint32_t rate = load_u32_be(body.data())) {
    track.track.format.audio.sample_rate = rate;
  }
  if (const uint32_t avg_bitrate = load_u32_be(body.data() + 8)) {
    track.track.bitrate = avg_bitrate;
  }
  if (const uint8_t depth = body[12]) {
    track.track.format.audio.bit_depth = depth;
  }
}

inline void parseDfla(std::span<const uint8_t> body, BMFFTrack& track) {
  // Extradata is the bare 34-byte STREAMINFO body every FLAC consumer here expects.
  if (body.size() < 4 + 4 + 34) return;
  const uint8_t block_type = body[4] & 0x7Fu;
  if (block_type != 0 || load_u24_be(body.data() + 5) != 34) return;

  const uint8_t* si = body.data() + 8;
  track.track.extradata.assign(si, si + 34);

  // STREAMINFO packs, after the block/frame size fields, 20 bits of sample
  // rate, 3 bits of channels-1 and 5 bits of bits-per-sample-1.
  const uint32_t packed = load_u32_be(si + 10);
  const uint32_t sample_rate = packed >> 12;
  if (sample_rate) track.track.format.audio.sample_rate = sample_rate;
  track.track.format.audio.channels = ((packed >> 9) & 0x7u) + 1;
  track.track.format.audio.bit_depth = ((packed >> 4) & 0x1Fu) + 1;
}

// mp4v carries MPEG-4 Visual configuration here, so its payload is opaque extradata.
inline void parseEsds(std::span<const uint8_t> body, BMFFTrack& track, bool is_audio) {
  ByteReader r(body);
  r.skip(4); // version + flags

  auto readDescLen = [&]() -> uint32_t {
    uint32_t len = 0;
    for (int i = 0; i < 4; ++i) {
      const uint8_t b = r.u8();
      len = (len << 7) | (b & 0x7Fu);
      if (!(b & 0x80u)) break;
    }
    return len;
  };

  if (r.u8() != 0x03) return;
  const uint32_t es_len = readDescLen();
  const size_t es_end = r.tell() + es_len;
  if (es_end > r.size()) return;

  r.skip(2); // ES_ID
  const uint8_t es_flags = r.u8();
  if (es_flags & 0x80u) { r.skip(2); }      // streamDependenceFlag → dependsOn_ES_ID
  if (es_flags & 0x40u) { r.skip(r.u8()); } // URL_Flag → URL_length + URL_string
  if (es_flags & 0x20u) { r.skip(2); }      // OCRstreamFlag → OCR_ES_Id

  while (r.tell() < es_end) {
    const uint8_t tag = r.u8();
    const uint32_t len = readDescLen();
    const size_t next = r.tell() + len;
    if (next > r.size()) break;

    if (tag == 0x04 && len >= 13) {
      // DecoderConfigDescriptor
      r.skip(1); // objectTypeIndication
      r.skip(1); // streamType (6 bits) + upStream (1 bit) + reserved (1 bit)
      r.skip(3); // bufferSizeDB
      r.skip(4); // maxBitrate
      if (const uint32_t avg = r.u32be(); avg) {
        track.track.bitrate = avg;
      }

      while (r.tell() + 2 <= next) {
        const uint8_t sub_tag = r.u8();
        const uint32_t sub_len = readDescLen();
        if (sub_tag == 0x05 && sub_len > 0) {
          // DecoderSpecificInfo — read raw then strip trailing zeros down to 2-byte minimum
          const auto raw_bytes = r.bytes(std::min<size_t>(sub_len, r.remaining()));
          std::vector<uint8_t> raw(raw_bytes.begin(), raw_bytes.end());
          if (is_audio) {
            // Trailing zero padding confuses AudioSpecificConfig parsers; video
            // extradata is opaque and must be handed over byte for byte.
            while (raw.size() > 2 && raw.back() == 0x00) {
              raw.pop_back();
            }
          }
          track.track.extradata = raw;

          if (is_audio) {
            uint32_t sr = track.track.format.audio.sample_rate;
            uint32_t channels = track.track.format.audio.channels;
            OMProfile prof = track.track.format.profile;
            if (parseAudioSpecificConfig(raw, sr, channels, prof)) {
              track.track.format.audio.sample_rate = sr;
              track.track.format.audio.channels = channels;
              track.track.format.profile = prof;
            }
          }
        } else {
          r.skip(sub_len);
        }
      }
    }
    r.seek(next);
  }
}

inline void parseAlacSpecific(std::span<const uint8_t> body, BMFFTrack& track) {
  // ALACSpecificBox: 4-byte version/flags + 24-byte ALACSpecificConfig
  if (body.size() < 28) return;
  ByteReader r(body);
  r.skip(4); // version + flags
  const uint8_t* c = r.cur();
  track.track.format.audio.bit_depth = c[5];
  track.track.format.audio.channels = c[9];
  track.track.format.audio.sample_rate = load_u32_be(c + 20);
  const auto config = r.bytes(24);
  track.track.extradata.assign(config.begin(), config.end());
}

// The constant-size form stores no table, so the box body does not limit it; the stream does.
inline void parseStsz(std::span<const uint8_t> body, BMFFTrack& track,
                      size_t stream_size) {
  ByteReader r(body);
  r.skip(4);
  const uint32_t global_size = r.u32be();
  const uint32_t raw_count = r.u32be();

  if (global_size == 0) {
    const uint32_t count = clampEntryCount(r, raw_count, 4);
    track.sample_sizes.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
      track.sample_sizes[i] = r.u32be();
    }
    return;
  }

  const auto max_samples = static_cast<uint32_t>(
      std::min<size_t>(raw_count, stream_size / global_size));
  track.sample_sizes.clear();
  track.constant_sample_size = global_size;
  track.constant_sample_count = max_samples;
}

inline void parseStz2(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  r.skip(4);
  r.skip(3); // reserved
  const uint8_t field_size = r.u8();
  // 4-bit fields pack two samples per byte; anything but 4 or 8 is read as 16.
  const uint32_t count = (field_size == 4)
                             ? static_cast<uint32_t>(
                                   std::min<size_t>(r.u32be(), r.remaining() * 2))
                             : clampEntryCount(r, r.u32be(), field_size == 8 ? 1 : 2);
  track.sample_sizes.resize(count);

  switch (field_size) {
    case 4:
      for (uint32_t i = 0; i < count; i += 2) {
        const uint8_t b = r.u8();
        track.sample_sizes[i] = (b >> 4) & 0xFu;
        if (i + 1 < count) track.sample_sizes[i + 1] = b & 0xFu;
      }
      break;
    case 8:
      for (uint32_t i = 0; i < count; ++i) {
        track.sample_sizes[i] = r.u8();
      }
      break;
    default: // 16
      for (uint32_t i = 0; i < count; ++i) {
        track.sample_sizes[i] = r.u16be();
      }
      break;
  }
}

inline void parseStco(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  r.skip(4);
  const uint32_t count = clampEntryCount(r, r.u32be(), 4);
  track.chunk_offsets.resize(count);
  for (uint32_t i = 0; i < count; ++i) {
    track.chunk_offsets[i] = static_cast<int64_t>(r.u32be());
  }
}

inline void parseCo64(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  r.skip(4);
  const uint32_t count = clampEntryCount(r, r.u32be(), 8);
  track.chunk_offsets.resize(count);
  for (uint32_t i = 0; i < count; ++i) {
    track.chunk_offsets[i] = static_cast<int64_t>(r.u64be());
  }
}

inline void parseStsc(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  r.skip(4);
  const uint32_t count = clampEntryCount(r, r.u32be(), 12);
  track.stsc_entries.resize(count);
  for (auto& e : track.stsc_entries) {
    e.first_chunk = r.u32be();
    e.samples_per_chunk = r.u32be();
    e.sample_description_index = r.u32be();
  }
}

inline void parseStts(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  r.skip(4);
  const uint32_t count = clampEntryCount(r, r.u32be(), 8);
  track.stts_entries.resize(count);
  for (auto& e : track.stts_entries) {
    e.sample_count = r.u32be();
    e.sample_delta = r.u32be();
  }
}

inline void parseCtts(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  r.skip(4); // version + flags
  const uint32_t count = clampEntryCount(r, r.u32be(), 8);
  track.ctts_entries.resize(count);
  for (auto& e : track.ctts_entries) {
    e.sample_count = r.u32be();
    e.sample_offset = r.i32be();
  }
}

inline void parseStss(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  r.skip(4);
  const uint32_t count = clampEntryCount(r, r.u32be(), 4);
  track.sync_samples.resize(count);
  for (auto& s : track.sync_samples) {
    s = r.u32be();
  }
  std::sort(track.sync_samples.begin(), track.sync_samples.end());
}

// Open-GOP streams often list only the first IDR in stss and mark other random access points
// through a group; without these, seeking can only land on the first frame.
inline void parseSbgp(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  const uint8_t version = r.u8();
  r.skip(3);
  const auto grouping_bytes = r.bytes(4);
  if (grouping_bytes.size() != 4) return;
  const uint32_t grouping_type = load_u32(grouping_bytes.data());
  if (grouping_type != ATOM('r', 'a', 'p', ' ') &&
      grouping_type != ATOM('s', 'y', 'n', 'c')) {
    return;
  }
  if (version == 1) r.skip(4); // grouping_type_parameter

  const uint32_t count = clampEntryCount(r, r.u32be(), 8);
  uint64_t sample_number = 1;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t sample_count = r.u32be();
    const uint32_t group_description_index = r.u32be();
    if (!r.ok()) break;
    // Kept as runs: counts are unchecked until expanded against the real sample count.
    if (group_description_index != 0 && sample_count != 0) {
      track.rap_ranges.emplace_back(sample_number, sample_count);
    }
    sample_number += sample_count;
  }
}

inline void parseTrex(std::span<const uint8_t> body, std::vector<TREXEntry>& trex_entries) {
  if (body.size() < 24) return;
  ByteReader r(body);
  r.skip(4);

  TREXEntry entry;
  entry.track_id = r.u32be();
  entry.default_sample_description_index = r.u32be();
  entry.default_sample_duration = r.u32be();
  entry.default_sample_size = r.u32be();
  entry.default_sample_flags = r.u32be();

  const auto it = std::find_if(
      trex_entries.begin(), trex_entries.end(),
      [&](const TREXEntry& existing) { return existing.track_id == entry.track_id; });
  if (it != trex_entries.end()) {
    *it = entry;
  } else {
    trex_entries.push_back(entry);
  }
}

// `tenc` and 'seig' share this shape (23001-7 8.2.2, 6). In a version 0 `tenc` the crypt/skip
// byte is a reserved zero, reading as "no pattern", right for schemes that have none.
inline auto parseCencKey(ByteReader& r, CencKey& key) -> bool {
  r.skip(1); // reserved
  const uint8_t pattern = r.u8();
  key.crypt_byte_block = pattern >> 4u;
  key.skip_byte_block = pattern & 0x0Fu;
  key.is_protected = r.u8() != 0;
  key.iv_size = r.u8();

  const auto kid = r.bytes(sizeof(key.key_id));
  if (kid.size() != sizeof(key.key_id)) return false;
  memcpy(key.key_id, kid.data(), kid.size());

  if (key.is_protected && key.iv_size == 0) {
    const uint8_t declared = r.u8();
    const auto iv = r.bytes(declared <= sizeof(key.constant_iv) ? declared : 0);
    if (iv.empty()) return false;
    memcpy(key.constant_iv, iv.data(), iv.size());
    key.constant_iv_size = static_cast<uint8_t>(iv.size());
  }

  // The only widths common encryption defines, and the width every auxiliary record
  // is read against -- a third value puts all of them at the wrong offset.
  return r.ok() && (key.iv_size == 0 || key.iv_size == 8 || key.iv_size == 16);
}

// TrackEncryptionBox. A `schm` names the scheme but not the key, so this box is what
// makes a track decryptable rather than merely known to be encrypted.
inline void parseTenc(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  r.skip(4); // version + flags

  CencKey key;
  if (!parseCencKey(r, key)) return;

  if (track.crypto.keys.empty()) {
    track.crypto.keys.push_back(key);
  } else {
    track.crypto.keys[0] = key;
  }

  if (key.is_protected) {
    track.track.metadata.setBool(ENCRYPTED, true);
    track.track.metadata.setBinary(ENCRYPTION_KEY_ID, key.key_id);
  }
}

// Only 'seig': a stream rotating keys points at these from `sbgp` instead of a new `tenc`.
inline void parseSgpd(std::span<const uint8_t> body, CryptoScope& scope) {
  ByteReader r(body);
  const uint8_t version = r.u8();
  r.skip(3); // flags

  const auto grouping_bytes = r.bytes(4);
  if (grouping_bytes.size() != 4 ||
      load_u32(grouping_bytes.data()) != ATOM('s', 'e', 'i', 'g')) {
    return;
  }

  uint32_t default_length = 0;
  if (version == 1) default_length = r.u32be();
  if (version >= 2) r.skip(4); // default_sample_description_index

  // The shortest a 'seig' entry can be: reserved, pattern, isProtected, IV size, KID.
  constexpr size_t MIN_ENTRY_SIZE = 4 + 16;
  const uint32_t count = clampEntryCount(r, r.u32be(), MIN_ENTRY_SIZE);

  for (uint32_t i = 0; i < count && r.ok(); ++i) {
    // Version 0 states no length, so a 'seig' entry is as long as reading it makes it.
    uint32_t length = default_length;
    if (version == 1 && default_length == 0) length = r.u32be();
    if (length > r.remaining()) break;

    CencKey key;
    // A copy shares the body and the position, so `entry.tell()` is an absolute
    // offset into the body: only the distance it moved may be skipped over.
    const size_t before = r.tell();
    ByteReader entry = (length != 0) ? r.sub(length) : r;
    const bool read = parseCencKey(entry, key);
    if (length == 0) r.skip(entry.tell() - before);
    if (!read) break;

    scope.group_keys.push_back(key);
  }
}

// The 'seig' arm of SampleToGroupBox. Kept as runs, since one routinely covers a
// whole fragment.
inline void parseSeigGroups(std::span<const uint8_t> body, CryptoScope& scope) {
  ByteReader r(body);
  const uint8_t version = r.u8();
  r.skip(3);                   // flags
  r.skip(4);                   // grouping_type, already read by the caller
  if (version == 1) r.skip(4); // grouping_type_parameter

  const uint32_t count = clampEntryCount(r, r.u32be(), 8);
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t sample_count = r.u32be();
    const uint32_t group_description_index = r.u32be();
    if (!r.ok()) break;
    scope.group_runs.emplace_back(sample_count, group_description_index);
  }
}

// `stream_size` bounds the count: with a default size there is no table to bound it against.
inline void parseSaiz(std::span<const uint8_t> body, CryptoScope& scope,
                      size_t stream_size) {
  ByteReader r(body);
  r.skip(1); // version
  const uint32_t flags = r.u24be();

  if (flags & 0x000001u) {
    const auto type_bytes = r.bytes(4);
    if (type_bytes.size() != 4) return;
    if (encryptionSchemeOf(load_u32(type_bytes.data())) == OM_ENCRYPTION_NONE) return;
    r.skip(4); // aux_info_type_parameter
  }

  const uint32_t default_size = r.u8();
  const uint32_t sample_count = r.u32be();
  if (!r.ok()) return;

  scope.aux_default_size = default_size;
  scope.aux_sizes.clear();
  if (default_size == 0) {
    const uint32_t count = clampEntryCount(r, sample_count, 1);
    scope.aux_sizes.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
      scope.aux_sizes[i] = r.u8();
    }
    scope.aux_sample_count = count;
    return;
  }
  // The records are in the stream, so however many the box claims, there cannot be
  // more of them than the stream has room for.
  scope.aux_sample_count =
      static_cast<uint32_t>(std::min<uint64_t>(sample_count, stream_size / default_size));
}

// SampleAuxiliaryInformationOffsetsBox, the companion to the above.
inline void parseSaio(std::span<const uint8_t> body, CryptoScope& scope) {
  ByteReader r(body);
  const uint8_t version = r.u8();
  const uint32_t flags = r.u24be();

  if (flags & 0x000001u) {
    const auto type_bytes = r.bytes(4);
    if (type_bytes.size() != 4) return;
    if (encryptionSchemeOf(load_u32(type_bytes.data())) == OM_ENCRYPTION_NONE) return;
    r.skip(4); // aux_info_type_parameter
  }

  const size_t width = (version == 1) ? 8 : 4;
  const uint32_t count = clampEntryCount(r, r.u32be(), width);
  scope.aux_offsets.clear();
  scope.aux_offsets.reserve(count);
  for (uint32_t i = 0; i < count && r.ok(); ++i) {
    scope.aux_offsets.push_back((version == 1) ? r.u64be() : r.u32be());
  }
}

// The record states no width of its own, hence the key has to be known first.
inline auto readCencAuxRecord(ByteReader& r, const CencKey& key, bool has_subsamples,
                              CencSample& record,
                              std::vector<SubsampleEntry>& subsamples) -> bool {
  if (key.iv_size != 0) {
    const auto iv = r.bytes(key.iv_size);
    if (iv.size() != key.iv_size) return false;
    memcpy(record.iv, iv.data(), iv.size());
    record.iv_size = key.iv_size;
  } else {
    // A constant IV is stated once in the key and shared by every sample.
    memcpy(record.iv, key.constant_iv, key.constant_iv_size);
    record.iv_size = key.constant_iv_size;
  }
  record.is_protected = key.is_protected;

  if (!has_subsamples) return r.ok();

  const uint16_t count = r.u16be();
  if (!r.ok()) return false;

  record.subsample_first = static_cast<uint32_t>(subsamples.size());
  for (uint16_t i = 0; i < count; ++i) {
    const uint16_t clear = r.u16be();
    const uint32_t enciphered = r.u32be();
    if (!r.ok()) {
      // A half-read map describes the sample wrongly, which is worse for a decryptor
      // than no map at all.
      subsamples.resize(record.subsample_first);
      return false;
    }
    subsamples.push_back({clear, enciphered});
  }
  record.subsample_count = count;
  return true;
}

// Both record readers need this first, since the key states the IV width. A sample no run
// named falls back to the `tenc` default, always key 0.
struct SampleKeys {
  const std::vector<CencKey>& keys;
  const std::vector<uint32_t>& by_sample;

  auto indexOf(size_t sample) const -> uint32_t {
    return sample < by_sample.size() ? by_sample[sample] : 0u;
  }

  auto at(size_t sample) const -> const CencKey& {
    const uint32_t index = indexOf(sample);
    return keys[index < keys.size() ? index : 0u];
  }
};

// Keys repeat: a stream that rotates them names the same handful over and over.
inline auto internKey(TrackCrypto& crypto, const CencKey& key) -> uint32_t {
  for (size_t i = 0; i < crypto.keys.size(); ++i) {
    if (crypto.keys[i] == key) return static_cast<uint32_t>(i);
  }
  crypto.keys.push_back(key);
  return static_cast<uint32_t>(crypto.keys.size() - 1);
}

// A map stopping short leaves the rest clear, so it is made explicit; one that overruns
// describes some other sample and cannot be reframed against this one.
inline auto normalizeSubsampleMap(std::vector<SubsampleEntry>& subsamples,
                                  size_t size) -> bool {
  if (subsamples.empty()) return false; // whole-sample encryption, not a short map

  uint64_t total = 0;
  for (const SubsampleEntry& entry : subsamples) {
    total += static_cast<uint64_t>(entry.clear_bytes) + entry.protected_bytes;
  }
  if (total > size) return false;
  if (total < size) {
    subsamples.push_back({static_cast<uint32_t>(size - total), 0});
  }
  return true;
}

// Empty when not a clean tiling, as with end-to-end encryption whose length fields are
// ciphertext too: the signal that the sample must not be reframed.
inline auto lengthPrefixedNalStarts(std::span<const uint8_t> sample,
                                    uint8_t length_size) -> std::vector<uint32_t> {
  std::vector<uint32_t> starts;
  if (length_size == 0 || length_size > 4) return starts;

  size_t offset = 0;
  while (offset + length_size <= sample.size()) {
    uint64_t nal_size = 0;
    for (uint8_t i = 0; i < length_size; ++i) {
      nal_size = (nal_size << 8u) | sample[offset + i];
    }
    if (nal_size == 0 || offset + length_size + nal_size > sample.size()) return {};
    starts.push_back(static_cast<uint32_t>(offset));
    offset += length_size + static_cast<size_t>(nal_size);
  }
  if (offset != sample.size()) return {};
  return starts;
}

// From length-prefixed framing to Annex-B. Only ever adds clear bytes, so the map survives
// while every prefix is in a clear run; false says otherwise and leaves it untouched.
inline auto shiftSubsamplesForStartCodes(std::vector<SubsampleEntry>& subsamples,
                                         std::span<const uint32_t> nal_starts,
                                         uint8_t length_size,
                                         size_t prefix_size) -> bool {
  // Which subsample each length prefix falls in, walked once to check and once to
  // apply: half an adjustment leaves the map describing neither framing.
  std::vector<size_t> owners;
  owners.reserve(nal_starts.size());

  size_t index = 0;
  uint64_t base = 0; // first byte of subsamples[index], in the stored sample
  for (const uint32_t start : nal_starts) {
    while (index < subsamples.size() &&
           start >= base + subsamples[index].clear_bytes + subsamples[index].protected_bytes) {
      base += static_cast<uint64_t>(subsamples[index].clear_bytes) +
              subsamples[index].protected_bytes;
      ++index;
    }
    if (index >= subsamples.size()) return false;
    // The whole prefix has to be clear, since it is about to be overwritten: a
    // decryptor told to decipher it would work on bytes the packager never produced.
    if (start + length_size > base + subsamples[index].clear_bytes) return false;
    owners.push_back(index);
  }

  const uint32_t grown = START_CODE_SIZE - length_size;
  for (const size_t owner : owners) {
    subsamples[owner].clear_bytes += grown;
  }
  if (prefix_size != 0) {
    subsamples.front().clear_bytes += static_cast<uint32_t>(prefix_size);
  }
  return true;
}

namespace detail {

template<typename Entry, typename ValueFn>
struct RleIterator {
  const std::vector<Entry>& table;
  ValueFn value_fn; // Entry -> value
  size_t idx = 0;
  uint32_t remaining = 0;

  explicit RleIterator(const std::vector<Entry>& t, ValueFn fn)
      : table(t), value_fn(fn) {
    settle();
  }

  // How many of the next values are the same entry's; 0 past the end of the table.
  auto run() const -> uint32_t { return idx < table.size() ? remaining : 0; }

  // As `count` calls of next(), for a `count` of at most run().
  void skip(uint32_t count) {
    if (count == 0 || idx >= table.size()) return;
    remaining -= count;
    if (remaining == 0) ++idx;
    settle();
  }

  auto next() -> decltype(value_fn(table[0])) {
    using T = decltype(value_fn(table[0]));
    if (idx >= table.size()) return T {};
    const auto val = value_fn(table[idx]);
    // settle() only fills `remaining`, so without this one entry repeats for the whole track:
    // every composition offset became the first, and frames came out of the decoder scrambled.
    if (--remaining == 0) ++idx;
    settle();
    return val;
  }

  auto valid() const -> bool { return idx < table.size(); }

private:
  // Zero sample_count entries are legal and do appear; `--remaining` would wrap on one.
  void settle() {
    while (idx < table.size() && remaining == 0) {
      remaining = table[idx].sample_count;
      if (remaining == 0) ++idx;
    }
  }
};

} // namespace detail

// Checked here so seeking and readPacket's allocation can trust offsets and sizes rather
// than a 32-bit size field.
inline auto sampleFitsInStream(int64_t offset, uint32_t size, size_t stream_size) -> bool {
  return offset >= 0 && static_cast<uint64_t>(offset) + size <= stream_size;
}

// Linear PCM, where a "sample" is one audio frame of a few bytes and any run of them decodes alike.
inline auto isLinearPcm(OMCodecId codec) -> bool {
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

// The most PCM frames one table entry, and so one packet, holds: about an AAC frame's worth, so
// sound still interleaves with the picture and a seek lands close.
constexpr uint32_t PCM_FRAMES_PER_PACKET = 1024;

// Whether a track's samples go out in runs instead of one by one. A table entry per PCM frame
// took 48 bytes for each: a three hour recording with three sound tracks needed 79 GB to open.
inline auto packsPcmSamples(const BMFFTrack& track) -> bool {
  return isLinearPcm(track.track.format.codec_id) && !track.hasCrypto() &&
         track.constant_sample_count > 0 && track.ctts_entries.empty() &&
         track.sync_samples.empty();
}

inline void buildSampleTable(BMFFTrack& track, size_t stream_size) {
  if (track.sampleCount() == 0 ||
      track.chunk_offsets.empty() ||
      track.stsc_entries.empty() ||
      track.stts_entries.empty()) return;

  const size_t num_chunks = track.chunk_offsets.size();

  std::vector<uint32_t> samples_per_chunk_table(num_chunks);
  {
    const auto& entries = track.stsc_entries;
    for (size_t ei = 0; ei < entries.size(); ++ei) {
      // first_chunk is 1-based; 0 is out of range and would wrap on the way to
      // a 0-based index, so the entry is dropped rather than clamped.
      if (entries[ei].first_chunk == 0) continue;
      const uint32_t first = entries[ei].first_chunk - 1u;
      const uint32_t last = (ei + 1 < entries.size() && entries[ei + 1].first_chunk > 0)
                                ? entries[ei + 1].first_chunk - 1u
                                : static_cast<uint32_t>(num_chunks);
      const uint32_t spc = entries[ei].samples_per_chunk;
      for (uint32_t ci = first; ci < last && ci < num_chunks; ++ci) {
        samples_per_chunk_table[ci] = spc;
      }
    }
  }

  track.samples.clear();
  const size_t sample_count = track.sampleCount();

  if (packsPcmSamples(track)) {
    auto durations = detail::RleIterator(track.stts_entries,
                                         [](const STTSEntry& e) { return e.sample_delta; });
    const uint32_t size = track.constant_sample_size;
    // Keeps a run's byte size and duration within their 32 bits, whatever the file claims.
    const uint32_t max_run = std::max<uint32_t>(1, std::min(PCM_FRAMES_PER_PACKET, UINT32_MAX / size));
    size_t left = sample_count;
    int64_t dts = -track.start_dts;
    track.samples.reserve(std::min(sample_count, sample_count / max_run + num_chunks));

    for (size_t ci = 0; ci < num_chunks && left > 0; ++ci) {
      int64_t offset = track.chunk_offsets[ci];
      uint32_t in_chunk = static_cast<uint32_t>(std::min<size_t>(samples_per_chunk_table[ci], left));
      left -= in_chunk;
      while (in_chunk > 0) {
        uint32_t run = std::min(in_chunk, max_run);
        uint32_t delta = 0; // past the end of `stts`, as RleIterator::next() has it
        if (const uint32_t same = durations.run(); same > 0) {
          run = std::min(run, same);
          delta = track.stts_entries[durations.idx].sample_delta;
          if (delta > 0) run = std::min(run, std::max<uint32_t>(1, UINT32_MAX / delta));
          durations.skip(run);
        }
        // A file cut short keeps the whole frames it still has.
        uint32_t kept = 0;
        if (offset >= 0 && static_cast<uint64_t>(offset) < stream_size) {
          kept = static_cast<uint32_t>(
              std::min<uint64_t>(run, (stream_size - static_cast<uint64_t>(offset)) / size));
        }
        if (kept > 0) {
          track.samples.push_back({offset, kept * size, dts, dts, kept * delta, 0, true, -1});
        }
        offset += static_cast<int64_t>(run) * size;
        dts += static_cast<int64_t>(run) * delta;
        in_chunk -= run;
      }
    }
    return;
  }

  track.samples.reserve(sample_count);

  std::vector<bool> is_rap(sample_count);
  for (const auto& [first, count] : track.rap_ranges) {
    const uint64_t end = std::min<uint64_t>(first - 1 + count, is_rap.size());
    for (uint64_t i = first - 1; i < end; ++i) is_rap[i] = true;
  }

  auto stts_iter = detail::RleIterator(track.stts_entries,
                                       [](const STTSEntry& e) { return e.sample_delta; });
  auto ctts_iter = detail::RleIterator(track.ctts_entries,
                                       [](const CTTSEntry& e) { return e.sample_offset; });

  const bool has_ctts = !track.ctts_entries.empty();

  size_t sample_idx = 0;
  int64_t current_dts = 0;

  const bool crypto = track.hasCrypto();

  for (size_t ci = 0; ci < num_chunks; ++ci) {
    const uint32_t samples_in_chunk = samples_per_chunk_table[ci];
    if (samples_in_chunk == 0) continue;

    int64_t offset = track.chunk_offsets[ci];

    for (uint32_t s = 0;
         s < samples_in_chunk && sample_idx < sample_count;
         ++s) {
      const uint32_t duration = stts_iter.next();
      const int32_t cts_offset = has_ctts ? ctts_iter.next() : 0;

      const int64_t dts = current_dts - track.start_dts;
      const int64_t pts = dts + static_cast<int64_t>(cts_offset);

      const uint32_t sample_number = static_cast<uint32_t>(sample_idx + 1u);
      const bool is_key = track.sync_samples.empty() ||
                          std::binary_search(track.sync_samples.begin(),
                                             track.sync_samples.end(),
                                             sample_number) ||
                          is_rap[sample_idx];
      const uint32_t sz = track.sampleSize(sample_idx);
      if (sampleFitsInStream(offset, sz, stream_size)) {
        track.samples.push_back({offset, sz, pts, dts, duration, 0, is_key,
                                 crypto ? static_cast<int32_t>(sample_idx) : -1});
      }

      offset += sz;
      current_dts += duration;
      ++sample_idx;
    }
  }
}

// A Buffer so a packet needing no rewriting can share the segment instead of copying it.
// append() can move the bytes, so nothing shares them while that is possible (see readPacket).
class SegmentBuffer final : public Buffer {
  std::vector<uint8_t> storage_;

public:
  explicit SegmentBuffer(std::vector<uint8_t> data) : storage_(std::move(data)) {}

  void append(std::span<const uint8_t> more) {
    storage_.insert(storage_.end(), more.begin(), more.end());
  }

  auto bytes() -> std::span<uint8_t> override { return storage_; }
  auto view() const -> std::span<const uint8_t> { return storage_; }
};

class BMFFDemuxer final : public BaseDemuxer {
  struct FragmentContext {
    uint32_t track_id = 0;
    uint64_t base_data_offset = 0;
    uint32_t default_sample_duration = 0;
    uint32_t default_sample_size = 0;
    uint32_t default_sample_flags = 0;
    uint32_t sample_description_index = 0;
    int64_t decode_time = 0;
    bool has_decode_time = false;

    // Auxiliary records number samples from the fragment's start and may follow the `trun`s,
    // so they are matched up once the whole `traf` has been read.
    CryptoScope crypto;
    size_t first_sample = 0;
    uint32_t sample_count = 0;
  };

  SampleEntryKind current_entry_kind_ = SampleEntryKind::None;
  bool pcm_little_endian_ = false;
  bool in_udta_ = false;
  uint32_t current_entry_fmt_ = 0;
  std::vector<Chapter> chpl_chapters_; // Nero's, used when there is no chapter track
  bool in_ilst_ = false;
  bool in_meta_ = false;
  uint32_t movie_timescale_ = 0;

  // Parsing stops but decoded data stays offered: a file truncated mid-mdat usually has a
  // complete moov and plays fine.
  bool fatal_ = false;

  std::vector<BMFFTrack> bmff_tracks_;
  std::vector<TREXEntry> trex_entries_;
  size_t current_track_slot_ = NO_TRACK;
  std::vector<Sample> samples_;

  struct MetaItem {
    uint32_t id = 0;
    std::string name;
    std::string mime;
    uint64_t offset = 0;
    uint64_t length = 0;
  };

  std::vector<MetaItem> meta_items_;
  std::vector<Track> attachment_tracks_;

  // Accumulated, not replaced: a licence already held stays valid, and a new header means a
  // new licence to ask for.
  std::vector<std::vector<uint8_t>> pssh_boxes_;

  // The two indices differ as soon as a timecode or subtitle track is dropped.
  std::vector<size_t> public_to_slot_;

  // Seeking is a binary search over these, not a walk through every other track's samples.
  std::vector<std::vector<size_t>> keyframes_;

  size_t current_sample_index_ = 0;
  uint64_t current_moof_offset_ = 0;
  std::optional<FragmentContext> current_fragment_;

  // Tracks are published before any sample is known, a `tfhd` base offset is not trusted, and
  // the running decode time lives on the track.
  bool fragment_mode_ = false;

  // Shared because packets in flight point into it.
  std::shared_ptr<SegmentBuffer> segment_;

  // A `moof` names samples before the `mdat` holds them, so samples can go out one at a time
  // as it fills. These carry that walk from one piece to the next.
  bool segment_open_ = false;
  size_t scan_pos_ = 0; // the next top-level box header to look at
  // Waits for the next box's header, which says how far the segment reaches.
  std::optional<std::pair<size_t, size_t>> pending_moof_;
  size_t declared_end_ = 0; // how far the boxes seen so far say the segment runs

  // Which of `samples_` have been handed out; empty for a segment read whole. A packager may
  // put one track's data at the end of the `mdat` (ffmpeg does), so decode order would wait for
  // the whole segment: each track goes at its own pace instead.
  std::vector<bool> taken_;

  RandomRead random_;

  static constexpr size_t NO_TRACK = static_cast<size_t>(-1);
  // An auxiliary-information offset that addresses nothing in this stream.
  static constexpr size_t NOT_IN_STREAM = static_cast<size_t>(-1);

  // An index, since a nested or malformed `trak` can grow `bmff_tracks_` at any point.
  auto currentTrack() -> BMFFTrack* {
    return current_track_slot_ < bmff_tracks_.size() ? &bmff_tracks_[current_track_slot_]
                                                     : nullptr;
  }

  auto trackForPublicIndex(int32_t index) -> BMFFTrack* {
    if (index < 0 || static_cast<size_t>(index) >= public_to_slot_.size()) return nullptr;
    return &bmff_tracks_[public_to_slot_[index]];
  }

public:
  BMFFDemuxer() = default;

  // BaseDemuxer::close() does not know this state; a second open() would parse on top of it.
  void close() override {
    BaseDemuxer::close();
    bmff_tracks_.clear();
    trex_entries_.clear();
    public_to_slot_.clear();
    keyframes_.clear();
    samples_.clear();
    taken_.clear();
    meta_items_.clear();
    attachment_tracks_.clear();
    pssh_boxes_.clear();
    current_fragment_.reset();
    current_track_slot_ = NO_TRACK;
    current_entry_kind_ = SampleEntryKind::None;
    in_udta_ = false;
    in_ilst_ = false;
    in_meta_ = false;
    chpl_chapters_.clear();
    current_sample_index_ = 0;
    current_moof_offset_ = 0;
    segment_open_ = false;
    scan_pos_ = 0;
    pending_moof_.reset();
    declared_end_ = 0;
    movie_timescale_ = 0;
    pcm_little_endian_ = false;
    fatal_ = false;
    fragment_mode_ = false;
    // `random_` reads through both, so it goes first. Handed-out packets keep their segment share.
    random_ = RandomRead();
    segment_.reset();
    parsing_state_ = ParsingState::READING_HEADER;
  }

  auto open(std::unique_ptr<InputStream> input) -> OMError override {
    close();

    input_ = std::move(input);
    if (!input_ || !input_->isValid()) return OM_IO_INVALID_STREAM;
    if (!input_->canSeek()) return OM_IO_SEEK_REQUIRED;

    random_ = RandomRead(input_.get());
    const size_t stream_size = random_.size();

    parseBoxes(0, stream_size);

    for (auto& t : bmff_tracks_) {
      applyEditList(t, movie_timescale_);
      if (t.samples.empty()) {
        buildSampleTable(t, stream_size);
        // `saio` addresses the file and samples must exist to match, so this waits until here;
        // a fragmented file resolved each `traf` as it was read.
        applyCryptoScope(t, t.stbl_crypto, t.samples, /*entry_protected=*/true,
                         /*fragment_scope=*/false);
      }
    }

    for (auto& t : bmff_tracks_) detectVc3Profile(t);

    extractMetaItemAttachments(stream_size);
    extractChapters();
    publishTracks(/*require_samples=*/true);
    // `fatal_` alone is no verdict: a truncated file still yields every track it described.
    if (tracks_.empty()) {
      return fatal_ ? OM_FORMAT_CORRUPTED : OM_FORMAT_NO_STREAMS;
    }

    mergeSamplesByDecodeTime();
    if (samples_.empty() && attachment_tracks_.empty()) return OM_FORMAT_NO_STREAMS;

    buildKeyframeIndex();

    current_sample_index_ = 0;
    parsing_state_ = ParsingState::READY;
    return OM_SUCCESS;
  }

  auto readPacket() -> Result<Packet, OMError> override {
    if (parsing_state_ != ParsingState::READY)
      return Err(OM_COMMON_NOT_INITIALIZED);
    const size_t index = nextSampleIndex();
    if (index >= samples_.size()) return Err(OM_FORMAT_END_OF_FILE);

    const Sample& sample = samples_[index];
    BMFFTrack* bmff_track = trackForPublicIndex(sample.stream_index);
    if (!bmff_track) return Err(OM_FORMAT_STREAM_NOT_FOUND);

    if (sample.crypto >= 0) {
      auto packet = readProtectedPacket(sample, *bmff_track);
      if (packet) markRead(index);
      return packet;
    }

    const BitStreamFilter* bsf = bmff_track->bsf.get();
    const auto prefix = (bsf && sample.is_keyframe) ? bsf->keyframePrefix()
                                                    : std::span<const uint8_t> {};

    Packet pkt;

    // One allocation per segment instead of per packet, and no memcpy. Filtered payloads (H.264,
    // HEVC, VVC) cannot take this; audio is where it pays. Consumers must not write through
    // Packet::bytes. Skipped while a segment arrives: appending can move its bytes.
    if (!bsf && segment_ && !segment_open_ && sample.offset >= 0) {
      const size_t at = static_cast<size_t>(sample.offset);
      if (!random_.view(at, sample.size).empty()) {
        pkt.buffer = segment_;
        pkt.bytes = segment_->bytes().subspan(at, sample.size);
      }
    }

    // Read straight into the packet behind room for the keyframe prefix, and converted there.
    if (!pkt.buffer) {
      pkt.allocate(prefix.size() + sample.size);
      if (!random_.read(sample.offset, pkt.bytes.data() + prefix.size(), sample.size))
        return Err(OM_FORMAT_END_OF_FILE);

      if (bsf) {
        const auto payload = pkt.bytes.subspan(prefix.size());
        if (const auto filtered_size = bsf->filterInPlace(payload)) {
          pkt.bytes = pkt.bytes.first(prefix.size() + *filtered_size);
        } else if (!reframeOutOfPlace(pkt, *bsf, prefix.size())) {
          return Err(OM_FORMAT_INVALID_PACKET);
        }
      }

      if (!prefix.empty()) {
        memcpy(pkt.bytes.data(), prefix.data(), prefix.size());
      }
    }

    pkt.stream_index = sample.stream_index;
    pkt.pts = sample.pts;
    pkt.dts = sample.dts;
    pkt.pos = sample.offset;
    pkt.duration = sample.duration;
    pkt.is_keyframe = sample.is_keyframe;

    markRead(index);
    return Ok(std::move(pkt));
  }

  // The subsample map addresses the bytes as stored, so reframing must carry into it; where it
  // cannot, the payload goes out as stored. A map not describing its bytes is worse than no
  // reframing.
  auto readProtectedPacket(const Sample& sample, const BMFFTrack& track)
      -> Result<Packet, OMError> {
    const auto record_index = static_cast<size_t>(sample.crypto);
    if (record_index >= track.crypto.samples.size()) return Err(OM_FORMAT_INVALID_PACKET);
    if (sample.offset < 0) return Err(OM_FORMAT_INVALID_PACKET);

    const auto at = static_cast<size_t>(sample.offset);
    const std::span<const uint8_t> in_memory = random_.view(at, sample.size);

    std::vector<uint8_t> scratch;
    std::span<const uint8_t> stored = in_memory;
    if (stored.empty() && sample.size != 0) {
      scratch.resize(sample.size);
      if (!random_.read(at, scratch.data(), scratch.size())) return Err(OM_FORMAT_END_OF_FILE);
      stored = scratch;
    }

    auto encryption = std::make_shared<SampleEncryption>(
        buildSampleEncryption(track, track.crypto.samples[record_index]));

    const BitStreamFilter* bsf = track.bsf.get();
    const auto prefix = (bsf && sample.is_keyframe) ? bsf->keyframePrefix()
                                                    : std::span<const uint8_t> {};

    const bool exact = normalizeSubsampleMap(encryption->subsamples, stored.size());
    const auto nal_starts = exact ? lengthPrefixedNalStarts(stored, track.nal_length_size)
                                  : std::vector<uint32_t> {};
    const bool reframe =
        !nal_starts.empty() &&
        shiftSubsamplesForStartCodes(encryption->subsamples, nal_starts,
                                     track.nal_length_size, prefix.size());

    Packet pkt;
    if (!reframe) {
      // The only way a caller can tell it must decipher first and reframe after.
      encryption->nal_length_size = track.nal_length_size;
      // Nothing is rewritten, so the packet shares the segment's bytes as the
      // unprotected path does.
      if (segment_ && !in_memory.empty()) {
        pkt.buffer = segment_;
        pkt.bytes = segment_->bytes().subspan(at, sample.size);
      } else {
        pkt.allocate(stored.size());
        memcpy(pkt.bytes.data(), stored.data(), stored.size());
      }
    } else {
      const size_t grown = nal_starts.size() * (START_CODE_SIZE - track.nal_length_size);
      pkt.allocate(prefix.size() + stored.size() + grown);

      uint8_t* out = pkt.bytes.data();
      memcpy(out, prefix.data(), prefix.size());
      out += prefix.size();

      for (const uint32_t start : nal_starts) {
        size_t nal_size = 0;
        for (uint8_t i = 0; i < track.nal_length_size; ++i) {
          nal_size = (nal_size << 8u) | stored[start + i];
        }
        memcpy(out, AnnexBBitStreamFilter::START_CODE_LONG, START_CODE_SIZE);
        out += START_CODE_SIZE;
        memcpy(out, stored.data() + start + track.nal_length_size, nal_size);
        out += nal_size;
      }
      pkt.bytes = pkt.bytes.first(static_cast<size_t>(out - pkt.bytes.data()));
    }

    pkt.encryption = std::move(encryption);
    pkt.stream_index = sample.stream_index;
    pkt.pts = sample.pts;
    pkt.dts = sample.dts;
    pkt.pos = sample.offset;
    pkt.duration = sample.duration;
    pkt.is_keyframe = sample.is_keyframe;
    return Ok(std::move(pkt));
  }

  auto seek(int32_t stream_idx, int64_t timestamp, SeekMode mode) -> OMError override {
    if (parsing_state_ != ParsingState::READY || samples_.empty()) {
      return OM_COMMON_NOT_INITIALIZED;
    }
    if (timestamp < 0) {
      return OM_COMMON_INVALID_ARGUMENT;
    }
    if (stream_idx >= static_cast<int32_t>(tracks_.size())) {
      return OM_FORMAT_STREAM_NOT_FOUND;
    }

    // stream_idx < 0 asks in microseconds against the presentation timeline;
    // otherwise the timestamp is in that track's own time base.
    int64_t target_ns;
    if (stream_idx < 0) {
      target_ns = timestamp * INT64_C(1'000);
    } else {
      target_ns = toNanoseconds(timestamp, trackTimescale(stream_idx));
    }

    const size_t best = (mode == SeekMode::DONT_SYNC)
                            ? findSample(target_ns, stream_idx)
                            : findKeyframe(target_ns, stream_idx, mode);
    if (best >= samples_.size()) return OM_FORMAT_STREAM_NOT_FOUND;

    current_sample_index_ = best;
    return OM_SUCCESS;
  }

  // The initialization segment settles tracks for good; each media segment contributes a
  // sample index that lives only as long as it does.

  auto openInit(std::span<const uint8_t> init) -> OMError {
    close();
    if (init.empty()) return OM_COMMON_INVALID_ARGUMENT;

    fragment_mode_ = true;
    segment_ = std::make_shared<SegmentBuffer>(std::vector<uint8_t>(init.begin(), init.end()));
    random_ = RandomRead(segment_->view());

    parseBoxes(0, random_.size());
    for (auto& t : bmff_tracks_) {
      applyEditList(t, movie_timescale_);
    }
    publishTracks(/*require_samples=*/false);
    if (tracks_.empty()) {
      const OMError error = fatal_ ? OM_FORMAT_CORRUPTED : OM_FORMAT_NO_STREAMS;
      close();
      return error;
    }

    // Sample entries, extradata and edit lists have all been copied out by now, and
    // no sample addresses these bytes, so the header need not be kept.
    random_ = RandomRead();
    segment_.reset();

    parsing_state_ = ParsingState::READY;
    return OM_SUCCESS;
  }

  auto pushSegment(std::vector<uint8_t> bytes) -> OMError {
    if (!fragment_mode_ || parsing_state_ != ParsingState::READY) {
      return OM_COMMON_NOT_INITIALIZED;
    }
    if (bytes.empty()) return OM_COMMON_INVALID_ARGUMENT;

    dropSegment();
    segment_ = std::make_shared<SegmentBuffer>(std::move(bytes));
    random_ = RandomRead(segment_->view());
    fatal_ = false;

    parseBoxes(0, random_.size());
    stampAndMerge();
    buildKeyframeIndex();
    current_sample_index_ = 0;

    if (samples_.empty()) {
      // Corrupt, or addressed to a track not carried: its bytes serve nothing either way.
      const OMError error = fatal_ ? OM_FORMAT_CORRUPTED : OM_FORMAT_NO_STREAMS;
      dropSegment();
      return error;
    }
    return OM_SUCCESS;
  }

  auto beginSegment() -> OMError {
    if (!fragment_mode_ || parsing_state_ != ParsingState::READY) {
      return OM_COMMON_NOT_INITIALIZED;
    }
    dropSegment();
    segment_ = std::make_shared<SegmentBuffer>(std::vector<uint8_t>());
    random_ = RandomRead(segment_->view());
    segment_open_ = true;
    return OM_SUCCESS;
  }

  auto feedSegment(std::span<const uint8_t> bytes) -> OMError {
    if (!segment_open_) return OM_COMMON_NOT_INITIALIZED;
    if (!bytes.empty()) {
      segment_->append(bytes);
      random_ = RandomRead(segment_->view());
    }
    // Not reported: samples before the box are still good, and endSegment() answers for the rest.
    scanTopLevel(/*final=*/false);
    return OM_SUCCESS;
  }

  auto endSegment() -> OMError {
    if (!segment_open_) return OM_COMMON_NOT_INITIALIZED;
    scanTopLevel(/*final=*/true);
    if (pending_moof_) {
      // Nothing followed it, so the segment reaches exactly as far as it reaches.
      declared_end_ = random_.size();
      parsePendingMoof();
    }
    segment_open_ = false;
    declared_end_ = 0;

    // A download cut short, or a `moof` naming more than the `mdat` held. A sample handed out
    // was readable by definition, so only what is left can go.
    size_t write = 0;
    for (size_t i = 0; i < samples_.size(); ++i) {
      if (!taken_[i] && !sampleFitsInStream(samples_[i].offset, samples_[i].size,
                                            random_.size())) {
        continue;
      }
      samples_[write] = samples_[i];
      taken_[write] = taken_[i];
      ++write;
    }
    if (write != samples_.size()) {
      samples_.resize(write);
      taken_.resize(write);
      current_sample_index_ = 0;
      while (current_sample_index_ < taken_.size() && taken_[current_sample_index_]) {
        ++current_sample_index_;
      }
      buildKeyframeIndex();
    }

    if (samples_.empty()) {
      const OMError error = fatal_ ? OM_FORMAT_CORRUPTED : OM_FORMAT_NO_STREAMS;
      dropSegment();
      return error;
    }
    return OM_SUCCESS;
  }

  auto segmentOpen() const -> bool { return segment_open_; }

  auto needsSegment() const -> bool { return nextSampleIndex() >= samples_.size(); }

  auto nextDecodeTimeNs() const -> int64_t {
    const size_t index = nextSampleIndex();
    if (index >= samples_.size()) return INT64_MAX;
    const Sample& sample = samples_[index];
    return toNanoseconds(sample.dts, publicTimescale(sample.stream_index));
  }

  auto remainingDurationNs() const -> int64_t {
    const size_t index = nextSampleIndex();
    if (index >= samples_.size()) return 0;
    const Sample& next = samples_[index];
    // A figure the caller throttles downloading on must not count media still being downloaded.
    size_t last_index = samples_.size() - 1;
    while (last_index > index && !sampleAvailable(samples_[last_index])) --last_index;
    const Sample& last = samples_[last_index];
    // `samples_` is in decode order, so the last entry ends last.
    const int64_t end = toNanoseconds(last.dts + static_cast<int64_t>(last.duration),
                                      publicTimescale(last.stream_index));
    const int64_t start = toNanoseconds(next.dts, publicTimescale(next.stream_index));
    return end > start ? end - start : 0;
  }

  auto publicTimescale(int32_t public_index) const -> uint32_t {
    if (public_index < 0 || static_cast<size_t>(public_index) >= public_to_slot_.size()) {
      return movie_timescale_;
    }
    const uint32_t timescale = bmff_tracks_[public_to_slot_[public_index]].timescale;
    return timescale != 0 ? timescale : movie_timescale_;
  }

  void flushSegments() {
    dropSegment();
    // A seek lands wherever it lands, so a fragment arriving without a `tfdt`
    // after one cannot be continuing anything.
    for (BMFFTrack& track : bmff_tracks_) {
      track.next_fragment_dts = 0;
    }
  }

private:
  void dropSegment() {
    // Every track: a `trun` for one publishTracks() dropped still appends, and nothing else would
    // empty it, leaking a segment's worth of samples per segment.
    for (BMFFTrack& track : bmff_tracks_) {
      track.samples.clear();
      // Keys stay: they outlive the segment, while records index the samples that are going.
      track.crypto.samples.clear();
      track.crypto.subsamples.clear();
    }
    samples_.clear();
    taken_.clear();
    keyframes_.clear();
    current_sample_index_ = 0;
    current_fragment_.reset();
    current_moof_offset_ = 0;
    current_track_slot_ = NO_TRACK;

    segment_open_ = false;
    scan_pos_ = 0;
    pending_moof_.reset();
    declared_end_ = 0;

    random_ = RandomRead();
    segment_.reset();
  }

  // publishTracks ran when the tracks were settled, so fragment samples are still unstamped.
  void stampAndMerge() {
    for (const size_t slot : public_to_slot_) {
      BMFFTrack& track = bmff_tracks_[slot];
      for (Sample& sample : track.samples) {
        sample.stream_index = track.index;
      }
    }
    mergeSamplesByDecodeTime();
    if (segment_open_) taken_.resize(samples_.size(), false);
  }

  // While a segment arrives, a `moof` names samples in an `mdat` not here yet, so the bound
  // is how far the boxes so far declare it to run. endSegment() drops what never came.
  auto sampleBound() const -> size_t {
    return segment_open_ ? std::max(declared_end_, random_.size()) : random_.size();
  }

  // Whether this sample's bytes have got here, which in a segment read whole is
  // always.
  auto sampleAvailable(const Sample& sample) const -> bool {
    return !segment_open_ || sampleFitsInStream(sample.offset, sample.size, random_.size());
  }

  auto nextSampleIndex() const -> size_t {
    if (taken_.empty()) return current_sample_index_;

    size_t best = samples_.size();
    int64_t best_ns = INT64_MAX;
    for (size_t i = current_sample_index_; i < samples_.size(); ++i) {
      if (taken_[i] || !sampleAvailable(samples_[i])) continue;
      const int64_t ns = toNanoseconds(samples_[i].dts, publicTimescale(samples_[i].stream_index));
      if (ns < best_ns) {
        best_ns = ns;
        best = i;
      }
    }
    return best;
  }

  void markRead(size_t index) {
    if (taken_.empty()) {
      ++current_sample_index_;
      return;
    }
    taken_[index] = true;
    // Nothing below this has anything left in it, which is what keeps the scan
    // above from walking the whole segment over again for every packet.
    while (current_sample_index_ < taken_.size() && taken_[current_sample_index_]) {
      ++current_sample_index_;
    }
  }

  // A `moof` is parsed once the next box says how far the segment reaches, which bounds its
  // samples. An `mdat` needs only its header: its body is addressed by those offsets alone.
  void scanTopLevel(bool final) {
    while (!fatal_) {
      const size_t have = random_.size();
      if (scan_pos_ + 8 > have) return;

      uint8_t header[8];
      if (!random_.read(scan_pos_, header, 8)) return;
      const uint32_t raw_size = load_u32_be(header);
      const uint32_t type = load_u32(header + 4);

      size_t body_pos = scan_pos_ + 8;
      uint64_t body_size = 0;
      if (raw_size == 1) {
        if (scan_pos_ + 16 > have) return;
        uint8_t large[8];
        if (!random_.read(body_pos, large, 8)) return;
        const uint64_t full_size = load_u64_be(large);
        body_pos = scan_pos_ + 16;
        body_size = (full_size >= 16) ? full_size - 16u : 0u;
      } else if (raw_size == 0) {
        // To the end of the segment, which is a thing only the end of the segment
        // can say.
        if (!final) return;
        body_size = have - body_pos;
      } else if (raw_size < 8) {
        fatal_ = true;
        return;
      } else {
        body_size = raw_size - 8u;
      }
      const size_t box_end =
          body_pos + static_cast<size_t>(std::min<uint64_t>(body_size, SIZE_MAX - body_pos));

      // This box's header is what tells the `moof` in front of it where its samples
      // lie, which is all that was being waited for.
      if (pending_moof_) {
        declared_end_ = std::max(declared_end_, box_end);
        parsePendingMoof();
        if (fatal_) return;
      }

      if (type == ATOM('m', 'o', 'o', 'f')) {
        if (box_end > have) return;
        pending_moof_ = std::pair<size_t, size_t> {scan_pos_, box_end};
        scan_pos_ = box_end;
        continue;
      }
      if (type == ATOM('m', 'd', 'a', 't')) {
        declared_end_ = std::max(declared_end_, box_end);
        scan_pos_ = box_end;
        continue;
      }
      // `styp`, `sidx`, `emsg`, `pssh`: read from their bodies, so the whole box is
      // needed. None of them is large.
      if (box_end > have) return;
      parseBoxes(scan_pos_, box_end);
      scan_pos_ = box_end;
    }
  }

  void parsePendingMoof() {
    const auto [from, to] = *pending_moof_;
    pending_moof_.reset();

    const size_t before = samples_.size();
    parseBoxes(from, to);
    // A `traf` left open by a truncated box would otherwise take the next
    // fragment's boxes for its own.
    current_fragment_.reset();
    stampAndMerge();
    // Appended in decode order behind what is already there, so the position being
    // read stays where it was and only the keyframe positions have to be redone.
    if (samples_.size() != before) buildKeyframeIndex();
  }

  auto trackTimescale(int32_t public_index) -> uint32_t {
    const BMFFTrack* track = trackForPublicIndex(public_index);
    const uint32_t timescale = track ? track->timescale : 0;
    return timescale ? timescale : movie_timescale_;
  }

  auto sampleNs(const Sample& sample) -> int64_t {
    return toNanoseconds(sample.dts, trackTimescale(sample.stream_index));
  }

  // `after` keeps a sample exactly on the target counting as the preceding one.
  struct Pivots {
    size_t at_or_after = 0;
    size_t after = 0;
  };

  auto pivotsFor(int64_t target_ns) -> Pivots {
    const auto lo = std::lower_bound(
        samples_.begin(), samples_.end(), target_ns,
        [&](const Sample& sample, int64_t ns) { return sampleNs(sample) < ns; });
    const auto hi = std::upper_bound(
        lo, samples_.end(), target_ns,
        [&](int64_t ns, const Sample& sample) { return ns < sampleNs(sample); });
    return {static_cast<size_t>(lo - samples_.begin()),
            static_cast<size_t>(hi - samples_.begin())};
  }

  // A bounded walk, because the merged list interleaves the tracks.
  auto findSample(int64_t target_ns, int32_t stream_idx) -> size_t {
    const Pivots pivots = pivotsFor(target_ns);
    const auto belongs = [&](size_t i) {
      return stream_idx < 0 || samples_[i].stream_index == stream_idx;
    };

    size_t prev = samples_.size();
    for (size_t i = pivots.after; i-- > 0;) {
      if (belongs(i)) {
        prev = i;
        break;
      }
    }
    size_t next = samples_.size();
    for (size_t i = pivots.at_or_after; i < samples_.size(); ++i) {
      if (belongs(i)) {
        next = i;
        break;
      }
    }
    return pickNearest(prev, next, target_ns);
  }

  // Every sound sample is a sync sample and says nothing about where decoding may begin;
  // counting them left the picture broken until the next keyframe.
  auto constrainsSeek(size_t track) -> bool {
    const BMFFTrack* t = trackForPublicIndex(static_cast<int32_t>(track));
    return t != nullptr && t->track.format.type == OM_MEDIA_VIDEO;
  }

  auto hasConstrainedTrack() -> bool {
    for (size_t track = 0; track < keyframes_.size(); ++track) {
      if (!keyframes_[track].empty() && constrainsSeek(track)) return true;
    }
    return false;
  }

  auto findKeyframe(int64_t target_ns, int32_t stream_idx, SeekMode mode) -> size_t {
    const Pivots pivots = pivotsFor(target_ns);

    // Whole-file seeks must hold for every track in scope: the earliest candidate before the
    // target and the latest after, so none is entered part way through.
    size_t prev = samples_.size();
    size_t next = samples_.size();

    const bool whole_file = stream_idx < 0;
    // With no picture in the file there is nothing to stay in step with, and
    // every track is its own answer.
    const bool sync_on_picture = whole_file && hasConstrainedTrack();

    const size_t first_track = whole_file ? 0 : static_cast<size_t>(stream_idx);
    const size_t last_track = whole_file ? keyframes_.size() : first_track + 1;

    for (size_t track = first_track; track < last_track; ++track) {
      if (sync_on_picture && !constrainsSeek(track)) continue;
      const auto& positions = keyframes_[track];

      const auto before = std::lower_bound(positions.begin(), positions.end(), pivots.after);
      if (before != positions.begin()) {
        const size_t candidate = *(before - 1);
        const bool better = whole_file ? candidate < prev : candidate > prev;
        if (prev == samples_.size() || better) prev = candidate;
      }

      const auto at_or_after =
          std::lower_bound(positions.begin(), positions.end(), pivots.at_or_after);
      if (at_or_after != positions.end()) {
        const size_t candidate = *at_or_after;
        const bool better = whole_file ? candidate > next : candidate < next;
        if (next == samples_.size() || better) next = candidate;
      }
    }

    switch (mode) {
      case SeekMode::PREVIOUS_SYNC:
        // Falling back to `next` keeps a seek that lands before the first
        // keyframe from failing outright.
        return prev < samples_.size() ? prev : next;
      case SeekMode::NEXT_SYNC:
        return next < samples_.size() ? next : prev;
      case SeekMode::CLOSEST_SYNC:
      default:
        return pickNearest(prev, next, target_ns);
    }
  }

  auto pickNearest(size_t prev, size_t next, int64_t target_ns) -> size_t {
    if (prev >= samples_.size()) return next;
    if (next >= samples_.size()) return prev;
    const int64_t prev_delta = target_ns - sampleNs(samples_[prev]);
    const int64_t next_delta = sampleNs(samples_[next]) - target_ns;
    return prev_delta <= next_delta ? prev : next;
  }

  // Dropped tracks must drop their samples, or packets name a track the caller never saw. A
  // type with no codec is published, so it can be reported unsupported. `require_samples` tells
  // a file from an initialization segment, whose samples arrive later by definition.
  void publishTracks(bool require_samples) {
    public_to_slot_.clear();

    for (size_t slot = 0; slot < bmff_tracks_.size(); ++slot) {
      auto& t = bmff_tracks_[slot];

      if (t.track.format.type == OM_MEDIA_NONE || (require_samples && t.samples.empty())) {
        t.index = -1;
        t.samples.clear();
        t.samples.shrink_to_fit();
        continue;
      }

      t.index = static_cast<int32_t>(public_to_slot_.size());
      t.track.index = t.index;
      public_to_slot_.push_back(slot);

      if (t.samples.empty()) {
        // Initialization segment only: there are no samples to measure yet.
        t.track.duration = t.track_duration;
        tracks_.push_back(t.track);
        continue;
      }

      int64_t min_pts = INT64_MAX;
      int64_t max_pts_end = INT64_MIN;

      for (auto& sample : t.samples) {
        sample.stream_index = t.index;
        min_pts = std::min(min_pts, sample.pts);
        max_pts_end = std::max(max_pts_end, sample.pts + static_cast<int64_t>(sample.duration));
      }

      t.track.start_time = min_pts;
      t.track.duration = (max_pts_end > min_pts) ? (max_pts_end - min_pts) : t.track_duration;
      t.track.nb_frames = static_cast<int64_t>(t.samples.size());
      setEditListPadding(t, max_pts_end);
      tracks_.push_back(t.track);
    }

    for (auto& att : attachment_tracks_) {
      att.index = static_cast<int32_t>(tracks_.size());
      tracks_.push_back(att);
    }
  }

  // An audio track's edit list says where its sound proper starts and how long it lasts: the
  // start is applied to the timestamps already, which stamp the priming before zero, and the
  // samples left past the end are the encoder's padding. Only a single edit at normal speed is
  // read that way; anything else is an edit of the content rather than of the encoding.
  void setEditListPadding(BMFFTrack& t, int64_t max_pts_end) const {
    if (t.track.format.type != OM_MEDIA_AUDIO || t.elst_entries.size() != 1) return;
    const ELSTEntry& edit = t.elst_entries.front();
    if (edit.media_time < 0 || edit.media_rate != 1 || edit.segment_duration <= 0) return;
    const int64_t end = rescaleTime(edit.segment_duration, movie_timescale_, t.timescale);
    const uint32_t rate = t.track.format.audio.sample_rate;
    if (end <= 0 || max_pts_end <= end || rate == 0 || t.timescale == 0) return;
    const int64_t padding = rescaleTime(max_pts_end - end, t.timescale, rate);
    if (padding > 0 && padding <= INT32_MAX) t.track.metadata.setInt32(ENCODER_PADDING, static_cast<int32_t>(padding));
  }

  // By timestamp, not file offset: a file may store 1500 video samples before its first audio
  // one, and a player would get a minute and a half of video before any sound.
  void mergeSamplesByDecodeTime() {
    using Iter = std::vector<Sample>::iterator;
    struct Run {
      Iter cur, end;
      uint32_t timescale = 0;
    };

    std::vector<Run> runs;
    runs.reserve(public_to_slot_.size());
    size_t total_samples = 0;

    for (const size_t slot : public_to_slot_) {
      auto& t = bmff_tracks_[slot];
      // Normal in one DASH segment, whose other tracks live in other segments.
      if (t.samples.empty()) continue;
      total_samples += t.samples.size();
      runs.push_back({t.samples.begin(), t.samples.end(),
                      t.timescale ? t.timescale : movie_timescale_});
    }
    samples_.reserve(total_samples);

    while (!runs.empty()) {
      auto best = runs.begin();
      int64_t best_dts = toNanoseconds(best->cur->dts, best->timescale);
      for (auto it = runs.begin() + 1; it != runs.end(); ++it) {
        const int64_t dts = toNanoseconds(it->cur->dts, it->timescale);
        // Equal timestamps keep the file's own order, so a sample is never
        // read further ahead of its neighbours than it has to be.
        if (dts < best_dts || (dts == best_dts && it->cur->offset < best->cur->offset)) {
          best = it;
          best_dts = dts;
        }
      }
      samples_.push_back(*best->cur);
      if (++best->cur == best->end) runs.erase(best);
    }

    // Per-track copies would double the resident size. Reading segments this repeats, and
    // freeing what the next one asks for again is churn.
    for (const size_t slot : public_to_slot_) {
      bmff_tracks_[slot].samples.clear();
      if (!fragment_mode_) bmff_tracks_[slot].samples.shrink_to_fit();
    }
  }

  // For NAL length prefixes narrower than the 4-byte start codes replacing them.
  static auto reframeOutOfPlace(Packet& pkt, const BitStreamFilter& bsf,
                                size_t prefix_size) -> bool {
    const std::span<const uint8_t> payload = pkt.bytes.subspan(prefix_size);
    const auto filtered = bsf.filter(payload);
    if (filtered.bytes.empty()) return false;

    Packet reframed;
    reframed.allocate(prefix_size + filtered.bytes.size());
    memcpy(reframed.bytes.data() + prefix_size, filtered.bytes.data(), filtered.bytes.size());

    pkt.buffer = std::move(reframed.buffer);
    pkt.bytes = reframed.bytes;
    return true;
  }

  void buildKeyframeIndex() {
    keyframes_.assign(public_to_slot_.size(), {});
    for (size_t i = 0; i < samples_.size(); ++i) {
      const Sample& sample = samples_[i];
      if (!sample.is_keyframe) continue;
      const auto index = static_cast<size_t>(sample.stream_index);
      if (index < keyframes_.size()) keyframes_[index].push_back(i);
    }
  }

  enum class ParsingState { READING_HEADER,
                            READY };
  ParsingState parsing_state_ = ParsingState::READING_HEADER;

  // `storage` belongs to the caller so no two bodies share a scratch buffer. A short read is
  // fatal for parsing, but the caller keeps what it already decoded.
  auto readBoxBody(size_t pos, size_t n, std::vector<uint8_t>& storage)
      -> std::span<const uint8_t> {
    if (n > random_.size() || pos > random_.size() - n) {
      fatal_ = true;
      return {};
    }
    if (n == 0) return {};
    if (const std::span<const uint8_t> inside = random_.view(pos, n); !inside.empty()) {
      return inside;
    }
    storage.resize(n);
    if (!random_.read(pos, storage.data(), n)) {
      fatal_ = true;
      storage.clear();
      return {};
    }
    return storage;
  }

  void parseBoxes(size_t start, size_t end) {
    if (fatal_) return;

    size_t pos = start;

    while (!fatal_ && pos + 8 <= end) {
      uint8_t hdr[8];
      if (!random_.read(pos, hdr, 8)) {
        fatal_ = true;
        return;
      }

      const uint32_t raw_size = load_u32_be(hdr);
      const uint32_t type = load_u32(hdr + 4);
      size_t body_pos = pos + 8;
      uint64_t body_size = 0;

      if (raw_size == 1) {
        // 64-bit extended size follows immediately after the 4-byte type, so
        // the header is 16 bytes and has to fit inside the container too.
        if (pos + 16 > end) {
          fatal_ = true;
          return;
        }
        uint8_t large[8];
        if (!random_.read(body_pos, large, 8)) {
          fatal_ = true;
          return;
        }
        const uint64_t full_size = load_u64_be(large);
        body_pos = pos + 16;
        body_size = (full_size >= 16) ? full_size - 16u : 0u;
      } else if (raw_size == 0) {
        // Box extends to the end of the enclosing container.
        body_size = end - body_pos;
      } else if (raw_size < 8) {
        // Malformed: header claims size < minimum. Stop parsing this level.
        fatal_ = true;
        return;
      } else {
        body_size = raw_size - 8u;
      }

      // A box may not reach past its container, whatever its header claims.
      // body_pos <= end holds for every branch above, so this cannot wrap.
      const size_t available = end - body_pos;
      const size_t box_end = body_pos + static_cast<size_t>(
                                            std::min<uint64_t>(body_size, available));

      handleBox(type, pos, body_pos, box_end - body_pos);
      // Every branch leaves box_end >= pos + 8, so the walk always advances.
      pos = box_end;
    }
  }

  // Every `trak` is parsed before the first `moof`, so `bmff_tracks_` no longer
  // grows once fragments are being read and this pointer stays valid.
  auto findTrackById(uint32_t track_id) -> BMFFTrack* {
    const auto it = std::find_if(
        bmff_tracks_.begin(), bmff_tracks_.end(),
        [&](const BMFFTrack& track) { return static_cast<uint32_t>(track.track.id) == track_id; });
    return (it != bmff_tracks_.end()) ? &*it : nullptr;
  }

  auto findTrexByTrackId(uint32_t track_id) const -> const TREXEntry* {
    const auto it = std::find_if(
        trex_entries_.begin(), trex_entries_.end(),
        [&](const TREXEntry& entry) { return entry.track_id == track_id; });
    return (it != trex_entries_.end()) ? &*it : nullptr;
  }

  void parseTfhd(std::span<const uint8_t> body) {
    if (!current_fragment_ || body.size() < 8) return;

    ByteReader r(body);
    r.skip(1);
    const uint32_t flags = (static_cast<uint32_t>(r.u8()) << 16) |
                           (static_cast<uint32_t>(r.u8()) << 8) |
                           static_cast<uint32_t>(r.u8());

    auto& fragment = *current_fragment_;
    fragment.track_id = r.u32be();
    fragment.base_data_offset = current_moof_offset_;
    fragment.default_sample_duration = 0;
    fragment.default_sample_size = 0;
    fragment.default_sample_flags = 0;

    if (const auto* trex = findTrexByTrackId(fragment.track_id)) {
      fragment.default_sample_duration = trex->default_sample_duration;
      fragment.default_sample_size = trex->default_sample_size;
      fragment.default_sample_flags = trex->default_sample_flags;
      fragment.sample_description_index = trex->default_sample_description_index;
    }

    if (flags & 0x000001u) {
      const uint64_t declared = r.u64be();
      // In a lone segment this is an offset into the presentation it was cut from, addressing
      // nothing here; the `moof` is what every DASH packager means.
      if (!fragment_mode_ || declared < random_.size()) {
        fragment.base_data_offset = declared;
      }
    }
    if (flags & 0x000002u) {
      // A stream's clear lead points at an unprotected entry, the rest at `encv`/`enca`.
      fragment.sample_description_index = r.u32be();
    }
    if (flags & 0x000008u) {
      fragment.default_sample_duration = r.u32be();
    }
    if (flags & 0x000010u) {
      fragment.default_sample_size = r.u32be();
    }
    if (flags & 0x000020u) {
      fragment.default_sample_flags = r.u32be();
    }
  }

  void parseTfdt(std::span<const uint8_t> body) {
    if (!current_fragment_ || body.size() < 8) return;

    ByteReader r(body);
    const uint8_t version = r.u8();
    r.skip(3);

    current_fragment_->decode_time = (version == 1)
                                         ? static_cast<int64_t>(r.u64be())
                                         : static_cast<int64_t>(r.u32be());
    current_fragment_->has_decode_time = true;
  }

  void parseTrun(std::span<const uint8_t> body) {
    if (!current_fragment_ || body.size() < 8) return;

    BMFFTrack* track = findTrackById(current_fragment_->track_id);
    if (!track) return;

    ByteReader r(body);
    const uint8_t version = r.u8();
    const uint32_t flags = (static_cast<uint32_t>(r.u8()) << 16) |
                           (static_cast<uint32_t>(r.u8()) << 8) |
                           static_cast<uint32_t>(r.u8());
    const uint32_t sample_count = r.u32be();

    int32_t data_offset = 0;
    if (flags & 0x000001u) {
      data_offset = r.i32be();
    }

    uint32_t first_sample_flags = current_fragment_->default_sample_flags;
    if (flags & 0x000004u) {
      first_sample_flags = r.u32be();
    }

    int64_t sample_offset = static_cast<int64_t>(current_fragment_->base_data_offset) +
                            static_cast<int64_t>(data_offset);
    // Read a segment at a time, the previous fragment's samples are gone, so the track carries it.
    const int64_t continued_dts =
        !track->samples.empty()
            ? (track->samples.back().dts + static_cast<int64_t>(track->samples.back().duration))
            : (fragment_mode_ ? track->next_fragment_dts : 0);
    int64_t current_dts = current_fragment_->has_decode_time
                              ? (current_fragment_->decode_time - getEditListStartDts(*track, movie_timescale_))
                              : continued_dts;

    if (current_fragment_->sample_count == 0) {
      current_fragment_->first_sample = track->samples.size();
    }
    const bool crypto = track->hasCrypto();
    // PCM frames join the entry before them, as buildSampleTable() packs a whole file's. Only
    // within this `trun`: what came before may have been handed out already.
    const bool pack = !crypto && isLinearPcm(track->track.format.codec_id);
    const size_t run_begin = track->samples.size();
    uint32_t packed = 0; // frames in the last entry

    // Bounded by the box body, so a corrupt count cannot push millions of empty samples.
    const size_t stream_size = sampleBound();
    for (uint32_t i = 0; i < sample_count && r.ok(); ++i) {
      const uint32_t duration = (flags & 0x000100u)
                                    ? r.u32be()
                                    : current_fragment_->default_sample_duration;
      const uint32_t size = (flags & 0x000200u)
                                ? r.u32be()
                                : current_fragment_->default_sample_size;

      uint32_t sample_flags = current_fragment_->default_sample_flags;
      if (flags & 0x000400u) {
        sample_flags = r.u32be();
      } else if ((flags & 0x000004u) && i == 0) {
        sample_flags = first_sample_flags;
      }

      const int32_t cts_offset = (flags & 0x000800u)
                                     ? ((version == 1) ? r.i32be() : static_cast<int32_t>(r.u32be()))
                                     : 0;

      const bool is_keyframe = track->track.format.type != OM_MEDIA_VIDEO ||
                               (sample_flags & 0x00010000u) == 0;

      if (!r.ok()) break; // the fields above were read past the end of the box

      // Counted whether or not the sample is kept: the auxiliary records are
      // numbered by what the `trun`s describe, not by what fits in the stream.
      const auto number = static_cast<int32_t>(current_fragment_->sample_count);
      ++current_fragment_->sample_count;

      const bool fits = sampleFitsInStream(sample_offset, size, stream_size);
      Sample* last = pack && track->samples.size() > run_begin ? &track->samples.back() : nullptr;
      if (fits && last != nullptr && packed < PCM_FRAMES_PER_PACKET && cts_offset == 0 && last->pts == last->dts &&
          last->offset + static_cast<int64_t>(last->size) == sample_offset &&
          last->dts + static_cast<int64_t>(last->duration) == current_dts &&
          size <= UINT32_MAX - last->size && duration <= UINT32_MAX - last->duration) {
        last->size += size;
        last->duration += duration;
        ++packed;
      } else if (fits) {
        packed = 1;
        track->samples.push_back({
            sample_offset,
            size,
            current_dts + static_cast<int64_t>(cts_offset),
            current_dts,
            duration,
            0,
            is_keyframe,
            crypto ? number : -1,
        });
      }

      sample_offset += static_cast<int64_t>(size);
      current_dts += duration;
    }

    track->next_fragment_dts = current_dts;
  }

  // --- Common encryption ------------------------------------------------------

  // Null when neither is open: a box somewhere it has no meaning.
  auto cryptoScope() -> CryptoScope* {
    if (current_fragment_) return &current_fragment_->crypto;
    BMFFTrack* track = currentTrack();
    return track ? &track->stbl_crypto : nullptr;
  }

  // 'rap '/'sync' name random access points, 'seig' the key per run of samples.
  void parseSampleToGroup(std::span<const uint8_t> body) {
    if (body.size() < 8) return;
    const uint32_t grouping_type = load_u32(body.data() + 4);

    if (grouping_type == ATOM('s', 'e', 'i', 'g')) {
      if (CryptoScope* scope = cryptoScope()) parseSeigGroups(body, *scope);
      return;
    }
    // A traf's groups number its own samples; only stbl's map onto the sample
    // table that seeking is built from.
    if (current_fragment_) return;
    if (BMFFTrack* track = currentTrack()) parseSbgp(body, *track);
  }

  // Kept whole: the box is what EME calls "cenc" init data, and what a CDM is handed.
  void collectPssh(size_t box_start, size_t box_end) {
    constexpr size_t MAX_PSSH_SIZE = 64u * 1024;
    // Box header, version and flags, the system id, and a length.
    constexpr size_t MIN_PSSH_SIZE = 8 + 4 + 16 + 4;

    if (box_end <= box_start) return;
    const size_t length = box_end - box_start;
    if (length < MIN_PSSH_SIZE || length > MAX_PSSH_SIZE) return;

    std::vector<uint8_t> storage;
    const std::span<const uint8_t> box = readBoxBody(box_start, length, storage);
    if (fatal_ || box.size() != length) return;

    // Every segment repeats the same headers, and key rotation adds new ones, so the
    // collection grows but never twice over the same bytes.
    for (const auto& existing : pssh_boxes_) {
      if (existing.size() == box.size() &&
          std::equal(existing.begin(), existing.end(), box.begin())) {
        return;
      }
    }
    pssh_boxes_.emplace_back(box.begin(), box.end());
    publishPssh();
  }

  void publishPssh() {
    std::vector<uint8_t> all;
    std::vector<uint8_t> widevine;

    for (const auto& box : pssh_boxes_) {
      all.insert(all.end(), box.begin(), box.end());

      // A 64-bit size pushes everything past the box header along by eight bytes.
      const size_t header = (load_u32_be(box.data()) == 1) ? 16 : 8;
      if (box.size() < header + 4 + sizeof(WIDEVINE_SYSTEM_ID)) continue;
      if (std::equal(std::begin(WIDEVINE_SYSTEM_ID), std::end(WIDEVINE_SYSTEM_ID),
                     box.begin() + static_cast<ptrdiff_t>(header) + 4)) {
        widevine.insert(widevine.end(), box.begin(), box.end());
      }
    }

    metadata_.setBinary(ENCRYPTION_INIT_DATA, all);
    if (!widevine.empty()) metadata_.setBinary(ENCRYPTION_WIDEVINE_PSSH, widevine);
  }

  // Matches the `traf` just read to the protection boxes it carried, over whatever
  // samples its `trun`s appended.
  void applyFragmentEncryption() {
    if (!current_fragment_) return;
    BMFFTrack* track = findTrackById(current_fragment_->track_id);
    if (!track || !track->hasCrypto()) return;

    const size_t first = std::min(current_fragment_->first_sample, track->samples.size());
    applyCryptoScope(*track, current_fragment_->crypto,
                     std::span(track->samples).subspan(first),
                     track->entryIsProtected(current_fragment_->sample_description_index),
                     /*fragment_scope=*/true);
  }

  // On entry Sample::crypto holds a number within the scope; on exit a record index or -1.
  // Deferred because the boxes arrive in any order, in a `traf` after the `trun`s.
  void applyCryptoScope(BMFFTrack& track, const CryptoScope& scope,
                        std::span<Sample> samples, bool entry_protected,
                        bool fragment_scope) {
    const auto clearAll = [&] {
      for (Sample& sample : samples) sample.crypto = -1;
    };

    if (!track.hasCrypto() || !entry_protected) {
      clearAll();
      return;
    }

    // By value: interning a 'seig' key may reallocate the list this came out of.
    const CencKey fallback = track.crypto.keys.front();

    // 8.9.2.3: above 0x10000 a description in the `traf`, else in `stbl`; 0 leaves `tenc`.
    const auto& track_groups = track.stbl_crypto.group_keys;
    const auto resolveGroup = [&](uint32_t group) -> const CencKey* {
      if (group == 0) return &fallback;
      if (group > FRAGMENT_GROUP_BASE) {
        const size_t index = group - FRAGMENT_GROUP_BASE - 1u;
        return (fragment_scope && index < scope.group_keys.size()) ? &scope.group_keys[index]
                                                                   : nullptr;
      }
      const auto& list = fragment_scope ? track_groups : scope.group_keys;
      const size_t index = group - 1u;
      return index < list.size() ? &list[index] : nullptr;
    };

    // Bounded by how many records the scope could describe: a run's count is straight from the
    // file, a `senc` record is at least two bytes, and `saiz` cannot exceed the stream.
    const size_t limit = std::max(
        samples.size(), scope.senc.empty()
                            ? std::min<size_t>(scope.aux_sample_count, random_.size())
                            : scope.senc.size() / 2u);

    std::vector<uint32_t> sample_keys;
    for (const auto& [count, group] : scope.group_runs) {
      if (sample_keys.size() >= limit) break;
      const CencKey* key = resolveGroup(group);
      // A run naming a description that is not there leaves the `tenc` default, the
      // only other thing it could mean.
      const uint32_t index = key ? internKey(track.crypto, *key) : 0u;
      sample_keys.insert(sample_keys.end(), std::min<size_t>(count, limit - sample_keys.size()),
                         index);
    }
    const SampleKeys keys {track.crypto.keys, sample_keys};

    std::vector<CencSample> records;
    std::vector<SubsampleEntry> subsamples;
    if (!scope.senc.empty()) {
      readSenc(scope, keys, records, subsamples);
    } else if (scope.hasAuxInfo()) {
      readAuxInfo(scope, keys, records, subsamples);
    }

    if (records.empty()) {
      // End-to-end with the key's constant IV, how `cbcs` audio is usually packaged. With no IV a
      // decryptor could do nothing, so they go out as the clear samples they look like.
      CencSample whole;
      memcpy(whole.iv, fallback.constant_iv, fallback.constant_iv_size);
      whole.iv_size = fallback.constant_iv_size;
      whole.is_protected = fallback.is_protected && whole.iv_size != 0;
      if (!whole.is_protected) {
        clearAll();
        return;
      }
      const auto index = static_cast<int32_t>(track.crypto.samples.size());
      track.crypto.samples.push_back(whole);
      for (Sample& sample : samples) {
        if (sample.crypto >= 0) sample.crypto = index;
      }
      return;
    }

    const auto first_record = static_cast<uint32_t>(track.crypto.samples.size());
    const auto first_subsample = static_cast<uint32_t>(track.crypto.subsamples.size());
    track.crypto.subsamples.insert(track.crypto.subsamples.end(), subsamples.begin(),
                                   subsamples.end());
    for (CencSample& record : records) {
      record.subsample_first += first_subsample;
    }
    track.crypto.samples.insert(track.crypto.samples.end(), records.begin(), records.end());

    for (Sample& sample : samples) {
      const auto number = static_cast<size_t>(sample.crypto);
      const bool described = sample.crypto >= 0 && number < records.size() &&
                             track.crypto.samples[first_record + number].is_protected;
      sample.crypto = described ? static_cast<int32_t>(first_record + number) : -1;
    }
  }

  // SampleEncryptionBox, ISO/IEC 23001-7 7.2: an initialization vector per sample
  // and, when the flags say so, each sample's clear/protected split.
  static void readSenc(const CryptoScope& scope, const SampleKeys& keys,
                       std::vector<CencSample>& records,
                       std::vector<SubsampleEntry>& subsamples) {
    ByteReader r(scope.senc);
    r.skip(1); // version
    const uint32_t flags = r.u24be();
    const uint32_t sample_count = r.u32be();
    const bool has_subsamples = (flags & SENC_SUBSAMPLES) != 0;

    // A record is at least an initialization vector or a subsample count, so the box
    // body caps how many the count can describe.
    const uint32_t count = clampEntryCount(r, sample_count, 2);
    records.reserve(count);

    for (uint32_t i = 0; i < count; ++i) {
      CencSample record;
      record.key_index = keys.indexOf(i);
      if (!readCencAuxRecord(r, keys.at(i), has_subsamples, record, subsamples)) break;
      records.push_back(record);
    }
  }

  // The length also says whether a record has a subsample map: one no longer than the IV
  // cannot, and an empty one marks a clear sample.
  void readAuxInfo(const CryptoScope& scope, const SampleKeys& keys,
                   std::vector<CencSample>& records,
                   std::vector<SubsampleEntry>& subsamples) {
    const auto sizeOf = [&](uint32_t sample) -> uint32_t {
      if (scope.aux_default_size != 0) return scope.aux_default_size;
      return sample < scope.aux_sizes.size() ? scope.aux_sizes[sample] : 0u;
    };

    // Multiplied rather than summed where a default size stands: the count is
    // bounded by the stream, not by a table, so the loop would have to run it out.
    const uint64_t total =
        scope.aux_default_size != 0
            ? static_cast<uint64_t>(scope.aux_sample_count) * scope.aux_default_size
            : std::accumulate(scope.aux_sizes.begin(), scope.aux_sizes.end(), uint64_t {0});
    if (total == 0 || total > random_.size()) return;

    const size_t at = auxInfoOffset(scope.aux_offsets.front(), static_cast<size_t>(total));
    if (at == NOT_IN_STREAM) return;

    std::vector<uint8_t> storage;
    const std::span<const uint8_t> aux = readBoxBody(at, static_cast<size_t>(total), storage);
    if (fatal_ || aux.empty()) return;

    ByteReader r(aux);
    records.reserve(scope.aux_sample_count);
    for (uint32_t i = 0; i < scope.aux_sample_count; ++i) {
      const uint32_t size = sizeOf(i);
      CencSample record;
      record.key_index = keys.indexOf(i);

      const CencKey& key = keys.at(i);
      // Bounded to its own length, so a malformed record cannot read into the next.
      ByteReader entry = r.sub(size);
      if (size == 0) {
        record.is_protected = false;
      } else if (!readCencAuxRecord(entry, key, size > key.iv_size, record, subsamples)) {
        break;
      }
      records.push_back(record);
    }
  }

  // A file offset addresses nothing in a lone segment, so the `moof` is the fallback. One
  // offset suffices: records are stored back to back in everything writing more than one.
  auto auxInfoOffset(uint64_t offset, size_t length) const -> size_t {
    const size_t stream_size = random_.size();
    if (offset <= stream_size && length <= stream_size - offset) {
      return static_cast<size_t>(offset);
    }
    const uint64_t from_moof = current_moof_offset_ + offset;
    if (from_moof <= stream_size && length <= stream_size - from_moof) {
      return static_cast<size_t>(from_moof);
    }
    return NOT_IN_STREAM;
  }

  // The public form of one sample's protection, built only for the packets read --
  // the sample table keeps the flat form above.
  static auto buildSampleEncryption(const BMFFTrack& track,
                                    const CencSample& record) -> SampleEncryption {
    const auto& keys = track.crypto.keys;
    const CencKey& key = keys[record.key_index < keys.size() ? record.key_index : 0];

    SampleEncryption out;
    out.scheme = track.crypto.scheme;
    memcpy(out.key_id, key.key_id, sizeof(out.key_id));
    memcpy(out.iv, record.iv, sizeof(out.iv));
    out.iv_size = record.iv_size;
    out.crypt_byte_block = key.crypt_byte_block;
    out.skip_byte_block = key.skip_byte_block;

    const auto& all = track.crypto.subsamples;
    const size_t first = record.subsample_first;
    if (record.subsample_count != 0 && first <= all.size() &&
        record.subsample_count <= all.size() - first) {
      out.subsamples.assign(all.begin() + static_cast<ptrdiff_t>(first),
                            all.begin() + static_cast<ptrdiff_t>(first + record.subsample_count));
    }
    return out;
  }

  void handleBox(uint32_t type, size_t box_start, size_t pos, uint64_t size) {
    if (fatal_) return;

    // Inside `ilst` a box type names a tag rather than a structure, so none of
    // the dispatch below applies.
    if (in_ilst_) {
      parseMetadataItem(type, pos, size);
      return;
    }

    // QuickTime writes the same tags straight into `udta`, without the `meta`
    // and `ilst` wrapping, and with a different payload shape.
    if (in_udta_) {
      if (const Key* key = textMetadataKey(type)) {
        parseQuickTimeUdtaText(*key, pos, size);
        return;
      }
    }

    switch (type) {
      case ATOM('m', 'v', 'e', 'x'):
        parseBoxes(pos, pos + size);
        return;
      case ATOM('m', 'o', 'o', 'f'): {
        const uint64_t saved_moof_offset = current_moof_offset_;
        current_moof_offset_ = box_start;
        parseBoxes(pos, pos + size);
        current_moof_offset_ = saved_moof_offset;
        return;
      }
      case ATOM('t', 'r', 'a', 'f'): {
        const auto saved_fragment = current_fragment_;
        current_fragment_.emplace();
        current_fragment_->base_data_offset = current_moof_offset_;
        parseBoxes(pos, pos + size);
        applyFragmentEncryption();
        current_fragment_ = saved_fragment;
        return;
      }
      case ATOM('t', 'r', 'a', 'k'): {
        const size_t saved_slot = current_track_slot_;
        current_track_slot_ = bmff_tracks_.size();
        bmff_tracks_.emplace_back();
        parseBoxes(pos, pos + size);
        current_track_slot_ = saved_slot;
        return;
      }
      case ATOM('t', 'r', 'e', 'f'):
        parseBoxes(pos, pos + size);
        return;
      case ATOM('u', 'd', 't', 'a'): {
        const bool saved = in_udta_;
        in_udta_ = true;
        parseBoxes(pos, pos + size);
        in_udta_ = saved;
        return;
      }
      case ATOM('i', 'l', 's', 't'): {
        const bool saved = in_ilst_;
        in_ilst_ = true;
        parseBoxes(pos, pos + size);
        in_ilst_ = saved;
        return;
      }
      case ATOM('m', 'e', 't', 'a'): {
        // ISO's `meta` is a FullBox, QuickTime's is not: a plausible box type right at the start
        // means there was no FullBox header to skip.
        size_t children = pos + 4;
        uint8_t head[8];
        if (size >= 8 && random_.read(pos, head, 8) &&
            load_u32(head + 4) == ATOM('h', 'd', 'l', 'r')) {
          children = pos;
        }
        const bool saved = in_meta_;
        in_meta_ = true;
        parseBoxes(children, pos + size);
        in_meta_ = saved;
        return;
      }
      default:
        break;
    }

    if (isContainerBox(type)) {
      parseBoxes(pos, pos + size);
      return;
    }
    if (isIgnoredBox(type)) return;

    // Media data is addressed by absolute offset out of the sample tables;
    // there is nothing to parse and nothing to remember about the box itself.
    if (type == ATOM('m', 'd', 'a', 't')) return;

    // Handed to a DRM system whole, box header and all, so it is taken as it stands
    // rather than by its body.
    if (type == ATOM('p', 's', 's', 'h')) {
      collectPssh(box_start, pos + static_cast<size_t>(size));
      return;
    }

    // --- Leaf boxes: take the payload, then dispatch ---
    std::vector<uint8_t> body_storage;
    const std::span<const uint8_t> body = readBoxBody(pos, size, body_storage);
    if (fatal_) return;

    if (type == ATOM('m', 'v', 'h', 'd')) {
      parseMvhd(body, movie_timescale_, metadata_);
      return;
    }

    if (type == ATOM('t', 'r', 'e', 'x')) {
      parseTrex(body, trex_entries_);
      return;
    }

    if (type == ATOM('t', 'f', 'h', 'd')) {
      parseTfhd(body);
      return;
    }

    if (type == ATOM('t', 'f', 'd', 't')) {
      parseTfdt(body);
      return;
    }

    if (type == ATOM('t', 'r', 'u', 'n')) {
      parseTrun(body);
      return;
    }

    // Before the per-track dispatch: no `trak` is open while a `traf` is being read.
    if (type == ATOM('s', 'e', 'n', 'c') || type == ATOM('s', 'a', 'i', 'z') ||
        type == ATOM('s', 'a', 'i', 'o') || type == ATOM('s', 'g', 'p', 'd')) {
      if (CryptoScope* scope = cryptoScope()) {
        switch (type) {
          // Read later, against the keys this same scope may still redefine.
          case ATOM('s', 'e', 'n', 'c'): scope->senc.assign(body.begin(), body.end()); break;
          case ATOM('s', 'a', 'i', 'z'): parseSaiz(body, *scope, random_.size()); break;
          case ATOM('s', 'a', 'i', 'o'): parseSaio(body, *scope); break;
          default: parseSgpd(body, *scope); break;
        }
      }
      return;
    }

    if (type == ATOM('s', 'b', 'g', 'p')) {
      parseSampleToGroup(body);
      return;
    }

    if (type == ATOM('i', 'i', 'n', 'f')) {
      parseIinf(body);
      return;
    }

    if (type == ATOM('i', 'l', 'o', 'c')) {
      parseIloc(body);
      return;
    }

    if (type == ATOM('c', 'h', 'p', 'l') && in_udta_ && !currentTrack()) {
      parseChpl(body);
      return;
    }

    BMFFTrack* current = currentTrack();
    if (!current) return;
    auto& track = *current;

    if (in_udta_ && !in_meta_) {
      switch (type) {
        // A track's name, as plain text to the end of the box.
        case ATOM('n', 'a', 'm', 'e'): {
          std::string name(reinterpret_cast<const char*>(body.data()), body.size());
          while (!name.empty() && name.back() == '\0') name.pop_back();
          if (!name.empty() && !track.track.metadata.contains(TITLE)) track.track.metadata.setString(TITLE, name);
          return;
        }
        // Roles in the DASH scheme: what the track is for.
        case ATOM('k', 'i', 'n', 'd'): {
          if (body.size() < 5) return;
          const std::string_view text(reinterpret_cast<const char*>(body.data()) + 4, body.size() - 4);
          const size_t nul = text.find('\0');
          if (nul == std::string_view::npos || text.substr(0, nul) != "urn:mpeg:dash:role:2011") return;
          std::string_view value = text.substr(nul + 1);
          value = value.substr(0, value.find('\0'));
          if (value == "commentary") track.track.disposition |= OM_DISPOSITION_COMMENT;
          else if (value == "caption") track.track.disposition |= OM_DISPOSITION_CAPTIONS;
          else if (value == "description") track.track.disposition |= OM_DISPOSITION_DESCRIPTIONS;
          else if (value == "dub") track.track.disposition |= OM_DISPOSITION_DUB;
          else if (value == "forced-subtitle") track.track.disposition |= OM_DISPOSITION_FORCED;
          else if (value == "main") track.track.disposition |= OM_DISPOSITION_ORIGINAL;
          return;
        }
        default: break;
      }
    }

    switch (type) {
      // Track structure
      case ATOM('t', 'k', 'h', 'd'): parseTkhd(body, track); break;
      case ATOM('m', 'd', 'h', 'd'): parseMdhd(body, track); break;
      // A `meta` box's `hdlr` (`mdir`, `ID32`, ...) describes the metadata, not the track.
      case ATOM('h', 'd', 'l', 'r'):
        if (!in_meta_) parseHdlr(body, track);
        break;
      case ATOM('e', 'l', 's', 't'): parseElst(body, track); break;

      // Sample table
      case ATOM('s', 't', 's', 'z'): parseStsz(body, track, random_.size()); break;
      case ATOM('s', 't', 'z', '2'): parseStz2(body, track); break;
      case ATOM('s', 't', 'c', 'o'): parseStco(body, track); break;
      case ATOM('c', 'o', '6', '4'): parseCo64(body, track); break;
      case ATOM('s', 't', 's', 'c'): parseStsc(body, track); break;
      case ATOM('s', 't', 't', 's'): parseStts(body, track); break;
      case ATOM('c', 't', 't', 's'): parseCtts(body, track); break;
      case ATOM('s', 't', 's', 's'): parseStss(body, track); break;

      // Video metadata
      case ATOM('b', 't', 'r', 't'): parseBtrt(body, track); break;
      case ATOM('c', 'o', 'l', 'r'): parseColr(body, track); break;
      case ATOM('p', 'a', 's', 'p'): parsePasp(body, track); break;
      case ATOM('f', 'i', 'e', 'l'): parseFiel(body, track); break;
      case ATOM('c', 'l', 'a', 'p'): parseClap(body, track); break;
      case ATOM('m', 'd', 'c', 'v'): parseMdcv(body, track); break;
      case ATOM('C', 'L', 'L', 'I'):
      case ATOM('c', 'l', 'l', 'i'): parseClli(body, track); break;

      // Codec configuration boxes
      case ATOM('a', 'v', 'c', 'C'): parseAvcc(body, track); break;
      case ATOM('h', 'v', 'c', 'C'): parseHvcc(body, track); break;
      case ATOM('d', 'v', 'c', 'C'):
      case ATOM('d', 'v', 'v', 'C'):
        parseDolbyVisionConfiguration(body, track);
        break;
      case ATOM('V', 'v', 'c', 'C'):
      case ATOM('v', 'v', 'c', 'C'): parseVvcc(body, track); break;
      case ATOM('e', 'v', 'c', 'C'): parseEvcc(body, track); break;
      case ATOM('v', 'p', 'c', 'C'): parseVpcc(body, track); break;
      case ATOM('a', 'v', '1', 'C'): parseAv1c(body, track); break;
      case ATOM('d', 'O', 'p', 's'): parseDops(body, track); break;
      case ATOM('d', 'a', 'c', '3'): parseDac3(body, track); break;
      case ATOM('d', 'e', 'c', '3'): parseDec3(body, track); break;
      case ATOM('d', 'm', 'l', 'p'): parseDmlp(body, track); break;
      case ATOM('d', 'd', 't', 's'): parseDdts(body, track); break;

      case ATOM('e', 's', 'd', 's'):
        if (current_entry_kind_ == SampleEntryKind::Mp4aAudio ||
            current_entry_kind_ == SampleEntryKind::Mpeg4Video) {
          parseEsds(body, track, isAudioEntry(current_entry_kind_));
        }
        break;
      case ATOM('a', 'l', 'a', 'c'):
        if (current_entry_kind_ == SampleEntryKind::AlacAudio) {
          parseAlacSpecific(body, track);
        }
        break;
      // Endianness override for QuickTime PCM, inside the `wave` box.
      case ATOM('e', 'n', 'd', 'a'):
        if (current_entry_kind_ == SampleEntryKind::Pcm && body.size() >= 2) {
          pcm_little_endian_ = load_u16_be(body.data()) != 0;
        }
        break;

      case ATOM('d', 'f', 'L', 'a'): parseDfla(body, track); break;

      // ISO 23003-5 PCM: the layout in the configuration rather than the four-CC.
      case ATOM('p', 'c', 'm', 'C'):
        if (body.size() >= 6 && (current_entry_fmt_ == ATOM('i', 'p', 'c', 'm') || current_entry_fmt_ == ATOM('f', 'p', 'c', 'm'))) {
          const bool little = (body[4] & 1) != 0;
          const uint8_t bits = body[5];
          OMCodecId codec = OM_CODEC_NONE;
          if (current_entry_fmt_ == ATOM('f', 'p', 'c', 'm')) {
            if (little && bits == 32) codec = OM_CODEC_PCM_F32LE;
            else if (little && bits == 64) codec = OM_CODEC_PCM_F64LE;
          } else if (bits == 16) {
            codec = little ? OM_CODEC_PCM_S16LE : OM_CODEC_PCM_S16BE;
          } else if (bits == 24) {
            codec = little ? OM_CODEC_PCM_S24LE : OM_CODEC_PCM_S24BE;
          } else if (bits == 32) {
            codec = little ? OM_CODEC_PCM_S32LE : OM_CODEC_PCM_S32BE;
          }
          track.track.format.codec_id = codec;
          track.track.format.audio.bit_depth = bits;
        }
        break;

      // The QuickTime chapter track this one shows chapters from.
      case ATOM('c', 'h', 'a', 'p'):
        for (size_t at = 0; at + 4 <= body.size(); at += 4) track.chapter_refs.push_back(load_u32_be(body.data() + at));
        break;

      // Decrypting is the caller's; this demuxer owes it the scheme, key id, IVs and ranges.
      case ATOM('s', 'c', 'h', 'm'):
        if (body.size() >= 8) {
          track.track.metadata.setBool(ENCRYPTED, true);
          track.crypto.scheme = encryptionSchemeOf(load_u32(body.data() + 4));
          char scheme[5] = {static_cast<char>(body[4]), static_cast<char>(body[5]),
                            static_cast<char>(body[6]), static_cast<char>(body[7]), 0};
          track.track.metadata.setString(ENCRYPTION_SCHEME, std::string_view(scheme));
        }
        break;
      case ATOM('t', 'e', 'n', 'c'): parseTenc(body, track); break;
      // Without it a `encv`/`enca` entry says nothing about what is inside.
      case ATOM('f', 'r', 'm', 'a'):
        if (body.size() >= 4) {
          track.track.metadata.setBool(ENCRYPTED, true);
        }
        break;

      case ATOM('s', 't', 's', 'd'):
        parseStsd(pos, size);
        break;

      default:
        break; // Unknown leaf box - silently skip.
    }
  }

  // Only the first usable entry: choosing per sample needs stsc's description index, which
  // nothing downstream can express yet.
  void parseStsd(size_t pos, uint64_t size) {
    if (fatal_) return;

    BMFFTrack* current = currentTrack();
    if (!current) return;
    auto& st = current->track;

    const uint32_t timescale = current->timescale ? current->timescale : movie_timescale_;
    // A zero denominator would propagate into every timestamp conversion the
    // caller performs, so an unusable timescale is reported as 1/1.
    st.time_base = {1, timescale ? static_cast<int>(timescale) : 1};

    if (size < 8) return;
    const size_t stsd_end = pos + static_cast<size_t>(size);

    // Skip FullBox header (version + flags = 4 bytes), then read entry count.
    uint8_t count_buf[4];
    if (!random_.read(pos + 4, count_buf, 4)) {
      fatal_ = true;
      return;
    }
    // Each entry is at least an 8-byte box header, so the box body caps how
    // many of them the count can plausibly describe.
    const uint32_t count = static_cast<uint32_t>(
        std::min<uint64_t>(load_u32_be(count_buf), (size - 8) / 8));

    size_t entry_pos = pos + 8;
    bool described = false;
    for (uint32_t i = 0; i < count && !fatal_; ++i) {
      if (entry_pos + 8 > stsd_end) return;

      uint8_t entry_hdr[8];
      if (!random_.read(entry_pos, entry_hdr, 8)) {
        fatal_ = true;
        return;
      }

      const uint32_t entry_size = load_u32_be(entry_hdr);
      const uint32_t fmt = load_u32(entry_hdr + 4);

      // An entry claiming less than its own header, or more than the box it
      // sits in, leaves no way to find the next one.
      if (entry_size < 8 || entry_size > stsd_end - entry_pos) return;

      // For every description: a fragment pointing at an unprotected one carries plaintext.
      if (BMFFTrack* track = currentTrack()) {
        track->protected_entries.push_back(isEncryptedEntry(fmt) ? 1u : 0u);
      }

      if (!described && parseSampleEntry(fmt, entry_pos, entry_pos + entry_size, st)) {
        described = true;
      }

      entry_pos += entry_size;
    }
  }

  void parseWvttSampleEntry(size_t entry_pos, size_t entry_end, Track& st) {
    if (entry_end <= entry_pos + 16) return;
    size_t pos = entry_pos + 16;
    while (pos + 8 <= entry_end) {
      uint8_t hdr[8];
      if (!random_.read(pos, hdr, 8)) return;
      const uint32_t box_size = load_u32_be(hdr);
      const uint32_t box_type = load_u32(hdr + 4);
      if (box_size < 8 || pos + box_size > entry_end) break;
      if (box_type == ATOM('v', 't', 't', 'C')) {
        const size_t payload_size = box_size - 8;
        if (payload_size > 0) {
          st.extradata.resize(payload_size);
          if (random_.read(pos + 8, st.extradata.data(), payload_size)) {
            return;
          }
        }
      }
      pos += box_size;
    }
  }

  void parseTx3gSampleEntry(size_t entry_pos, size_t entry_end, Track& st) {
    if (entry_end <= entry_pos + 16) return;
    const size_t payload_size = entry_end - (entry_pos + 16);
    st.extradata.resize(payload_size);
    if (!random_.read(entry_pos + 16, st.extradata.data(), payload_size)) {
      st.extradata.clear();
      return;
    }

    size_t pos = entry_pos + 16;
    if (pos + 30 <= entry_end) {
      pos += 30;
    }
    while (pos + 8 <= entry_end) {
      uint8_t hdr[8];
      if (!random_.read(pos, hdr, 8)) return;
      const uint32_t box_size = load_u32_be(hdr);
      const uint32_t box_type = load_u32(hdr + 4);
      if (box_size < 8 || pos + box_size > entry_end) break;
      if (box_type == ATOM('f', 't', 'a', 'b')) {
        const size_t ftab_body_size = box_size - 8;
        std::vector<uint8_t> ftab_data(ftab_body_size);
        if (random_.read(pos + 8, ftab_data.data(), ftab_body_size)) {
          ByteReader r(ftab_data);
          const uint16_t entry_count = r.u16be();
          std::string font_names;
          for (uint16_t i = 0; i < entry_count && r.ok() && r.remaining() >= 3; ++i) {
            r.skip(2);
            const uint8_t name_len = r.u8();
            const auto name_bytes = r.bytes(name_len);
            if (!name_bytes.empty()) {
              if (!font_names.empty()) font_names += ", ";
              font_names.append(reinterpret_cast<const char*>(name_bytes.data()), name_bytes.size());
            }
          }
          if (!font_names.empty()) {
            st.metadata.setString(FONT_NAME, font_names);
          }
        }
      }
      pos += box_size;
    }
  }

  void parseIinf(std::span<const uint8_t> body) {
    if (body.size() < 4) return;
    ByteReader r(body);
    const uint8_t version = r.u8();
    r.skip(3);
    const uint32_t count = (version == 0) ? r.u16be() : r.u32be();
    for (uint32_t i = 0; i < count && r.ok() && r.remaining() >= 8; ++i) {
      const uint32_t box_size = r.u32be();
      const auto type_bytes = r.bytes(4);
      if (type_bytes.size() < 4) break;
      const uint32_t box_type = load_u32(type_bytes.data());
      if (box_size < 8 || box_size - 8 > r.remaining()) break;
      const auto infe_body = r.bytes(box_size - 8);
      if (box_type == ATOM('i', 'n', 'f', 'e')) {
        ByteReader ir(infe_body);
        const uint8_t infe_ver = ir.u8();
        ir.skip(3);
        uint32_t item_id = 0;
        std::string name;
        std::string mime;
        if (infe_ver == 0 || infe_ver == 1) {
          item_id = ir.u16be();
          ir.skip(2);
          while (ir.ok() && ir.remaining() > 0) {
            uint8_t c = ir.u8();
            if (c == 0) break;
            name.push_back(static_cast<char>(c));
          }
          while (ir.ok() && ir.remaining() > 0) {
            uint8_t c = ir.u8();
            if (c == 0) break;
            mime.push_back(static_cast<char>(c));
          }
        } else if (infe_ver == 2 || infe_ver >= 3) {
          item_id = (infe_ver == 2) ? ir.u16be() : ir.u32be();
          ir.skip(2);
          const auto itype_bytes = ir.bytes(4);
          const uint32_t item_type = itype_bytes.size() == 4 ? load_u32(itype_bytes.data()) : 0;
          while (ir.ok() && ir.remaining() > 0) {
            uint8_t c = ir.u8();
            if (c == 0) break;
            name.push_back(static_cast<char>(c));
          }
          if (item_type == ATOM('m', 'i', 'm', 'e')) {
            while (ir.ok() && ir.remaining() > 0) {
              uint8_t c = ir.u8();
              if (c == 0) break;
              mime.push_back(static_cast<char>(c));
            }
          }
        }
        if (item_id != 0) {
          auto it = std::find_if(meta_items_.begin(), meta_items_.end(),
                                 [&](const MetaItem& m) { return m.id == item_id; });
          if (it != meta_items_.end()) {
            it->name = name;
            it->mime = mime;
          } else {
            meta_items_.push_back({item_id, name, mime, 0, 0});
          }
        }
      }
    }
  }

  void parseIloc(std::span<const uint8_t> body) {
    if (body.size() < 6) return;
    ByteReader r(body);
    const uint8_t version = r.u8();
    r.skip(3);
    const uint8_t s1 = r.u8();
    const uint8_t s2 = r.u8();
    const uint8_t offset_size = (s1 >> 4) & 0x0Fu;
    const uint8_t length_size = s1 & 0x0Fu;
    const uint8_t base_offset_size = (s2 >> 4) & 0x0Fu;
    const uint8_t index_size = (version == 1 || version == 2) ? (s2 & 0x0Fu) : 0;

    const uint32_t item_count = (version < 2) ? r.u16be() : r.u32be();

    auto readVar = [&](uint8_t size) -> uint64_t {
      if (size == 4) return r.u32be();
      if (size == 8) return r.u64be();
      if (size == 2) return r.u16be();
      if (size == 1) return r.u8();
      return 0;
    };

    for (uint32_t i = 0; i < item_count && r.ok(); ++i) {
      const uint32_t item_id = (version < 2) ? r.u16be() : r.u32be();
      if (version == 1 || version == 2) {
        r.skip(2);
      }
      r.skip(2);
      const uint64_t base_offset = readVar(base_offset_size);
      const uint16_t extent_count = r.u16be();
      uint64_t first_offset = 0;
      uint64_t first_len = 0;
      for (uint16_t e = 0; e < extent_count && r.ok(); ++e) {
        if ((version == 1 || version == 2) && index_size > 0) {
          readVar(index_size);
        }
        const uint64_t ext_offset = readVar(offset_size);
        const uint64_t ext_length = readVar(length_size);
        if (e == 0) {
          first_offset = base_offset + ext_offset;
          first_len = ext_length;
        }
      }
      if (item_id != 0 && first_len > 0) {
        auto it = std::find_if(meta_items_.begin(), meta_items_.end(),
                               [&](const MetaItem& m) { return m.id == item_id; });
        if (it != meta_items_.end()) {
          it->offset = first_offset;
          it->length = first_len;
        } else {
          meta_items_.push_back({item_id, "", "", first_offset, first_len});
        }
      }
    }
  }

  void extractMetaItemAttachments(size_t stream_size) {
    for (const auto& item : meta_items_) {
      if (item.length > 0 && item.offset + item.length <= stream_size) {
        const OMCodecId codec = detectFontCodec(item.mime, item.name);
        if (codec != OM_CODEC_BIN_DATA || item.mime.starts_with("font/") ||
            item.mime.starts_with("application/x-font")) {
          std::vector<uint8_t> data(static_cast<size_t>(item.length));
          if (random_.read(item.offset, data.data(), static_cast<size_t>(item.length))) {
            Track att {};
            att.format.type = OM_MEDIA_ATTACHMENT;
            att.format.codec_id = codec;
            att.extradata = std::move(data);
            att.metadata.setString(FILENAME, item.name);
            att.metadata.setString(MIMETYPE, item.mime);
            attachment_tracks_.push_back(std::move(att));
          }
        }
      }
    }
  }

  // Decodes one sample entry into `st`. Returns true once a codec was
  // recognised, which ends the search.
  auto parseSampleEntry(uint32_t fmt, size_t entry_pos, size_t entry_end, Track& st) -> bool {
    const size_t entry_body = entry_pos + 8;

    // Fixed sample-entry fields before the child boxes: box header + 28 audio, + 78 video.
    constexpr size_t AUDIO_ENTRY_HEADER = 8 + 28;
    constexpr size_t VISUAL_ENTRY_HEADER = 8 + 78;

    const auto audio = [&](OMCodecId codec, SampleEntryKind kind, bool has_children) -> bool {
      st.format.type = OM_MEDIA_AUDIO;
      st.format.codec_id = codec;
      if (!parseAudioSampleEntry(entry_body, st)) return false;
      if (has_children) {
        parseChildBoxes(entry_pos + audioEntryHeaderSize(entry_pos, AUDIO_ENTRY_HEADER),
                        entry_end, kind);
      }
      return true;
    };

    const auto video = [&](OMCodecId codec, SampleEntryKind kind) -> bool {
      st.format.type = OM_MEDIA_VIDEO;
      st.format.codec_id = codec;
      if (!parseVisualSampleEntry(entry_body, st)) return false;
      parseChildBoxes(entry_pos + VISUAL_ENTRY_HEADER, entry_end, kind);
      return true;
    };

    if (fmt == ATOM('a', 'l', 'a', 'c')) {
      return audio(OM_CODEC_ALAC, SampleEntryKind::AlacAudio, true);
    }
    if (isMp4aVariant(fmt)) {
      return audio(OM_CODEC_AAC, SampleEntryKind::Mp4aAudio, true);
    }
    if (fmt == ATOM('f', 'l', 'a', 'c') || fmt == ATOM('f', 'L', 'a', 'C')) {
      return audio(OM_CODEC_FLAC, SampleEntryKind::OtherAudio, true);
    }
    if (fmt == ATOM('o', 'p', 'u', 's') || fmt == ATOM('O', 'p', 'u', 's')) {
      return audio(OM_CODEC_OPUS, SampleEntryKind::OtherAudio, true);
    }
    // dac3 / dec3 sit inside these entries and hold the real channel count.
    if (fmt == ATOM('a', 'c', '-', '3')) {
      return audio(OM_CODEC_AC3, SampleEntryKind::OtherAudio, true);
    }
    if (fmt == ATOM('e', 'c', '-', '3')) {
      return audio(OM_CODEC_EAC3, SampleEntryKind::OtherAudio, true);
    }
    if (fmt == ATOM('m', 'l', 'p', 'a')) {
      return audio(OM_CODEC_TRUEHD, SampleEntryKind::OtherAudio, true);
    }
    if (fmt == ATOM('a', 'c', '-', '4')) {
      // dac4 describes AC-4 presentations rather than a fixed channel layout,
      // so the track is identified but not further described here.
      return audio(OM_CODEC_AC4, SampleEntryKind::OtherAudio, true);
    }
    if (const auto profile = dtsProfile(fmt)) {
      st.format.profile = *profile;
      return audio(OM_CODEC_DTS, SampleEntryKind::OtherAudio, true);
    }
    if (isPcmVariant(fmt)) return parsePcmSampleEntry(fmt, entry_pos, entry_end, st);
    if (fmt == ATOM('i', 'p', 'c', 'm') || fmt == ATOM('f', 'p', 'c', 'm')) {
      current_entry_fmt_ = fmt;
      const bool ok = audio(OM_CODEC_NONE, SampleEntryKind::OtherAudio, true);
      current_entry_fmt_ = 0;
      return ok;
    }

    // Re-read under its real codec so the caller can refuse a fully described track.
    if (isEncryptedEntry(fmt)) {
      st.metadata.setBool(ENCRYPTED, true);
      const bool is_audio = fmt == ATOM('e', 'n', 'c', 'a');
      const size_t children =
          entry_pos + (is_audio ? audioEntryHeaderSize(entry_pos, AUDIO_ENTRY_HEADER)
                                : VISUAL_ENTRY_HEADER);
      const uint32_t original = findOriginalFormat(children, entry_end);
      if (original == 0 || isEncryptedEntry(original)) return false;
      return parseSampleEntry(original, entry_pos, entry_end, st);
    }

    if (isAvcVariant(fmt)) {
      if (isDolbyVisionAvcVariant(fmt)) {
        st.metadata.setBool(DOLBY_VISION_PRESENT, true);
        st.metadata.setString(DOLBY_VISION_SAMPLE_ENTRY,
                              std::string_view(fmt == ATOM('d', 'v', 'a', '1') ? "dva1" : "dvav"));
      }
      return video(OM_CODEC_H264, SampleEntryKind::OtherVideo);
    }
    if (isHevcVariant(fmt)) {
      if (isDolbyVisionHevcVariant(fmt)) {
        st.metadata.setBool(DOLBY_VISION_PRESENT, true);
        st.metadata.setString(DOLBY_VISION_SAMPLE_ENTRY,
                              std::string_view(fmt == ATOM('d', 'v', 'h', '1') ? "dvh1" : "dvhe"));
      }
      return video(OM_CODEC_HEVC, SampleEntryKind::OtherVideo);
    }
    if (isVvcVariant(fmt)) return video(OM_CODEC_VVC, SampleEntryKind::OtherVideo);
    if (fmt == ATOM('e', 'v', 'c', '1')) return video(OM_CODEC_EVC, SampleEntryKind::OtherVideo);
    if (fmt == ATOM('v', 'p', '0', '8')) return video(OM_CODEC_VP8, SampleEntryKind::OtherVideo);
    if (fmt == ATOM('v', 'p', '0', '9')) return video(OM_CODEC_VP9, SampleEntryKind::OtherVideo);
    if (fmt == ATOM('a', 'v', '0', '1')) return video(OM_CODEC_AV1, SampleEntryKind::OtherVideo);
    if (fmt == ATOM('m', 'p', '4', 'v') || fmt == ATOM('M', 'P', '4', 'V')) {
      return video(OM_CODEC_MPEG4, SampleEntryKind::Mpeg4Video);
    }
    if (const auto prores = proresProfile(fmt)) {
      st.format.profile = *prores;
      return video(OM_CODEC_PRORES, SampleEntryKind::OtherVideo);
    }
    // AVdn is DNxHD and AVdh DNxHR, though writers mix them up. Neither says which profile:
    // open() reads it from the first frame.
    if (fmt == ATOM('A', 'V', 'd', 'n') || fmt == ATOM('A', 'V', 'd', 'h')) {
      return video(OM_CODEC_VC3, SampleEntryKind::OtherVideo);
    }

    if (fmt == ATOM('w', 'v', 't', 't')) {
      st.format.type = OM_MEDIA_SUBTITLE;
      st.format.codec_id = OM_CODEC_WEBVTT;
      parseWvttSampleEntry(entry_pos, entry_end, st);
      return true;
    }
    if (fmt == ATOM('t', 'x', '3', 'g') || fmt == ATOM('t', 'e', 'x', 't')) {
      st.format.type = OM_MEDIA_SUBTITLE;
      st.format.codec_id = OM_CODEC_TX3G;
      parseTx3gSampleEntry(entry_pos, entry_end, st);
      return true;
    }
    if (fmt == ATOM('s', 't', 'p', 'p')) {
      st.format.type = OM_MEDIA_SUBTITLE;
      st.format.codec_id = OM_CODEC_TTML;
      return true;
    }
    if (fmt == ATOM('c', '6', '0', '8')) {
      st.format.type = OM_MEDIA_SUBTITLE;
      st.format.codec_id = OM_CODEC_CEA608;
      return true;
    }
    if (fmt == ATOM('c', '7', '0', '8')) {
      st.format.type = OM_MEDIA_SUBTITLE;
      st.format.codec_id = OM_CODEC_CEA708;
      return true;
    }

    return false; // unrecognised four-CC: try the next entry
  }

  // Nero chapters: start times in 100 ns, titles of a byte's length each.
  void parseChpl(std::span<const uint8_t> body) {
    ByteReader r(body);
    const uint8_t version = r.u8();
    r.skip(3);
    if (version >= 1) r.skip(4);
    const uint32_t count = r.u8();
    std::vector<Chapter> chapters;
    for (uint32_t i = 0; i < count && r.ok(); ++i) {
      const auto start = static_cast<int64_t>(r.u64be());
      const uint32_t length = r.u8();
      const auto title = r.bytes(length);
      if (!r.ok()) break;
      chapters.push_back({start / 10, -1, std::string(reinterpret_cast<const char*>(title.data()), title.size())});
    }
    for (size_t i = 0; i + 1 < chapters.size(); ++i) chapters[i].end_us = chapters[i + 1].start_us;
    chpl_chapters_ = std::move(chapters);
  }

  // Chapters out of the QuickTime chapter tracks the other tracks point at, which are no tracks
  // of their own then; else Nero's.
  void extractChapters() {
    std::vector<uint32_t> ids;
    for (const auto& t : bmff_tracks_) ids.insert(ids.end(), t.chapter_refs.begin(), t.chapter_refs.end());
    for (const uint32_t id : ids) {
      BMFFTrack* ct = findTrackById(id);
      if (!ct || ct->handler == 0) continue;
      ct->track.format.type = OM_MEDIA_NONE;
      if (!chapters_.empty()) continue;
      for (const Sample& sample : ct->samples) {
        if (sample.size < 2 || sample.size > 64 * 1024) continue;
        std::vector<uint8_t> data(sample.size);
        if (!random_.read(static_cast<size_t>(sample.offset), data.data(), data.size())) continue;
        const size_t length = std::min<size_t>(load_u16_be(data.data()), data.size() - 2);
        const auto text = std::span<const uint8_t>(data).subspan(2, length);
        std::string title;
        if (text.size() >= 2 && text[0] == 0xFE && text[1] == 0xFF) title = utf16BeToUtf8(text.subspan(2));
        else title.assign(reinterpret_cast<const char*>(text.data()), text.size());
        if (title.empty()) continue; // an untitled stretch between chapters
        const int64_t start = toNanoseconds(sample.pts, ct->timescale) / 1000;
        const int64_t end = toNanoseconds(sample.pts + sample.duration, ct->timescale) / 1000;
        chapters_.push_back({start, end, std::move(title)});
      }
    }
    if (chapters_.empty()) chapters_ = chpl_chapters_;
  }

  // Under `moov/udta` tags describe the file; under `moov/trak/udta`, that track.
  auto targetMetadata() -> Dictionary& {
    BMFFTrack* track = currentTrack();
    return track ? track->track.metadata : metadata_;
  }

  // One `ilst` child. The box type is the tag; the value sits in a nested
  // `data` box that states how to read it.
  void parseMetadataItem(uint32_t atom, size_t pos, uint64_t size) {
    // Cover art is the only tag that runs large, and a few megabytes of it is
    // already generous; anything beyond that is not a tag worth believing.
    constexpr uint64_t MAX_ITEM_SIZE = 16u * 1024 * 1024;
    if (size < 8 || size > MAX_ITEM_SIZE) return;

    std::vector<uint8_t> body_storage;
    const std::span<const uint8_t> body = readBoxBody(pos, static_cast<size_t>(size), body_storage);
    if (fatal_ || body.empty()) return;

    // A freeform `----` item names itself: `mean` (whose namespace -- com.apple.iTunes for
    // everything read here), `name`, then `data`.
    std::string_view freeform_name;
    ByteReader r(body);
    while (r.remaining() >= 8) {
      const uint32_t box_size = r.u32be();
      const auto type_bytes = r.bytes(4);
      if (type_bytes.size() < 4) return;
      const uint32_t box_type = load_u32(type_bytes.data());

      if (box_size < 8 || box_size - 8 > r.remaining()) return;
      const auto payload = r.bytes(box_size - 8);

      if (atom == ATOM('-', '-', '-', '-')) {
        // `name` is a full box: version and flags, then the name in UTF-8.
        if (box_type == ATOM('n', 'a', 'm', 'e') && payload.size() > 4) {
          freeform_name = std::string_view(reinterpret_cast<const char*>(payload.data() + 4), payload.size() - 4);
        } else if (box_type == ATOM('d', 'a', 't', 'a')) {
          applyFreeformItem(freeform_name, payload);
        }
      } else if (box_type == ATOM('d', 'a', 't', 'a')) {
        applyMetadataItem(atom, payload);
      }
    }
  }

  // Only the names a player levels and trims by; the vocabulary has no key for the rest.
  void applyFreeformItem(std::string_view name, std::span<const uint8_t> data_box) {
    constexpr size_t DATA_HEADER_SIZE = 8;
    const Key* key = loudnessKeyForTagName(name);
    if (!key || data_box.size() <= DATA_HEADER_SIZE) return;
    std::string_view value(reinterpret_cast<const char*>(data_box.data() + DATA_HEADER_SIZE),
                           data_box.size() - DATA_HEADER_SIZE);
    while (!value.empty() && value.back() == '\0') value.remove_suffix(1);
    if (!value.empty()) targetMetadata().setString(*key, value);
  }

  // `data` box body: version(8), well-known type(24), locale(32), then value.
  void applyMetadataItem(uint32_t atom, std::span<const uint8_t> data_box) {
    constexpr size_t DATA_HEADER_SIZE = 8;
    if (data_box.size() < DATA_HEADER_SIZE) return;

    const uint32_t data_type = load_u24_be(data_box.data() + 1);
    const auto value = data_box.subspan(DATA_HEADER_SIZE);
    if (value.empty()) return;

    Dictionary& dict = targetMetadata();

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

  static auto imageMimeForDataType(uint32_t data_type) -> const char* {
    switch (data_type) {
      case DATA_TYPE_JPEG: return "image/jpeg";
      case DATA_TYPE_PNG: return "image/png";
      case DATA_TYPE_BMP: return "image/bmp";
      default: return nullptr;
    }
  }

  // Text tags are normally UTF-8, occasionally UTF-16BE, and sometimes carry
  // the implicit type, which for a tag that is known to be text means UTF-8.
  static auto decodeText(uint32_t data_type, std::span<const uint8_t> value) -> std::string {
    if (data_type == DATA_TYPE_UTF16BE) return utf16BeToUtf8(value);
    if (data_type != DATA_TYPE_UTF8 && data_type != DATA_TYPE_IMPLICIT) return {};

    std::string text(reinterpret_cast<const char*>(value.data()), value.size());
    // Some writers pad to a fixed width with NULs, which would otherwise end up
    // inside the string.
    text.resize(text.find_last_not_of('\0') + 1);
    return text;
  }

  static void setNumberPair(Dictionary& dict, std::span<const uint8_t> value,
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

  // QuickTime's own form, directly under `udta`: a 16-bit byte count and a
  // 16-bit language code, then the text itself.
  void parseQuickTimeUdtaText(const Key& key, size_t pos, uint64_t size) {
    constexpr uint64_t MAX_ITEM_SIZE = 64u * 1024;
    if (size < 4 || size > MAX_ITEM_SIZE) return;

    std::vector<uint8_t> body_storage;
    const std::span<const uint8_t> body = readBoxBody(pos, static_cast<size_t>(size), body_storage);
    if (fatal_ || body.size() < 4) return;

    const size_t declared = load_u16_be(body.data());
    const auto text = std::span<const uint8_t>(body).subspan(4);
    const auto used = text.first(std::min(declared, text.size()));
    if (used.empty()) return;

    // Language 0 means a Macintosh encoding rather than UTF-8; treating it as
    // UTF-8 is what every other reader does, and is right for plain ASCII.
    if (auto value = decodeText(DATA_TYPE_UTF8, used); !value.empty()) {
      targetMetadata().setString(key, value);
    }
  }

  // `sinf/frma`, whose payload is the four-CC the entry would have carried
  // unencrypted. 0 when absent.
  auto findOriginalFormat(size_t start, size_t end) -> uint32_t {
    size_t pos = start;
    while (pos + 8 <= end) {
      uint8_t hdr[8];
      if (!random_.read(pos, hdr, 8)) return 0;

      const uint32_t box_size = load_u32_be(hdr);
      const uint32_t type = load_u32(hdr + 4);
      if (box_size < 8 || box_size > end - pos) return 0;

      if (type == ATOM('f', 'r', 'm', 'a')) {
        uint8_t format[4];
        if (box_size < 12 || !random_.read(pos + 8, format, 4)) return 0;
        return load_u32(format);
      }
      // `sinf` is the only container on the path to `frma`.
      if (type == ATOM('s', 'i', 'n', 'f')) {
        if (const uint32_t found = findOriginalFormat(pos + 8, pos + box_size)) return found;
      }
      pos += box_size;
    }
    return 0;
  }

  // QuickTime sound descriptions come in three versions; v1 and v2 insert extra
  // fields between the fixed part and the codec-specific child boxes.
  auto audioEntryHeaderSize(size_t entry_pos, size_t base) -> size_t {
    uint8_t version_buf[2];
    if (!random_.read(entry_pos + 16, version_buf, 2)) return base;
    switch (load_u16_be(version_buf)) {
      case 1: return base + 16;
      case 2: return base + 36;
      default: return base;
    }
  }

  // PCM four-CCs encode the sample layout, and a `wave/enda` child box may
  // override the endianness the four-CC implies.
  auto parsePcmSampleEntry(uint32_t fmt, size_t entry_pos, size_t entry_end, Track& st) -> bool {
    st.format.type = OM_MEDIA_AUDIO;
    if (!parseAudioSampleEntry(entry_pos + 8, st)) return false;

    pcm_little_endian_ = pcmDefaultLittleEndian(fmt);
    parseChildBoxes(entry_pos + audioEntryHeaderSize(entry_pos, 8 + 28), entry_end,
                    SampleEntryKind::Pcm);

    const PcmLayout layout = pcmLayoutOf(fmt);
    st.format.codec_id = pcmCodecId(layout, pcm_little_endian_);
    if (const uint32_t depth = pcmBitDepth(layout)) {
      st.format.audio.bit_depth = depth;
    }
    return true;
  }

  // SMPTE ST 2019-1 (VC-3): every frame opens with a header prefix and carries its
  // compression ID at 0x28, which alone tells DNxHD from each DNxHR profile.
  static auto vc3Profile(uint32_t cid) -> OMProfile {
    switch (cid) {
      case 1270: return OM_PROFILE_DNXHR_444;
      case 1271: return OM_PROFILE_DNXHR_HQX;
      case 1272: return OM_PROFILE_DNXHR_HQ;
      case 1273: return OM_PROFILE_DNXHR_SQ;
      case 1274: return OM_PROFILE_DNXHR_LB;
      default: return cid >= 1235 && cid <= 1260 ? OM_PROFILE_DNXHD : OM_PROFILE_NONE;
    }
  }

  void detectVc3Profile(BMFFTrack& t) {
    MediaFormat& format = t.track.format;
    if (format.codec_id != OM_CODEC_VC3 || format.profile != OM_PROFILE_NONE) return;
    if (t.samples.empty() || t.samples.front().crypto >= 0) return;
    const Sample& first = t.samples.front();
    std::array<uint8_t, 0x2C> header{};
    if (first.offset < 0 || first.size < header.size() ||
        !random_.read(static_cast<size_t>(first.offset), header)) {
      return;
    }
    if (header[0] != 0x00 || header[1] != 0x00 || header[2] != 0x02 || header[3] != 0x80) return;
    const uint32_t cid = (uint32_t(header[0x28]) << 24) | (uint32_t(header[0x29]) << 16) |
                         (uint32_t(header[0x2A]) << 8) | uint32_t(header[0x2B]);
    format.profile = vc3Profile(cid);
  }

  static auto proresProfile(uint32_t fmt) -> std::optional<OMProfile> {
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

  void parseChildBoxes(size_t start, size_t end, SampleEntryKind kind) {
    if (start >= end) return;
    const SampleEntryKind saved = current_entry_kind_;
    current_entry_kind_ = kind;
    parseBoxes(start, end);
    current_entry_kind_ = saved;
  }

  auto parseAudioSampleEntry(size_t body_start, Track& track) -> bool {
    // After 16 reserved bytes: channel_count(2), sample_size(2), compression_id(2),
    // packet_size(2), sample_rate(4, 16.16).
    uint8_t buf[12];
    if (!random_.read(body_start + 16, buf, 12)) return false;

    const uint16_t ch = (static_cast<uint16_t>(buf[0]) << 8) | buf[1];
    const uint16_t bits = (static_cast<uint16_t>(buf[2]) << 8) | buf[3];
    const uint32_t sr_fp = load_u32_be(buf + 8);

    if (ch) {
      track.format.audio.channels = ch;
    }
    if (bits) {
      track.format.audio.bit_depth = bits;
    }
    if (sr_fp) {
      track.format.audio.sample_rate = sr_fp >> 16;
    }
    return true;
  }

  auto parseVisualSampleEntry(size_t body_start, Track& track) -> bool {
    // 24 reserved bytes, then width(2), height(2).
    uint8_t vis[4];
    if (!random_.read(body_start + 24, vis, 4)) return false;

    auto& video = track.format.video;
    video.width = load_u16_be(vis);
    video.height = load_u16_be(vis + 2);
    video.color_space = OM_COLOR_SPACE_UNKNOWN;
    video.transfer_char = OM_TRANSFER_UNKNOWN;
    video.color_primaries = OM_PRIMARIES_UNKNOWN;
    video.color_range = OM_COLOR_RANGE_UNSPECIFIED;
    // Cleared here rather than left over from a previous sample entry; the
    // boxes that fill them in are children of this one.
    video.field_order = OM_FIELD_UNKNOWN;
    video.sample_aspect_ratio = {};
    video.crop = {};
    return true;
  }
};

// Wrapped rather than inherited: one is opened on a stream and seeks, the other is handed
// segments and has no stream at all.
class FragmentReader final : public SegmentReader {
  BMFFDemuxer demuxer_;

  // Where the segments' own clock is not the presentation's (HLS, whose `tfdt` is whatever the
  // packager wrote and starts over at a discontinuity), the shift moving it onto the playlist's
  // timeline, in nanoseconds. DASH timestamps already are the presentation's, and stay as read.
  SegmentTiming timing_;
  int64_t shift_ns_ = 0;
  bool have_shift_ = false;
  // A segment has begun whose shift is not settled yet: it is, by its earliest sample.
  bool shift_pending_ = false;

  // Before a single packet of the segment goes out, since they all move by the same amount.
  void settleShift() {
    if (!shift_pending_) return;
    const int64_t first_ns = demuxer_.nextDecodeTimeNs();
    if (first_ns == INT64_MAX) return; // no sample in hand yet
    shift_ns_ = anchoredOffset(timing_, first_ns, 1'000'000'000, 0);
    have_shift_ = true;
    shift_pending_ = false;
  }

public:
  auto openInit(std::span<const uint8_t> init) -> OMError override {
    return demuxer_.openInit(init);
  }

  auto tracks() const -> const std::vector<Track>& override { return demuxer_.tracks(); }
  auto metadata() const -> const Dictionary& override { return demuxer_.metadata(); }

  void expectSegmentStart(const SegmentTiming& timing) override {
    timing_ = timing;
    if (!timing.anchor) {
      shift_ns_ = 0;
      have_shift_ = false;
      shift_pending_ = false;
      return;
    }
    // Within a domain the media clock runs on, and linear reading keeps what it learned.
    if (timing.discontinuity) have_shift_ = false;
    shift_pending_ = !have_shift_;
  }

  auto pushSegment(std::vector<uint8_t> segment) -> OMError override {
    const OMError error = demuxer_.pushSegment(std::move(segment));
    settleShift();
    return error;
  }

  auto beginSegment() -> OMError override { return demuxer_.beginSegment(); }

  auto feedSegment(std::span<const uint8_t> bytes) -> OMError override {
    const OMError error = demuxer_.feedSegment(bytes);
    settleShift();
    return error;
  }

  auto endSegment() -> OMError override {
    const OMError error = demuxer_.endSegment();
    settleShift();
    return error;
  }

  auto segmentOpen() const -> bool override { return demuxer_.segmentOpen(); }

  auto needsSegment() const -> bool override { return demuxer_.needsSegment(); }

  auto readPacket() -> Result<Packet, OMError> override {
    settleShift();
    auto packet = demuxer_.readPacket();
    if (packet.isErr() || shift_ns_ == 0) return packet;
    Packet value = std::move(packet).unwrap();
    const int64_t shift = nsToScale(shift_ns_, timescaleOf(value.stream_index));
    value.pts -= shift;
    value.dts -= shift;
    return Ok(std::move(value));
  }

  auto nextDecodeTimeNs() const -> int64_t override {
    const int64_t next = demuxer_.nextDecodeTimeNs();
    return next == INT64_MAX ? next : next - shift_ns_;
  }

  auto remainingDurationNs() const -> int64_t override { return demuxer_.remainingDurationNs(); }

  auto timescaleOf(int32_t stream_index) const -> uint32_t override {
    return demuxer_.publicTimescale(stream_index);
  }

  void flushSegments() override {
    demuxer_.flushSegments();
    // A seek lands wherever it lands; the presentation's anchor says how that relates.
    have_shift_ = false;
    shift_pending_ = false;
  }
};

} // namespace

auto createFragmentedMP4Reader() -> std::unique_ptr<SegmentReader> {
  return std::make_unique<FragmentReader>();
}

const FormatDescriptor FORMAT_BMFF = {
    .container_id = OM_CONTAINER_MP4,
    .name = "bmff",
    .long_name = "ISO Base Media File Format",
    .demuxer_factory = [] { return std::make_unique<BMFFDemuxer>(); },
    .muxer_factory = [] { return createBMFFMuxer(); },
};

const FormatDescriptor FORMAT_BMFF_MOV = {
    .container_id = OM_CONTAINER_MOV,
    .name = "mov",
    .long_name = "QuickTime File Format",
    .demuxer_factory = [] { return std::make_unique<BMFFDemuxer>(); },
    .muxer_factory = [] { return createBMFFMuxer("mov"); },
};

const FormatDescriptor FORMAT_BMFF_M4A = {
    .container_id = OM_CONTAINER_M4A,
    .name = "m4a",
    .long_name = "MPEG-4 Audio",
    .demuxer_factory = [] { return std::make_unique<BMFFDemuxer>(); },
    .muxer_factory = [] { return createBMFFMuxer("m4a"); },
};

} // namespace openmedia
