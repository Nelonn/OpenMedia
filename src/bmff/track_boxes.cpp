#include <bmff/track_boxes.hpp>

#include <algorithm>
#include <cstring>
#include <optional>
#include <string>

#include <annexb.hpp>
#include <audio/truehd/truehd.hpp>
#include <bmff/atoms.hpp>
#include <nal_config.hpp>
#include <openmedia/audio.hpp>
#include <openmedia/metadata_keys.hpp>
#include <util/bit_reader.hpp>
#include <util/color_codes.hpp>
#include <util/date_time.hpp>

namespace openmedia::bmff {

namespace {

constexpr uint32_t AAC_SAMPLE_RATES[] = {
    96000, 88200, 64000, 48000, 44100, 32000,
    24000, 22050, 16000, 12000, 11025, 8000, 7350};

constexpr uint8_t AAC_CHANNELS[] = {0, 1, 2, 3, 4, 5, 6, 8};

auto ac3SampleRate(uint32_t fscod) -> uint32_t {
  static constexpr uint32_t RATES[] = {48000, 44100, 32000};
  return fscod < std::size(RATES) ? RATES[fscod] : 0u;
}

// acmod names the main audio-service channel arrangement; 0 is dual mono.
auto ac3Channels(uint32_t acmod) -> uint32_t {
  static constexpr uint8_t CHANNELS[] = {2, 1, 2, 3, 3, 4, 4, 5};
  return acmod < std::size(CHANNELS) ? CHANNELS[acmod] : 0u;
}

auto ac3BitRateKbps(uint32_t bit_rate_code) -> uint32_t {
  static constexpr uint16_t RATES[] = {32, 40, 48, 56, 64, 80, 96,
                                       112, 128, 160, 192, 224, 256, 320,
                                       384, 448, 512, 576, 640};
  return bit_rate_code < std::size(RATES) ? RATES[bit_rate_code] : 0u;
}

// chan_loc marks which extra channels the dependent substreams add on top of
// the independent substream's own acmod/lfeon arrangement.
auto eac3DependentChannels(uint32_t chan_loc) -> uint32_t {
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

// Empty for "und" and for the Macintosh code-page form, which sets the top bit.
auto decodeIso639(uint16_t packed) -> std::string {
  if (packed == 0 || (packed & 0x8000u) != 0) return {};

  std::string code(3, '\0');
  for (int i = 0; i < 3; ++i) {
    const auto letter = static_cast<char>(0x60u + ((packed >> (10 - 5 * i)) & 0x1Fu));
    if (letter < 'a' || letter > 'z') return {};
    code[static_cast<size_t>(i)] = letter;
  }
  return code == "und" ? std::string {} : code;
}

// Object types whose config continues with a GASpecificConfig: the plain AAC
// coders and their error-resilient counterparts, which reuse the same layout.
constexpr auto usesGaSpecificConfig(uint32_t aot) -> bool {
  return (aot >= 1 && aot <= 4) || aot == 6 || aot == 7 || aot == 17 ||
         (aot >= 19 && aot <= 23);
}

auto parseAudioSpecificConfig(std::span<const uint8_t> asc,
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

} // namespace

void parseMvhd(std::span<const uint8_t> body, uint32_t& out_movie_timescale,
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

void parseTkhd(std::span<const uint8_t> body, BMFFTrack& track) {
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
  if (a == 0 && d == 0 && b == ONE && c == -ONE)
    rotation = 90;
  else if (a == -ONE && d == -ONE && b == 0 && c == 0)
    rotation = 180;
  else if (a == 0 && d == 0 && b == -ONE && c == ONE)
    rotation = 270;
  if (rotation) track.track.metadata.setInt32(ROTATION, rotation);
}

void parseMdhd(std::span<const uint8_t> body, BMFFTrack& track) {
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

void parseHdlr(std::span<const uint8_t> body, BMFFTrack& track) {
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

void parseElst(std::span<const uint8_t> body, BMFFTrack& track) {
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

auto getEditListStartDts(const BMFFTrack& track, uint32_t movie_timescale) -> int64_t {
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

void applyEditList(BMFFTrack& track, uint32_t movie_timescale) {
  track.start_dts = getEditListStartDts(track, movie_timescale);
}

void parseColr(std::span<const uint8_t> body, BMFFTrack& track) {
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

void parsePasp(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 8) return;
  const uint32_t h_spacing = load_u32_be(body.data());
  const uint32_t v_spacing = load_u32_be(body.data() + 4);
  if (h_spacing == 0 || v_spacing == 0) return;

  track.track.format.video.sample_aspect_ratio = {static_cast<int>(h_spacing),
                                                  static_cast<int>(v_spacing)};
}

void parseFiel(std::span<const uint8_t> body, BMFFTrack& track) {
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

void parseClap(std::span<const uint8_t> body, BMFFTrack& track) {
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

void parseMdcv(std::span<const uint8_t> body, BMFFTrack& track) {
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

void parseClli(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 4) return;
  ByteReader r(body);
  auto& cll = track.track.format.video.content_light_level;
  cll.max_content_light_level = r.u16be();
  cll.max_pic_average_light_level = r.u16be();
  cll.has_value = true;
}

void parseBtrt(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 12) return;
  ByteReader r(body);
  r.skip(8);
  if (const uint32_t avg = r.u32be(); avg) {
    track.track.bitrate = avg;
  }
}

auto parseAvcc(std::span<const uint8_t> body,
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

auto parseHvcc(std::span<const uint8_t> body,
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

auto parseDolbyVisionConfiguration(std::span<const uint8_t> body,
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

auto parseVvcc(std::span<const uint8_t> body,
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

void parseEvcc(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 12) return;

  track.track.format.profile = static_cast<OMProfile>(body[1]);
  track.track.format.level = body[2];
  track.track.extradata.assign(body.begin(), body.end());
}

void parseVpcc(std::span<const uint8_t> body, BMFFTrack& track) {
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

void parseAv1c(std::span<const uint8_t> body, BMFFTrack& track) {
  if (body.size() < 2) return;
  track.track.format.profile = static_cast<OMProfile>((body[1] >> 5) & 0x07);
  track.track.extradata.assign(body.begin(), body.end());
}

void parseDops(std::span<const uint8_t> body, BMFFTrack& track) {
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

void parseDac3(std::span<const uint8_t> body, BMFFTrack& track) {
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

void parseDec3(std::span<const uint8_t> body, BMFFTrack& track) {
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

void parseDmlp(std::span<const uint8_t> body, BMFFTrack& track) {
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

void parseDdts(std::span<const uint8_t> body, BMFFTrack& track) {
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

void parseDfla(std::span<const uint8_t> body, BMFFTrack& track) {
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

void parseEsds(std::span<const uint8_t> body, BMFFTrack& track, bool is_audio) {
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

void parseAlacSpecific(std::span<const uint8_t> body, BMFFTrack& track) {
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

} // namespace openmedia::bmff
