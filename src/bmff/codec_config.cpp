#include <bmff/codec_config.hpp>

#include <annexb.hpp>
#include <audio/truehd/truehd.hpp>
#include <bmff/box_writer.hpp>
#include <nal_config.hpp>
#include <util/bit_reader.hpp>
#include <util/bit_writer.hpp>
#include <util/color_codes.hpp>
#include <util/io_util.hpp>
#include <video/parser/av1_parser.hpp>

#include <algorithm>
#include <array>
#include <cstring>

namespace openmedia::bmff {

using video_parser::AV1ObuParser;
using video_parser::AV1SequenceHeader;
using video_parser::AV1ColorConfig;
using video_parser::AV1_OBU_SEQUENCE_HEADER;
using video_parser::AV1_OBU_TEMPORAL_DELIMITER;
using video_parser::AV1_OBU_PADDING;

// ==== NAL units ================================================================================

auto tilesAsLengthPrefixed(std::span<const uint8_t> payload, uint8_t length_size) -> bool {
  if (length_size < 1 || length_size > 4 || payload.empty()) return false;
  size_t pos = 0;
  while (pos < payload.size()) {
    if (payload.size() - pos < length_size) return false;
    uint32_t len = 0;
    for (uint8_t i = 0; i < length_size; ++i) len = (len << 8) | payload[pos + i];
    pos += length_size;
    if (len == 0 || len > payload.size() - pos) return false;
    pos += len;
  }
  return true;
}

namespace {

void splitLengthPrefixed(std::span<const uint8_t> payload, uint8_t length_size,
                         std::vector<NalUnitRef>& out) {
  size_t pos = 0;
  while (pos + length_size <= payload.size()) {
    uint32_t len = 0;
    for (uint8_t i = 0; i < length_size; ++i) len = (len << 8) | payload[pos + i];
    const size_t start = pos + length_size;
    if (len > payload.size() - start) break;
    out.push_back({pos, length_size, payload.subspan(start, len)});
    pos = start + len;
  }
}

void splitAnnexB(std::span<const uint8_t> payload, std::vector<NalUnitRef>& out) {
  const uint8_t* p = payload.data();
  const size_t n = payload.size();

  struct Mark {
    size_t prefix_at;
    size_t nal_at;
  };
  std::vector<Mark> marks;
  size_t i = 0;
  size_t floor = 0; // a zero byte before this belongs to the previous NAL unit's payload
  while (i + 2 < n) {
    if (p[i + 2] > 1) {
      i += 3;
      continue;
    }
    if (p[i + 2] == 1 && p[i + 1] == 0 && p[i] == 0) {
      size_t prefix = i;
      if (prefix > floor && p[prefix - 1] == 0) --prefix;
      marks.push_back({prefix, i + 3});
      i += 3;
      floor = i;
      continue;
    }
    ++i;
  }

  for (size_t k = 0; k < marks.size(); ++k) {
    size_t end = k + 1 < marks.size() ? marks[k + 1].prefix_at : n;
    // trailing_zero_8bits are not part of the NAL unit.
    while (end > marks[k].nal_at && p[end - 1] == 0) --end;
    if (end <= marks[k].nal_at) continue;
    out.push_back({marks[k].prefix_at, marks[k].nal_at - marks[k].prefix_at,
                   payload.subspan(marks[k].nal_at, end - marks[k].nal_at)});
  }
}

auto startsWithStartCode(std::span<const uint8_t> p) -> bool {
  return AnnexBBitStreamFilter::isAnnexB(p);
}

} // namespace

auto splitNalUnits(std::span<const uint8_t> payload, uint8_t length_size) -> std::vector<NalUnitRef> {
  std::vector<NalUnitRef> out;
  if (payload.empty()) return out;

  if (length_size && tilesAsLengthPrefixed(payload, length_size)) {
    splitLengthPrefixed(payload, length_size, out);
    return out;
  }
  if (startsWithStartCode(payload)) {
    splitAnnexB(payload, out);
    return out;
  }
  for (const uint8_t size : {uint8_t {4}, uint8_t {2}, uint8_t {1}}) {
    if (size != length_size && tilesAsLengthPrefixed(payload, size)) {
      splitLengthPrefixed(payload, size, out);
      return out;
    }
  }
  splitAnnexB(payload, out);
  return out;
}

auto nalUnitType(NalCodec codec, std::span<const uint8_t> nal) -> uint8_t {
  if (nal.empty()) return 0xFF;
  switch (codec) {
    case NalCodec::AVC: return nal[0] & 0x1Fu;
    case NalCodec::HEVC: return (nal[0] >> 1) & 0x3Fu;
    case NalCodec::VVC: return nal.size() >= 2 ? static_cast<uint8_t>((nal[1] >> 3) & 0x1Fu) : 0xFF;
  }
  return 0xFF;
}

auto nalRole(NalCodec codec, uint8_t type) -> NalRole {
  switch (codec) {
    case NalCodec::AVC:
      switch (type) {
        case 1: case 2: case 3: case 4: case 5: case 19: case 20: case 21: return NalRole::VCL;
        case 6: return NalRole::PREFIX_SEI;
        case 7: return NalRole::SPS;
        case 8: return NalRole::PPS;
        case 9: return NalRole::AUD;
        case 10: return NalRole::END_OF_SEQUENCE;
        case 11: return NalRole::END_OF_STREAM;
        case 12: return NalRole::FILLER;
        case 13: return NalRole::SPS_EXT;
        default: return NalRole::OTHER;
      }
    case NalCodec::HEVC:
      if (type < 32) return NalRole::VCL;
      switch (type) {
        case 32: return NalRole::VPS;
        case 33: return NalRole::SPS;
        case 34: return NalRole::PPS;
        case 35: return NalRole::AUD;
        case 36: return NalRole::END_OF_SEQUENCE;
        case 37: return NalRole::END_OF_STREAM;
        case 38: return NalRole::FILLER;
        case 39: return NalRole::PREFIX_SEI;
        case 40: return NalRole::SUFFIX_SEI;
        default: return NalRole::OTHER;
      }
    case NalCodec::VVC:
      if (type < 12) return NalRole::VCL;
      switch (type) {
        case 12: return NalRole::OPI;
        case 13: return NalRole::DCI;
        case 14: return NalRole::VPS;
        case 15: return NalRole::SPS;
        case 16: return NalRole::PPS;
        case 17: case 18: return NalRole::APS;
        case 20: return NalRole::AUD;
        case 21: return NalRole::END_OF_SEQUENCE;
        case 22: return NalRole::END_OF_STREAM;
        case 23: return NalRole::PREFIX_SEI;
        case 24: return NalRole::SUFFIX_SEI;
        case 25: return NalRole::FILLER;
        default: return NalRole::OTHER;
      }
  }
  return NalRole::OTHER;
}

namespace {

auto headerSize(NalCodec codec) -> size_t { return codec == NalCodec::AVC ? 1 : 2; }

// general_profile_space .. general_level_idc, as hvcC repeats them.
struct HevcPtl {
  uint8_t general[12] = {};
};

// profile_tier_level(1, max_sub_layers_minus1), H.265 7.3.3.
auto readHevcPtl(BitReader& r, uint32_t max_sub_layers_minus1, HevcPtl& ptl) -> bool {
  for (uint8_t& b : ptl.general) b = static_cast<uint8_t>(r.readBits(8));
  bool profile_present[8] = {};
  bool level_present[8] = {};
  for (uint32_t i = 0; i < max_sub_layers_minus1; ++i) {
    profile_present[i] = r.readFlag();
    level_present[i] = r.readFlag();
  }
  if (max_sub_layers_minus1 > 0) {
    for (uint32_t i = max_sub_layers_minus1; i < 8; ++i) r.skipBits(2);
  }
  for (uint32_t i = 0; i < max_sub_layers_minus1; ++i) {
    if (profile_present[i]) r.skipBits(88);
    if (level_present[i]) r.skipBits(8);
  }
  return r.ok();
}

struct HevcSpsInfo {
  HevcPtl ptl;
  uint32_t max_sub_layers_minus1 = 0;
  bool temporal_id_nesting = false;
  uint32_t sps_id = 0;
  VideoGeometry geometry;
};

auto parseHevcSps(std::span<const uint8_t> nal) -> std::optional<HevcSpsInfo> {
  if (nal.size() < 4) return std::nullopt;
  const std::vector<uint8_t> rbsp = nalToRbsp(nal);
  BitReader r(std::span<const uint8_t>(rbsp).subspan(2));
  HevcSpsInfo info;
  r.skipBits(4); // sps_video_parameter_set_id
  info.max_sub_layers_minus1 = r.readBits(3);
  info.temporal_id_nesting = r.readFlag();
  if (!readHevcPtl(r, info.max_sub_layers_minus1, info.ptl)) return std::nullopt;
  info.sps_id = r.readUE();
  auto& g = info.geometry;
  g.chroma_format_idc = static_cast<uint8_t>(r.readUE());
  if (g.chroma_format_idc == 3) r.skipBits(1); // separate_colour_plane_flag
  uint32_t width = r.readUE();
  uint32_t height = r.readUE();
  if (r.readFlag()) { // conformance_window_flag
    const uint32_t sub_w = (g.chroma_format_idc == 1 || g.chroma_format_idc == 2) ? 2 : 1;
    const uint32_t sub_h = g.chroma_format_idc == 1 ? 2 : 1;
    const uint32_t left = r.readUE(), right = r.readUE(), top = r.readUE(), bottom = r.readUE();
    width -= std::min(width, sub_w * (left + right));
    height -= std::min(height, sub_h * (top + bottom));
  }
  g.width = width;
  g.height = height;
  g.bit_depth_luma = static_cast<uint8_t>(r.readUE() + 8);
  g.bit_depth_chroma = static_cast<uint8_t>(r.readUE() + 8);
  g.profile = static_cast<OMProfile>(info.ptl.general[0] & 0x1Fu);
  g.level = info.ptl.general[11];
  if (!r.ok()) return std::nullopt;
  return info;
}

// scaling_list(), H.264 7.3.2.1.1.1, read only to get past it.
void skipAvcScalingList(BitReader& r, int size) {
  int last = 8, next = 8;
  for (int j = 0; j < size; ++j) {
    if (next != 0) {
      const int32_t delta = r.readSE();
      next = (last + delta + 256) % 256;
    }
    last = next == 0 ? last : next;
  }
}

struct AvcSpsInfo {
  uint8_t profile_idc = 0;
  uint8_t constraint_flags = 0;
  uint8_t level_idc = 0;
  uint32_t sps_id = 0;
  VideoGeometry geometry;
};

auto avcHighProfile(uint8_t profile_idc) -> bool {
  switch (profile_idc) {
    case 100: case 110: case 122: case 244: case 44: case 83: case 86: case 118: case 128:
    case 138: case 139: case 134: case 135: case 144:
      return true;
    default: return false;
  }
}

auto parseAvcSps(std::span<const uint8_t> nal) -> std::optional<AvcSpsInfo> {
  if (nal.size() < 5) return std::nullopt;
  const std::vector<uint8_t> rbsp = nalToRbsp(nal);
  BitReader r(std::span<const uint8_t>(rbsp).subspan(1));
  AvcSpsInfo info;
  info.profile_idc = static_cast<uint8_t>(r.readBits(8));
  info.constraint_flags = static_cast<uint8_t>(r.readBits(8));
  info.level_idc = static_cast<uint8_t>(r.readBits(8));
  info.sps_id = r.readUE();
  auto& g = info.geometry;
  g.profile = static_cast<OMProfile>(info.profile_idc);
  g.level = info.level_idc;
  if (avcHighProfile(info.profile_idc)) {
    g.chroma_format_idc = static_cast<uint8_t>(r.readUE());
    if (g.chroma_format_idc == 3) r.skipBits(1);
    g.bit_depth_luma = static_cast<uint8_t>(r.readUE() + 8);
    g.bit_depth_chroma = static_cast<uint8_t>(r.readUE() + 8);
    r.skipBits(1); // qpprime_y_zero_transform_bypass_flag
    if (r.readFlag()) {
      const int lists = g.chroma_format_idc == 3 ? 12 : 8;
      for (int i = 0; i < lists; ++i) {
        if (r.readFlag()) skipAvcScalingList(r, i < 6 ? 16 : 64);
      }
    }
  }
  r.readUE(); // log2_max_frame_num_minus4
  const uint32_t poc_type = r.readUE();
  if (poc_type == 0) {
    r.readUE();
  } else if (poc_type == 1) {
    r.skipBits(1);
    r.readSE();
    r.readSE();
    const uint32_t cycle = std::min<uint32_t>(r.readUE(), 255);
    for (uint32_t i = 0; i < cycle; ++i) r.readSE();
  }
  r.readUE();     // max_num_ref_frames
  r.skipBits(1);  // gaps_in_frame_num_value_allowed_flag
  const uint32_t width_mbs = r.readUE() + 1;
  const uint32_t height_map_units = r.readUE() + 1;
  const bool frame_mbs_only = r.readFlag();
  if (!frame_mbs_only) r.skipBits(1);
  r.skipBits(1); // direct_8x8_inference_flag
  uint32_t width = width_mbs * 16;
  uint32_t height = height_map_units * 16 * (frame_mbs_only ? 1 : 2);
  if (r.readFlag()) {
    const uint32_t crop_x = (g.chroma_format_idc == 1 || g.chroma_format_idc == 2) ? 2 : 1;
    const uint32_t crop_y = (g.chroma_format_idc == 1 ? 2 : 1) * (frame_mbs_only ? 1 : 2);
    const uint32_t left = r.readUE(), right = r.readUE(), top = r.readUE(), bottom = r.readUE();
    width -= std::min(width, crop_x * (left + right));
    height -= std::min(height, crop_y * (top + bottom));
  }
  g.width = width;
  g.height = height;
  if (!r.ok()) return std::nullopt;
  return info;
}

} // namespace

auto parameterSetId(NalCodec codec, NalRole role, std::span<const uint8_t> nal) -> int32_t {
  if (nal.size() <= headerSize(codec)) return -1;
  if (role == NalRole::DCI || role == NalRole::OPI) return 0;

  if (codec == NalCodec::HEVC && role == NalRole::SPS) {
    const auto sps = parseHevcSps(nal);
    return sps ? static_cast<int32_t>(sps->sps_id) : -1;
  }

  const std::vector<uint8_t> rbsp = nalToRbsp(nal.first(std::min<size_t>(nal.size(), 64)));
  BitReader r(std::span<const uint8_t>(rbsp).subspan(headerSize(codec)));
  int32_t id = -1;
  switch (codec) {
    case NalCodec::AVC:
      if (role == NalRole::SPS) {
        r.skipBits(24);
        id = static_cast<int32_t>(r.readUE());
      } else if (role == NalRole::PPS || role == NalRole::SPS_EXT) {
        id = static_cast<int32_t>(r.readUE());
      }
      break;
    case NalCodec::HEVC:
      if (role == NalRole::VPS) id = static_cast<int32_t>(r.readBits(4));
      else if (role == NalRole::PPS) id = static_cast<int32_t>(r.readUE());
      break;
    case NalCodec::VVC:
      if (role == NalRole::VPS || role == NalRole::SPS) id = static_cast<int32_t>(r.readBits(4));
      else if (role == NalRole::PPS) id = static_cast<int32_t>(r.readBits(6));
      break;
  }
  return r.ok() ? id : -1;
}

auto nalSampleDependency(NalCodec codec, std::span<const NalUnitRef> units, bool sync) -> SampleDependency {
  SampleDependency dep;
  bool any_vcl = false;
  bool all_disposable = true;
  bool any_leading_rasl = false;
  bool any_leading_radl = false;
  bool intra = sync;
  for (const NalUnitRef& unit : units) {
    const uint8_t type = nalUnitType(codec, unit.nal);
    if (nalRole(codec, type) != NalRole::VCL) continue;
    any_vcl = true;
    switch (codec) {
      case NalCodec::AVC:
        if (((unit.nal[0] >> 5) & 3u) != 0) all_disposable = false;
        if (type == 5) intra = true;
        break;
      case NalCodec::HEVC:
        // Sub-layer non-reference pictures are the even types up to 14.
        if (!(type <= 14 && (type % 2) == 0)) all_disposable = false;
        if (type == 8 || type == 9) any_leading_rasl = true;
        if (type == 6 || type == 7) any_leading_radl = true;
        if (type >= 16 && type <= 23) intra = true;
        break;
      case NalCodec::VVC:
        all_disposable = false;
        if (type == 3) any_leading_rasl = true;
        if (type == 2) any_leading_radl = true;
        if (type >= 7 && type <= 9) intra = true;
        break;
    }
  }
  if (!any_vcl) return dep;
  dep.depends_on = intra ? 2 : 1;
  if (codec != NalCodec::VVC) dep.is_depended_on = all_disposable ? 2 : 1;
  if (codec != NalCodec::AVC) {
    dep.is_leading = any_leading_rasl ? 1 : (any_leading_radl ? 3 : 2);
  }
  return dep;
}

// ==== Parameter sets ===========================================================================

auto ParameterSets::compatible(NalRole role, int32_t id, std::span<const uint8_t> nal) const -> bool {
  const auto it = sets_.find({static_cast<uint8_t>(role), id});
  return it == sets_.end() || std::ranges::equal(it->second, nal);
}

auto ParameterSets::contains(NalRole role, int32_t id, std::span<const uint8_t> nal) const -> bool {
  const auto it = sets_.find({static_cast<uint8_t>(role), id});
  return it != sets_.end() && std::ranges::equal(it->second, nal);
}

void ParameterSets::put(NalRole role, int32_t id, std::span<const uint8_t> nal) {
  sets_[{static_cast<uint8_t>(role), id}].assign(nal.begin(), nal.end());
}

void ParameterSets::addDeclarativeSei(std::span<const uint8_t> nal) {
  for (const auto& existing : sei_) {
    if (std::ranges::equal(existing, nal)) return;
  }
  sei_.emplace_back(nal.begin(), nal.end());
}

auto ParameterSets::has(NalRole role) const -> bool {
  const auto it = sets_.lower_bound({static_cast<uint8_t>(role), INT32_MIN});
  return it != sets_.end() && it->first.first == static_cast<uint8_t>(role);
}

auto ParameterSets::list(NalRole role) const -> std::vector<std::span<const uint8_t>> {
  std::vector<std::span<const uint8_t>> out;
  for (auto it = sets_.lower_bound({static_cast<uint8_t>(role), INT32_MIN});
       it != sets_.end() && it->first.first == static_cast<uint8_t>(role); ++it) {
    out.emplace_back(it->second);
  }
  return out;
}

void collectParameterSets(NalCodec codec, std::span<const NalUnitRef> units, ParameterSets& sets) {
  for (const NalUnitRef& unit : units) {
    const NalRole role = nalRole(codec, nalUnitType(codec, unit.nal));
    if (isParameterSet(role)) {
      const int32_t id = parameterSetId(codec, role, unit.nal);
      if (id >= 0) sets.put(role, id, unit.nal);
    }
  }
}

auto parameterSetsFromExtradata(NalCodec codec, std::span<const uint8_t> extradata,
                                ParameterSets& sets) -> uint8_t {
  if (extradata.empty()) return 0;

  auto collect_annexb = [&](std::span<const uint8_t> annexb) {
    std::vector<NalUnitRef> units;
    splitAnnexB(annexb, units);
    collectParameterSets(codec, units, sets);
    for (const NalUnitRef& unit : units) {
      if (nalRole(codec, nalUnitType(codec, unit.nal)) == NalRole::PREFIX_SEI) {
        sets.addDeclarativeSei(unit.nal);
      }
    }
  };

  if (startsWithStartCode(extradata)) {
    collect_annexb(extradata);
    return 0;
  }

  std::optional<NalDecoderConfig> config;
  switch (codec) {
    case NalCodec::AVC:
      if (extradata[0] == 1) config = parseAvcDecoderConfig(extradata);
      break;
    case NalCodec::HEVC:
      if (extradata[0] == 1) config = parseHevcDecoderConfig(extradata);
      break;
    case NalCodec::VVC:
      // With or without the FullBox header vvcC puts in front of the record.
      if (extradata.size() > 4 && extradata[0] == 0 && extradata[1] == 0 && extradata[2] == 0 &&
          extradata[3] == 0) {
        config = parseVvcDecoderConfig(extradata.subspan(4));
      }
      if (!config || config->annexb_extradata.empty()) config = parseVvcDecoderConfig(extradata);
      break;
  }
  if (!config) return 0;
  collect_annexb(config->annexb_extradata);
  return config->nal_length_size;
}

auto describeSps(NalCodec codec, const ParameterSets& sets) -> std::optional<VideoGeometry> {
  const auto sps = sets.list(NalRole::SPS);
  if (sps.empty()) return std::nullopt;
  switch (codec) {
    case NalCodec::AVC:
      if (auto info = parseAvcSps(sps.front())) return info->geometry;
      break;
    case NalCodec::HEVC:
      if (auto info = parseHevcSps(sps.front())) return info->geometry;
      break;
    case NalCodec::VVC: break;
  }
  return std::nullopt;
}

namespace {

auto chromaFormatFromIdc(uint32_t idc) -> OMChromaFormat {
  switch (idc) {
    case 0: return OM_CHROMA_400;
    case 1: return OM_CHROMA_420;
    case 2: return OM_CHROMA_422;
    case 3: return OM_CHROMA_444;
    default: return OM_CHROMA_UNKNOWN;
  }
}

} // namespace

void describeCodedVideo(Track& track) {
  if (track.format.type != OM_MEDIA_VIDEO) return;
  auto& format = track.format;
  auto& video = format.video;
  const std::span<const uint8_t> data = track.extradata;
  const auto level = [&](int32_t coded) { if (format.level <= 0) format.level = coded; };

  switch (format.codec_id) {
    case OM_CODEC_H264:
    case OM_CODEC_H265: {
      const NalCodec codec = format.codec_id == OM_CODEC_H264 ? NalCodec::AVC : NalCodec::HEVC;
      ParameterSets sets;
      parameterSetsFromExtradata(codec, data, sets);
      const auto geometry = describeSps(codec, sets);
      if (!geometry || geometry->bit_depth_luma > 16) return;
      video.bit_depth = geometry->bit_depth_luma;
      video.chroma_format = chromaFormatFromIdc(geometry->chroma_format_idc);
      level(geometry->level);
      return;
    }
    case OM_CODEC_AV1: { // av1C
      if (data.size() < 4 || data[0] != 0x81) return;
      const uint8_t flags = data[2];
      video.bit_depth = (flags & 0x40) == 0 ? 8 : (flags & 0x20) != 0 ? 12 : 10;
      video.chroma_format = (flags & 0x10) != 0   ? OM_CHROMA_400
                            : (flags & 0x04) != 0 ? OM_CHROMA_420
                            : (flags & 0x08) != 0 ? OM_CHROMA_422
                                                  : OM_CHROMA_444;
      level(data[1] & 0x1F);
      return;
    }
    case OM_CODEC_VP9: { // vpcC from `profile` on; what Matroska keeps has no level in its second byte
      if (data.size() < 8 || data[0] > 3 || data[1] < 10) return;
      const uint32_t subsampling = (data[2] >> 1) & 7u;
      video.bit_depth = data[2] >> 4;
      video.chroma_format = subsampling <= 1   ? OM_CHROMA_420
                            : subsampling == 2 ? OM_CHROMA_422
                            : subsampling == 3 ? OM_CHROMA_444
                                               : OM_CHROMA_UNKNOWN;
      level(data[1]);
      return;
    }
    default: return;
  }
}

namespace {

void writeNalArray(BoxWriter& w, std::span<const std::span<const uint8_t>> nals) {
  for (const auto nal : nals) {
    w.u16(static_cast<uint16_t>(nal.size()));
    w.bytes(nal);
  }
}

auto fits16(std::span<const std::span<const uint8_t>> nals) -> bool {
  return std::ranges::all_of(nals, [](auto nal) { return nal.size() <= UINT16_MAX; });
}

} // namespace

auto buildAvcC(const ParameterSets& sets) -> std::optional<std::vector<uint8_t>> {
  const auto sps = sets.list(NalRole::SPS);
  const auto pps = sets.list(NalRole::PPS);
  const auto ext = sets.list(NalRole::SPS_EXT);
  if (sps.empty() || pps.empty() || sps.size() > 31 || pps.size() > 255) return std::nullopt;
  if (!fits16(sps) || !fits16(pps) || !fits16(ext)) return std::nullopt;
  const auto info = parseAvcSps(sps.front());
  if (!info) return std::nullopt;

  BoxWriter w;
  w.u8(1);
  w.u8(info->profile_idc);
  w.u8(info->constraint_flags);
  w.u8(info->level_idc);
  w.u8(0xFC | 3); // lengthSizeMinusOne
  w.u8(static_cast<uint8_t>(0xE0 | sps.size()));
  writeNalArray(w, sps);
  w.u8(static_cast<uint8_t>(pps.size()));
  writeNalArray(w, pps);
  // ISO/IEC 14496-15 5.3.3.1.2: these profiles carry chroma format and depths.
  if (info->profile_idc == 100 || info->profile_idc == 110 || info->profile_idc == 122 ||
      info->profile_idc == 144) {
    w.u8(0xFC | (info->geometry.chroma_format_idc & 3u));
    w.u8(0xF8 | ((info->geometry.bit_depth_luma - 8) & 7u));
    w.u8(0xF8 | ((info->geometry.bit_depth_chroma - 8) & 7u));
    w.u8(static_cast<uint8_t>(std::min<size_t>(ext.size(), 255)));
    writeNalArray(w, std::span(ext).first(std::min<size_t>(ext.size(), 255)));
  }
  return w.take();
}

auto buildHvcC(const ParameterSets& sets, bool complete) -> std::optional<std::vector<uint8_t>> {
  const auto vps = sets.list(NalRole::VPS);
  const auto sps = sets.list(NalRole::SPS);
  const auto pps = sets.list(NalRole::PPS);
  if (sps.empty() || pps.empty()) return std::nullopt;
  if (!fits16(vps) || !fits16(sps) || !fits16(pps)) return std::nullopt;
  const auto info = parseHevcSps(sps.front());
  if (!info) return std::nullopt;

  std::vector<std::span<const uint8_t>> seis;
  for (const auto& sei : sets.seis()) {
    if (sei.size() <= UINT16_MAX) seis.emplace_back(sei);
  }

  BoxWriter w;
  w.u8(1);
  w.bytes(info->ptl.general);
  w.u16(0xF000);                   // min_spatial_segmentation_idc: unknown
  w.u8(0xFC);                      // parallelismType: unknown
  w.u8(0xFC | (info->geometry.chroma_format_idc & 3u));
  w.u8(0xF8 | ((info->geometry.bit_depth_luma - 8) & 7u));
  w.u8(0xF8 | ((info->geometry.bit_depth_chroma - 8) & 7u));
  w.u16(0);                        // avgFrameRate
  w.u8(static_cast<uint8_t>(((info->max_sub_layers_minus1 + 1) & 7u) << 3 |
                            (info->temporal_id_nesting ? 1u : 0u) << 2 | 3u));
  const uint8_t arrays = static_cast<uint8_t>(!vps.empty()) + 2 + static_cast<uint8_t>(!seis.empty());
  w.u8(arrays);
  auto array = [&](uint8_t type, std::span<const std::span<const uint8_t>> nals, bool is_complete) {
    w.u8(static_cast<uint8_t>((is_complete ? 0x80u : 0u) | type));
    w.u16(static_cast<uint16_t>(nals.size()));
    writeNalArray(w, nals);
  };
  if (!vps.empty()) array(32, vps, complete);
  array(33, sps, complete);
  array(34, pps, complete);
  // Declarative SEI never makes the array complete: the stream may carry more.
  if (!seis.empty()) array(39, seis, false);
  return w.take();
}

auto buildVvcC(const ParameterSets& sets, bool complete) -> std::optional<std::vector<uint8_t>> {
  const auto sps = sets.list(NalRole::SPS);
  const auto pps = sets.list(NalRole::PPS);
  if (sps.empty() || pps.empty()) return std::nullopt;

  struct Array {
    uint8_t type;
    std::vector<std::span<const uint8_t>> nals;
  };
  std::vector<Array> arrays;
  if (auto v = sets.list(NalRole::OPI); !v.empty()) arrays.push_back({12, std::move(v)});
  if (auto v = sets.list(NalRole::DCI); !v.empty()) arrays.push_back({13, std::move(v)});
  if (auto v = sets.list(NalRole::VPS); !v.empty()) arrays.push_back({14, std::move(v)});
  arrays.push_back({15, sps});
  arrays.push_back({16, pps});
  std::vector<std::span<const uint8_t>> seis;
  for (const auto& sei : sets.seis()) seis.emplace_back(sei);
  if (!seis.empty()) arrays.push_back({23, std::move(seis)});

  BoxWriter w;
  w.u32(0); // FullBox version 0, flags 0
  // reserved '11111'b, LengthSizeMinusOne 3, ptl_present_flag 0: the record leaves the
  // profile, tier and level to the parameter sets it carries.
  w.u8(0xF8 | (3u << 1) | 0u);
  w.u8(static_cast<uint8_t>(arrays.size()));
  for (const Array& a : arrays) {
    if (!fits16(a.nals)) return std::nullopt;
    const bool is_complete = complete && a.type != 23;
    w.u8(static_cast<uint8_t>((is_complete ? 0x80u : 0u) | a.type));
    if (a.type == 12 || a.type == 13) {
      // One DCI or OPI unit at most, and no count.
      writeNalArray(w, std::span(a.nals).first(1));
    } else {
      w.u16(static_cast<uint16_t>(a.nals.size()));
      writeNalArray(w, a.nals);
    }
  }
  return w.take();
}

// ==== AV1 ======================================================================================

namespace {

struct ObuRef {
  uint8_t type = 0;
  size_t offset = 0;
  size_t size = 0;           // whole OBU
  size_t header_size = 0;    // header and extension byte
  size_t payload_offset = 0; // after the size field
  size_t payload_size = 0;
  bool has_size = false;
};

auto readLeb128(std::span<const uint8_t> data, size_t& consumed) -> std::optional<uint64_t> {
  uint64_t value = 0;
  for (size_t i = 0; i < 8 && i < data.size(); ++i) {
    value |= static_cast<uint64_t>(data[i] & 0x7F) << (7 * i);
    if (!(data[i] & 0x80)) {
      consumed = i + 1;
      return value;
    }
  }
  return std::nullopt;
}

void writeLeb128(std::vector<uint8_t>& out, uint64_t value) {
  do {
    uint8_t byte = value & 0x7F;
    value >>= 7;
    if (value) byte |= 0x80;
    out.push_back(byte);
  } while (value);
}

auto splitObus(std::span<const uint8_t> data) -> std::optional<std::vector<ObuRef>> {
  std::vector<ObuRef> out;
  size_t pos = 0;
  while (pos < data.size()) {
    ObuRef obu;
    obu.offset = pos;
    const uint8_t header = data[pos];
    if (header & 0x80) return std::nullopt; // forbidden bit
    obu.type = (header >> 3) & 0x0F;
    obu.header_size = 1 + ((header >> 2) & 1);
    obu.has_size = (header >> 1) & 1;
    if (pos + obu.header_size > data.size()) return std::nullopt;
    size_t len_bytes = 0;
    uint64_t payload = 0;
    if (obu.has_size) {
      auto v = readLeb128(data.subspan(pos + obu.header_size), len_bytes);
      if (!v) return std::nullopt;
      payload = *v;
    } else {
      payload = data.size() - pos - obu.header_size;
    }
    obu.payload_offset = pos + obu.header_size + len_bytes;
    if (payload > data.size() - obu.payload_offset) return std::nullopt;
    obu.payload_size = static_cast<size_t>(payload);
    obu.size = obu.payload_offset + obu.payload_size - pos;
    out.push_back(obu);
    pos += obu.size;
  }
  return out;
}

// The OBU with its size field present, as av1C's configOBUs requires.
auto withSizeField(std::span<const uint8_t> data, const ObuRef& obu) -> std::vector<uint8_t> {
  std::vector<uint8_t> out;
  out.push_back(static_cast<uint8_t>(data[obu.offset] | 0x02));
  if (obu.header_size == 2) out.push_back(data[obu.offset + 1]);
  writeLeb128(out, obu.payload_size);
  const auto payload = data.subspan(obu.payload_offset, obu.payload_size);
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

} // namespace

auto av1StripTemporalDelimiters(std::span<const uint8_t> payload) -> std::optional<std::vector<uint8_t>> {
  const auto obus = splitObus(payload);
  if (!obus) return std::nullopt;
  const bool strip = std::ranges::any_of(*obus, [](const ObuRef& o) {
    return o.type == AV1_OBU_TEMPORAL_DELIMITER || o.type == AV1_OBU_PADDING;
  });
  if (!strip) return std::nullopt;
  std::vector<uint8_t> out;
  out.reserve(payload.size());
  for (const ObuRef& o : *obus) {
    if (o.type == AV1_OBU_TEMPORAL_DELIMITER || o.type == AV1_OBU_PADDING) continue;
    const auto bytes = payload.subspan(o.offset, o.size);
    out.insert(out.end(), bytes.begin(), bytes.end());
  }
  return out;
}

auto buildAv1C(std::span<const uint8_t> extradata, std::span<const uint8_t> obus,
               Track* describe) -> std::optional<std::vector<uint8_t>> {
  std::vector<uint8_t> seq_obu;
  auto find_seq = [&](std::span<const uint8_t> data) -> bool {
    const auto list = splitObus(data);
    if (!list) return false;
    for (const ObuRef& o : *list) {
      if (o.type == AV1_OBU_SEQUENCE_HEADER) {
        seq_obu = withSizeField(data, o);
        return true;
      }
    }
    return false;
  };

  std::vector<uint8_t> record_head;
  if (extradata.size() >= 4 && extradata[0] == 0x81) {
    // An av1C record already: its configOBUs carry the sequence header to describe the track by.
    record_head.assign(extradata.begin(), extradata.begin() + 4);
    find_seq(extradata.subspan(4));
  } else if (!extradata.empty()) {
    find_seq(extradata);
  }
  if (seq_obu.empty() && !obus.empty()) find_seq(obus);
  if (seq_obu.empty()) {
    if (record_head.empty()) return std::nullopt;
    return std::vector<uint8_t>(extradata.begin(), extradata.end());
  }

  AV1ObuParser parser;
  parser.parse(seq_obu);
  const AV1SequenceHeader& seq = parser.sequenceHeader();
  if (!seq.valid) {
    if (record_head.empty()) return std::nullopt;
    return std::vector<uint8_t>(extradata.begin(), extradata.end());
  }
  const AV1ColorConfig& cc = seq.color_config;

  std::vector<uint8_t> out;
  out.push_back(0x81);
  out.push_back(static_cast<uint8_t>((seq.seq_profile & 7u) << 5 | (seq.seq_level_idx[0] & 0x1Fu)));
  out.push_back(static_cast<uint8_t>((seq.seq_tier[0] & 1u) << 7 |
                                     (cc.bit_depth > 8 ? 1u : 0u) << 6 |
                                     (cc.bit_depth == 12 ? 1u : 0u) << 5 |
                                     (cc.mono_chrome ? 1u : 0u) << 4 |
                                     (cc.subsampling_x & 1u) << 3 |
                                     (cc.subsampling_y & 1u) << 2 |
                                     (cc.chroma_sample_position & 3u)));
  // An existing record's initial_presentation_delay is kept; there is no way to derive it.
  out.push_back(record_head.empty() ? 0 : record_head[3]);
  out.insert(out.end(), seq_obu.begin(), seq_obu.end());

  if (describe) {
    auto& f = describe->format;
    f.profile = static_cast<OMProfile>(seq.seq_profile);
    f.level = seq.seq_level_idx[0];
    auto& v = f.video;
    if (!v.width) v.width = seq.max_frame_width;
    if (!v.height) v.height = seq.max_frame_height;
    if (cc.color_description_present_flag) {
      if (v.color_primaries == OM_PRIMARIES_UNKNOWN) v.color_primaries = color_codes::primariesFromCode(cc.color_primaries);
      if (v.transfer_char == OM_TRANSFER_UNKNOWN) v.transfer_char = color_codes::transferFromCode(cc.transfer_characteristics);
      if (v.color_space == OM_COLOR_SPACE_UNKNOWN) v.color_space = color_codes::colorSpaceFromMatrix(cc.matrix_coefficients);
    }
    if (v.color_range == OM_COLOR_RANGE_UNSPECIFIED) {
      v.color_range = cc.color_range ? OM_COLOR_RANGE_FULL : OM_COLOR_RANGE_LIMITED;
    }
  }
  return out;
}

// ==== VP8 / VP9 ================================================================================

namespace {

struct Vp9Header {
  uint8_t profile = 0;
  uint8_t bit_depth = 8;
  uint8_t color_space = 0;
  bool full_range = false;
  bool ss_x = true;
  bool ss_y = true;
  uint32_t width = 0;
  uint32_t height = 0;
};

auto parseVp9Keyframe(std::span<const uint8_t> frame) -> std::optional<Vp9Header> {
  if (frame.size() < 10) return std::nullopt;
  BitReader r(frame);
  if (r.readBits(2) != 2) return std::nullopt;
  Vp9Header h;
  const uint32_t low = r.readBit();
  const uint32_t high = r.readBit();
  h.profile = static_cast<uint8_t>((high << 1) | low);
  if (h.profile == 3) r.skipBits(1);
  if (r.readFlag()) return std::nullopt; // show_existing_frame
  if (r.readBit() != 0) return std::nullopt; // not a key frame
  r.skipBits(2);                               // show_frame, error_resilient_mode
  if (r.readBits(24) != 0x498342) return std::nullopt;
  if (h.profile >= 2) h.bit_depth = r.readFlag() ? 12 : 10;
  h.color_space = static_cast<uint8_t>(r.readBits(3));
  if (h.color_space != 7) {
    h.full_range = r.readFlag();
    if (h.profile == 1 || h.profile == 3) {
      h.ss_x = r.readFlag();
      h.ss_y = r.readFlag();
      r.skipBits(1);
    }
  } else {
    h.full_range = true;
    if (h.profile == 1 || h.profile == 3) {
      h.ss_x = h.ss_y = false;
      r.skipBits(1);
    }
  }
  h.width = r.readBits(16) + 1;
  h.height = r.readBits(16) + 1;
  if (!r.ok()) return std::nullopt;
  return h;
}

// VP9 levels, from the picture size and the luma sample rate.
auto vp9Level(uint32_t width, uint32_t height, double fps) -> uint8_t {
  struct Level {
    uint8_t level;
    uint64_t picture_size;
    double sample_rate;
  };
  static constexpr Level LEVELS[] = {
      {10, 36864, 829440},        {11, 73728, 2764800},       {20, 122880, 4608000},
      {21, 245760, 9216000},      {30, 552960, 20736000},     {31, 983040, 36864000},
      {40, 2228224, 83558400},    {41, 2228224, 160432128},   {50, 8912896, 311951360},
      {51, 8912896, 588251136},   {52, 8912896, 1176502272},  {60, 35651584, 1176502272},
      {61, 35651584, 2353004544}, {62, 35651584, 4706009088},
  };
  const uint64_t picture = static_cast<uint64_t>(width) * height;
  const double rate = static_cast<double>(picture) * (fps > 0 ? fps : 30.0);
  for (const Level& l : LEVELS) {
    if (picture <= l.picture_size && rate <= l.sample_rate) return l.level;
  }
  return 62;
}

auto vp9MatrixCode(uint8_t color_space) -> uint8_t {
  switch (color_space) {
    case 1: return 6;  // BT.601
    case 2: return 1;  // BT.709
    case 3: return 6;  // SMPTE 170M
    case 4: return 7;  // SMPTE 240M
    case 5: return 9;  // BT.2020
    case 7: return 0;  // sRGB: identity
    default: return 2; // unspecified
  }
}

} // namespace

auto buildVpcC(const Track& track, std::span<const uint8_t> extradata,
               std::span<const uint8_t> keyframe) -> std::vector<uint8_t> {
  BoxWriter w;
  w.u8(1); // version 1
  w.u24(0);
  // The demuxer hands out vpcC from `profile` on; a whole body with its version is also taken.
  if (extradata.size() >= 8 && extradata[0] <= 3) {
    w.bytes(extradata);
    if (extradata.size() < 10) w.zeros(10 - extradata.size());
    return w.take();
  }
  if (extradata.size() >= 12 && extradata[0] == 1 && extradata[4] <= 3) {
    w.bytes(extradata.subspan(4));
    return w.take();
  }

  const auto& v = track.format.video;
  const bool vp8 = track.format.codec_id == OM_CODEC_VP8;
  std::optional<Vp9Header> h;
  if (!vp8) h = parseVp9Keyframe(keyframe);
  uint8_t profile = h ? h->profile : static_cast<uint8_t>(std::max<int>(track.format.profile, 0) & 3);
  if (vp8) profile = keyframe.empty() ? 0 : static_cast<uint8_t>((keyframe[0] >> 1) & 3);
  const uint8_t depth = h ? h->bit_depth : 8;
  uint8_t subsampling = 1; // 4:2:0 colocated with luma
  if (h) {
    if (h->ss_x && !h->ss_y) subsampling = 2;
    else if (!h->ss_x && !h->ss_y) subsampling = 3;
  }
  const bool full = v.color_range == OM_COLOR_RANGE_FULL || (h && h->full_range && v.color_range == OM_COLOR_RANGE_UNSPECIFIED);
  uint8_t matrix = v.color_space != OM_COLOR_SPACE_UNKNOWN ? static_cast<uint8_t>(color_codes::matrixFromColorSpace(v.color_space))
                                                           : (h ? vp9MatrixCode(h->color_space) : 2);
  uint8_t primaries = v.color_primaries != OM_PRIMARIES_UNKNOWN ? static_cast<uint8_t>(color_codes::codeFromPrimaries(v.color_primaries)) : 2;
  uint8_t transfer = v.transfer_char != OM_TRANSFER_UNKNOWN ? static_cast<uint8_t>(color_codes::codeFromTransfer(v.transfer_char)) : 2;
  if (primaries == 2 && transfer == 2) {
    if (matrix == 1) primaries = transfer = 1;
    else if (matrix == 6) primaries = transfer = 6;
  }
  const uint32_t width = v.width ? v.width : (h ? h->width : 0);
  const uint32_t height = v.height ? v.height : (h ? h->height : 0);

  w.u8(profile);
  w.u8(vp9Level(width, height, v.framerate.toDouble()));
  w.u8(static_cast<uint8_t>((depth & 0x0Fu) << 4 | (subsampling & 7u) << 1 | (full ? 1u : 0u)));
  w.u8(primaries);
  w.u8(transfer);
  w.u8(matrix);
  w.u16(0); // codecIntializationDataSize
  return w.take();
}

// ==== MPEG-4 Systems ===========================================================================

namespace {

// Expandable class size, in the four-byte form every reader accepts.
void descriptorHeader(BoxWriter& w, uint8_t tag, size_t size) {
  w.u8(tag);
  w.u8(static_cast<uint8_t>(0x80 | ((size >> 21) & 0x7F)));
  w.u8(static_cast<uint8_t>(0x80 | ((size >> 14) & 0x7F)));
  w.u8(static_cast<uint8_t>(0x80 | ((size >> 7) & 0x7F)));
  w.u8(static_cast<uint8_t>(size & 0x7F));
}

} // namespace

auto buildEsds(uint16_t es_id, uint8_t object_type, uint8_t stream_type,
               std::span<const uint8_t> dsi, uint32_t buffer_size, uint32_t max_bitrate,
               uint32_t avg_bitrate) -> std::vector<uint8_t> {
  const size_t dsi_size = dsi.empty() ? 0 : 5 + dsi.size();
  const size_t dcd_size = 13 + dsi_size;
  const size_t es_size = 3 + (5 + dcd_size) + (5 + 1);

  BoxWriter w;
  w.u32(0); // FullBox version 0
  descriptorHeader(w, 0x03, es_size);
  w.u16(es_id);
  w.u8(0); // no stream dependence, URL or OCR stream
  descriptorHeader(w, 0x04, dcd_size);
  w.u8(object_type);
  w.u8(static_cast<uint8_t>(stream_type << 2 | 1)); // upStream 0, reserved 1
  w.u24(std::min<uint32_t>(buffer_size, 0xFFFFFF));
  w.u32(max_bitrate);
  w.u32(avg_bitrate);
  if (!dsi.empty()) {
    descriptorHeader(w, 0x05, dsi.size());
    w.bytes(dsi);
  }
  descriptorHeader(w, 0x06, 1);
  w.u8(0x02); // SLConfigDescriptor predefined: reserved for MP4
  return w.take();
}

// ==== AAC ======================================================================================

namespace {
constexpr uint32_t AAC_RATES[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                  22050, 16000, 12000, 11025, 8000,  7350};
}

auto parseAdtsFrame(std::span<const uint8_t> d) -> std::optional<AdtsFrame> {
  if (d.size() < 7 || d[0] != 0xFF || (d[1] & 0xF6) != 0xF0) return std::nullopt;
  AdtsFrame f;
  const bool protection_absent = d[1] & 1;
  const uint8_t profile = d[2] >> 6;
  const uint8_t sf = (d[2] >> 2) & 0x0F;
  const uint8_t ch = static_cast<uint8_t>(((d[2] & 1) << 2) | (d[3] >> 6));
  f.frame_size = static_cast<size_t>(((d[3] & 3u) << 11) | (d[4] << 3) | (d[5] >> 5));
  f.raw_blocks = (d[6] & 3u) + 1;
  f.header_size = protection_absent ? 7 : 9;
  if (sf >= std::size(AAC_RATES) || f.frame_size < f.header_size || f.frame_size > d.size()) return std::nullopt;
  const uint8_t aot = profile + 1;
  f.audio_specific_config[0] = static_cast<uint8_t>(aot << 3 | sf >> 1);
  f.audio_specific_config[1] = static_cast<uint8_t>((sf & 1) << 7 | ch << 3);
  f.sample_rate = AAC_RATES[sf];
  f.channels = ch == 7 ? 8 : ch;
  return f;
}

auto synthesizeAudioSpecificConfig(const Track& track) -> std::vector<uint8_t> {
  uint32_t aot = 2;
  switch (track.format.profile) {
    case OM_PROFILE_AAC_MAIN: aot = 1; break;
    case OM_PROFILE_AAC_SSR: aot = 3; break;
    case OM_PROFILE_AAC_LTP: aot = 4; break;
    case OM_PROFILE_AAC_LD: aot = 23; break;
    case OM_PROFILE_AAC_ELD: aot = 39; break;
    default: aot = 2; break;
  }
  const uint32_t rate = track.format.audio.sample_rate;
  uint32_t sf = 0xF;
  for (uint32_t i = 0; i < std::size(AAC_RATES); ++i) {
    if (AAC_RATES[i] == rate) sf = i;
  }
  uint32_t channels = track.format.audio.channels;
  uint32_t ch_config = channels <= 6 ? channels : (channels == 8 ? 7 : 0);

  std::vector<uint8_t> out;
  BitWriter bw(out);
  if (aot >= 31) {
    bw.bits(31, 5).bits(aot - 32, 6);
  } else {
    bw.bits(aot, 5);
  }
  bw.bits(sf, 4);
  if (sf == 0xF) bw.bits(rate & 0xFFFFFF, 24);
  bw.bits(ch_config, 4);
  bw.bits(0, 3); // GASpecificConfig: frameLengthFlag, dependsOnCoreCoder, extensionFlag
  bw.align().flush();
  return out;
}

// ==== Opus =====================================================================================

auto buildDops(std::span<const uint8_t> e, uint32_t channels, int32_t pre_skip)
    -> std::optional<std::vector<uint8_t>> {
  if (e.size() >= 19 && std::memcmp(e.data(), "OpusHead", 8) == 0) {
    const uint8_t ch = e[9];
    const uint8_t family = e[18];
    if (family != 0 && e.size() < 21u + ch) return std::nullopt;
    BoxWriter w;
    w.u8(0); // Version
    w.u8(ch);
    w.u16(load_u16_le(e.data() + 10));
    w.u32(load_u32_le(e.data() + 12));
    w.u16(load_u16_le(e.data() + 16));
    w.u8(family);
    if (family != 0) w.bytes(e.subspan(19, 2 + ch));
    return w.take();
  }
  if (e.size() >= 11 && e[0] == 0) return std::vector<uint8_t>(e.begin(), e.end());
  if (channels < 1 || channels > 2) return std::nullopt;
  BoxWriter w;
  w.u8(0);
  w.u8(static_cast<uint8_t>(channels));
  w.u16(static_cast<uint16_t>(pre_skip >= 0 ? pre_skip : 312));
  w.u32(48000);
  w.u16(0);
  w.u8(0);
  return w.take();
}

auto opusPacketSamples(std::span<const uint8_t> p) -> uint32_t {
  if (p.empty()) return 0;
  const uint8_t toc = p[0];
  const uint32_t config = toc >> 3;
  uint32_t frame = 0;
  if (config < 12) {
    static constexpr uint32_t SILK[] = {480, 960, 1920, 2880};
    frame = SILK[config & 3];
  } else if (config < 16) {
    frame = (config & 1) ? 960 : 480;
  } else {
    static constexpr uint32_t CELT[] = {120, 240, 480, 960};
    frame = CELT[config & 3];
  }
  uint32_t frames = 1;
  switch (toc & 3) {
    case 0: frames = 1; break;
    case 1:
    case 2: frames = 2; break;
    default: frames = p.size() >= 2 ? (p[1] & 0x3Fu) : 0; break;
  }
  return frame * frames;
}

// ==== FLAC =====================================================================================

auto flacFrameSamples(std::span<const uint8_t> f) -> uint32_t {
  if (f.size() < 5 || f[0] != 0xFF || (f[1] & 0xFE) != 0xF8) return 0;
  const uint32_t code = f[2] >> 4;
  if (code == 1) return 192;
  if (code >= 2 && code <= 5) return 576u << (code - 2);
  if (code >= 8) return 256u << (code - 8);
  if (code != 6 && code != 7) return 0;
  // The coded frame or sample number, UTF-8 style, comes before the explicit block size.
  size_t pos = 4;
  const uint8_t lead = f[pos];
  size_t extra = 0;
  if ((lead & 0x80) == 0) extra = 0;
  else if ((lead & 0xE0) == 0xC0) extra = 1;
  else if ((lead & 0xF0) == 0xE0) extra = 2;
  else if ((lead & 0xF8) == 0xF0) extra = 3;
  else if ((lead & 0xFC) == 0xF8) extra = 4;
  else if ((lead & 0xFE) == 0xFC) extra = 5;
  else if (lead == 0xFE) extra = 6;
  pos += 1 + extra;
  if (code == 6) return pos < f.size() ? f[pos] + 1u : 0u;
  return pos + 1 < f.size() ? load_u16_be(f.data() + pos) + 1u : 0u;
}

auto buildDfla(std::span<const uint8_t> e, std::span<const uint8_t> first_frame,
               Track* describe) -> std::optional<std::vector<uint8_t>> {
  struct Block {
    uint8_t type;
    std::span<const uint8_t> body;
  };
  std::vector<Block> blocks;
  std::vector<uint8_t> synthesized;

  if (e.size() == 34) {
    blocks.push_back({0, e});
  } else {
    std::span<const uint8_t> rest = e;
    if (rest.size() >= 4 && std::memcmp(rest.data(), "fLaC", 4) == 0) rest = rest.subspan(4);
    while (rest.size() >= 4) {
      const uint8_t type = rest[0] & 0x7F;
      const uint32_t len = load_u24_be(rest.data() + 1);
      if (len > rest.size() - 4) break;
      blocks.push_back({type, rest.subspan(4, len)});
      const bool last = rest[0] & 0x80;
      rest = rest.subspan(4 + len);
      if (last) break;
    }
  }

  if (blocks.empty() || blocks.front().type != 0 || blocks.front().body.size() != 34) {
    if (!describe) return std::nullopt;
    // STREAMINFO from what is known; zero frame sizes, total and MD5 mean unknown.
    const auto& a = describe->format.audio;
    const uint32_t block = flacFrameSamples(first_frame);
    if (!a.sample_rate || !a.channels || !a.bit_depth || !block) return std::nullopt;
    synthesized.resize(34);
    store_u16_be(synthesized.data(), static_cast<uint16_t>(block));
    store_u16_be(synthesized.data() + 2, static_cast<uint16_t>(block));
    const uint64_t packed = (static_cast<uint64_t>(a.sample_rate) << 44) |
                            (static_cast<uint64_t>(a.channels - 1) << 41) |
                            (static_cast<uint64_t>(a.bit_depth - 1) << 36);
    store_u64_be(synthesized.data() + 10, packed);
    blocks.clear();
    blocks.push_back({0, synthesized});
  }

  if (describe) {
    const uint8_t* si = blocks.front().body.data();
    const uint32_t packed = load_u32_be(si + 10);
    auto& a = describe->format.audio;
    if (packed >> 12) a.sample_rate = packed >> 12;
    a.channels = ((packed >> 9) & 7u) + 1;
    a.bit_depth = ((packed >> 4) & 0x1Fu) + 1;
  }

  // Padding is the one block with no business in a sample entry.
  std::erase_if(blocks, [](const Block& b) { return b.type == 1; });
  BoxWriter w;
  w.u32(0); // FullBox version 0
  for (size_t i = 0; i < blocks.size(); ++i) {
    const bool last = i + 1 == blocks.size();
    w.u8(static_cast<uint8_t>((last ? 0x80 : 0) | blocks[i].type));
    w.u24(static_cast<uint32_t>(blocks[i].body.size()));
    w.bytes(blocks[i].body);
  }
  return w.take();
}

// ==== ALAC =====================================================================================

auto buildAlacConfig(std::span<const uint8_t> e, Track* describe) -> std::optional<std::vector<uint8_t>> {
  std::span<const uint8_t> config;
  if (e.size() >= 36 && std::memcmp(e.data() + 4, "alac", 4) == 0) config = e.subspan(12, 24);
  else if (e.size() == 28) config = e.subspan(4, 24);
  else if (e.size() >= 24) config = e.first(24);
  if (config.empty()) return std::nullopt;

  if (describe) {
    auto& a = describe->format.audio;
    a.bit_depth = config[5];
    a.channels = config[9];
    if (const uint32_t rate = load_u32_be(config.data() + 20)) a.sample_rate = rate;
  }
  BoxWriter w;
  w.u32(0);
  w.bytes(config);
  return w.take();
}

// ==== AC-3 / E-AC-3 ============================================================================

namespace {

constexpr uint16_t AC3_BITRATES[] = {32, 40, 48, 56, 64, 80, 96, 112, 128, 160,
                                     192, 224, 256, 320, 384, 448, 512, 576, 640};
constexpr uint8_t AC3_CHANNELS[] = {2, 1, 2, 3, 3, 4, 4, 5};
constexpr uint32_t AC3_RATES[] = {48000, 44100, 32000};

struct Ac3Header {
  uint8_t fscod = 0;
  uint8_t frmsizecod = 0;
  uint8_t bsid = 0;
  uint8_t bsmod = 0;
  uint8_t acmod = 0;
  uint8_t lfeon = 0;
};

auto parseAc3(std::span<const uint8_t> f) -> std::optional<Ac3Header> {
  if (f.size() < 8 || f[0] != 0x0B || f[1] != 0x77) return std::nullopt;
  Ac3Header h;
  h.fscod = f[4] >> 6;
  h.frmsizecod = f[4] & 0x3F;
  h.bsid = f[5] >> 3;
  h.bsmod = f[5] & 7;
  if (h.bsid > 10 || h.fscod == 3) return std::nullopt;
  BitReader r(f.subspan(6));
  h.acmod = static_cast<uint8_t>(r.readBits(3));
  if ((h.acmod & 1) && h.acmod != 1) r.skipBits(2);
  if (h.acmod & 4) r.skipBits(2);
  if (h.acmod == 2) r.skipBits(2);
  h.lfeon = static_cast<uint8_t>(r.readBit());
  return h;
}

struct Eac3Frame {
  uint8_t strmtyp = 0;
  uint8_t substreamid = 0;
  size_t size = 0;
  uint8_t fscod = 0;
  uint8_t fscod2 = 0;
  uint32_t blocks = 6;
  uint8_t acmod = 0;
  uint8_t lfeon = 0;
  uint8_t bsid = 0;
  uint16_t chanmap = 0;
  bool has_chanmap = false;
  uint32_t sample_rate = 0;
};

auto parseEac3(std::span<const uint8_t> f) -> std::optional<Eac3Frame> {
  if (f.size() < 6 || f[0] != 0x0B || f[1] != 0x77) return std::nullopt;
  if ((f[5] >> 3) <= 10) return std::nullopt; // an AC-3 frame
  BitReader r(f.subspan(2));
  Eac3Frame h;
  h.strmtyp = static_cast<uint8_t>(r.readBits(2));
  h.substreamid = static_cast<uint8_t>(r.readBits(3));
  h.size = (r.readBits(11) + 1u) * 2u;
  h.fscod = static_cast<uint8_t>(r.readBits(2));
  if (h.fscod == 3) {
    h.fscod2 = static_cast<uint8_t>(r.readBits(2));
    h.blocks = 6;
    static constexpr uint32_t HALF[] = {24000, 22050, 16000, 0};
    h.sample_rate = HALF[h.fscod2];
  } else {
    static constexpr uint32_t BLOCKS[] = {1, 2, 3, 6};
    h.blocks = BLOCKS[r.readBits(2)];
    h.sample_rate = AC3_RATES[h.fscod];
  }
  h.acmod = static_cast<uint8_t>(r.readBits(3));
  h.lfeon = static_cast<uint8_t>(r.readBit());
  h.bsid = static_cast<uint8_t>(r.readBits(5));
  r.skipBits(5); // dialnorm
  if (r.readFlag()) r.skipBits(8);
  if (h.acmod == 0) {
    r.skipBits(5);
    if (r.readFlag()) r.skipBits(8);
  }
  if (h.strmtyp == 1 && r.readFlag()) {
    h.chanmap = static_cast<uint16_t>(r.readBits(16));
    h.has_chanmap = true;
  }
  if (!r.ok() || h.size > f.size() || h.sample_rate == 0) return std::nullopt;
  return h;
}

// chan_loc of dec3 from a dependent substream's chanmap: the locations past the five main
// channels and the LFE, in ETSI TS 102 366 order.
auto chanLocFromChanmap(uint16_t chanmap) -> uint16_t {
  auto bit = [&](int index) { return (chanmap >> (15 - index)) & 1u; };
  uint16_t loc = 0;
  for (int j = 0; j < 8; ++j) loc |= static_cast<uint16_t>(bit(5 + j) << j);
  loc |= static_cast<uint16_t>(bit(14) << 8);
  return loc;
}

auto chanLocChannels(uint16_t loc) -> uint32_t {
  static constexpr uint8_t PER_BIT[] = {2, 2, 1, 1, 2, 2, 2, 1, 1};
  uint32_t n = 0;
  for (int i = 0; i < 9; ++i) {
    if (loc & (1u << i)) n += PER_BIT[i];
  }
  return n;
}

} // namespace

auto buildDac3(std::span<const uint8_t> frame, Track* describe) -> std::optional<std::vector<uint8_t>> {
  const auto h = parseAc3(frame);
  if (!h) return std::nullopt;
  std::vector<uint8_t> out;
  BitWriter bw(out);
  bw.bits(h->fscod, 2).bits(h->bsid, 5).bits(h->bsmod, 3).bits(h->acmod, 3).bits(h->lfeon, 1);
  bw.bits(h->frmsizecod >> 1, 5).bits(0, 5);
  bw.flush();
  if (describe) {
    auto& a = describe->format.audio;
    a.sample_rate = AC3_RATES[h->fscod];
    a.channels = AC3_CHANNELS[h->acmod] + h->lfeon;
    if ((h->frmsizecod >> 1) < std::size(AC3_BITRATES)) {
      describe->bitrate = AC3_BITRATES[h->frmsizecod >> 1] * 1000u;
    }
  }
  return out;
}

auto eac3AccessUnitSamples(std::span<const uint8_t> au) -> uint32_t {
  if (const auto h = parseEac3(au)) return h->blocks * 256u;
  if (parseAc3(au)) return 1536;
  return 0;
}

auto buildDec3(std::span<const uint8_t> au, Track* describe) -> std::optional<std::vector<uint8_t>> {
  struct Independent {
    Eac3Frame frame;
    uint8_t num_dep_sub = 0;
    uint16_t chan_loc = 0;
  };
  std::vector<Independent> independents;
  uint64_t bits_per_second = 0;

  size_t pos = 0;
  while (pos + 6 <= au.size()) {
    const auto f = parseEac3(au.subspan(pos));
    if (!f) break;
    bits_per_second += static_cast<uint64_t>(f->size) * 8u * f->sample_rate / (f->blocks * 256u);
    if (f->strmtyp == 1) {
      if (!independents.empty()) {
        auto& parent = independents.back();
        ++parent.num_dep_sub;
        parent.chan_loc |= f->has_chanmap ? chanLocFromChanmap(f->chanmap) : 0;
      }
    } else if (independents.size() < 8) {
      // A repeat of substream 0 starts the next access unit.
      if (!independents.empty() && f->substreamid == 0) break;
      independents.push_back({*f});
    }
    pos += f->size;
  }
  if (independents.empty()) return std::nullopt;

  std::vector<uint8_t> out;
  BitWriter bw(out);
  bw.bits(static_cast<uint32_t>(std::min<uint64_t>(bits_per_second / 1000, 0x1FFF)), 13);
  bw.bits(static_cast<uint32_t>(independents.size() - 1), 3);
  for (const Independent& ind : independents) {
    bw.bits(ind.frame.fscod == 3 ? 3 : ind.frame.fscod, 2);
    bw.bits(ind.frame.bsid, 5);
    bw.bits(0, 1);  // reserved
    bw.bits(0, 1);  // asvc
    bw.bits(0, 3);  // bsmod
    bw.bits(ind.frame.acmod, 3);
    bw.bits(ind.frame.lfeon, 1);
    bw.bits(0, 3);  // reserved
    bw.bits(ind.num_dep_sub, 4);
    if (ind.num_dep_sub > 0) bw.bits(ind.chan_loc & 0x1FFu, 9);
    else bw.bits(0, 1);
  }
  bw.align().flush();

  if (describe) {
    const Independent& main = independents.front();
    auto& a = describe->format.audio;
    a.sample_rate = main.frame.sample_rate;
    a.channels = AC3_CHANNELS[main.frame.acmod] + main.frame.lfeon + chanLocChannels(main.chan_loc);
    describe->bitrate = static_cast<uint32_t>(std::min<uint64_t>(bits_per_second, UINT32_MAX));
  }
  return out;
}

// ==== TrueHD ===================================================================================

auto buildDmlp(std::span<const uint8_t> au, Track* describe) -> std::optional<std::vector<uint8_t>> {
  const auto info = truehd::readMajorSync(au);
  if (!info) return std::nullopt;
  // peak_data_rate, as the major sync carries it, sits 14 bytes into the major sync that follows
  // the 4-byte access unit header.
  const uint16_t peak = au.size() >= 20 ? static_cast<uint16_t>(load_u16_be(au.data() + 18) & 0x7FFF) : 0;
  BoxWriter w;
  w.u32(info->format_info);
  w.u16(static_cast<uint16_t>(peak << 1));
  w.u32(0);
  if (describe) {
    auto& a = describe->format.audio;
    a.sample_rate = info->sample_rate;
    if (info->channels) a.channels = info->channels;
    if (info->peak_bitrate) describe->bitrate = info->peak_bitrate;
  }
  return w.take();
}

auto truehdUnitSamples(std::span<const uint8_t> au, uint32_t sample_rate) -> uint32_t {
  if (const auto info = truehd::readMajorSync(au)) return info->samples_per_unit;
  if (!sample_rate) return 0;
  return 40u * (sample_rate >= 176400 ? 4u : sample_rate >= 88200 ? 2u : 1u);
}

// ==== DTS ======================================================================================

namespace {

struct DtsCore {
  uint32_t samples = 0;
  uint32_t frame_size = 0;
  uint32_t sample_rate = 0;
  uint32_t bitrate = 0;
  uint8_t amode = 0;
  uint8_t lfe = 0;
  uint8_t pcm_bits = 16;
};

auto parseDtsCore(std::span<const uint8_t> f) -> std::optional<DtsCore> {
  if (f.size() < 16 || load_u32_be(f.data()) != 0x7FFE8001u) return std::nullopt;
  BitReader r(f.subspan(4));
  DtsCore c;
  r.skipBits(1 + 5);          // ftype, deficit sample count
  const bool cpf = r.readFlag();
  c.samples = (r.readBits(7) + 1) * 32u;
  c.frame_size = r.readBits(14) + 1;
  c.amode = static_cast<uint8_t>(r.readBits(6));
  static constexpr uint32_t RATES[] = {0, 8000, 16000, 32000, 0, 0, 11025, 22050,
                                       44100, 0, 0, 12000, 24000, 48000, 0, 0};
  c.sample_rate = RATES[r.readBits(4)];
  static constexpr uint32_t KBPS[] = {32, 56, 64, 96, 112, 128, 192, 224, 256, 320, 384,
                                      448, 512, 576, 640, 768, 960, 1024, 1152, 1280, 1344,
                                      1408, 1411, 1472, 1536, 0, 0, 0, 0, 0, 0, 0};
  c.bitrate = KBPS[r.readBits(5)] * 1000u;
  r.skipBits(1 + 1 + 1 + 1 + 1 + 3 + 1 + 1); // fixed..aspf
  c.lfe = static_cast<uint8_t>(r.readBits(2) ? 1 : 0);
  r.skipBits(1); // hflag
  if (cpf) r.skipBits(16);
  r.skipBits(1 + 4 + 2); // filts, vernum, chist
  switch (r.readBits(3)) {
    case 0: case 1: c.pcm_bits = 16; break;
    case 2: case 3: c.pcm_bits = 20; break;
    case 5: case 6: c.pcm_bits = 24; break;
    default: c.pcm_bits = 16; break;
  }
  if (!r.ok() || !c.sample_rate) return std::nullopt;
  return c;
}

auto dtsChannelLayout(uint8_t amode, uint8_t lfe) -> uint16_t {
  // DTS ChannelLayout bits: C, L/R, Ls/Rs, LFE1, Cs, ...
  static constexpr uint16_t LAYOUTS[] = {
      0x0001,          // mono
      0x0002,          // dual mono
      0x0002,          // stereo
      0x0002,          // sum-difference
      0x0002,          // Lt/Rt
      0x0003,          // C L R
      0x0012,          // L R Cs
      0x0013,          // C L R Cs
      0x0006,          // L R Ls Rs
      0x0007,          // C L R Ls Rs
  };
  uint16_t layout = amode < std::size(LAYOUTS) ? LAYOUTS[amode] : 0;
  if (lfe) layout |= 0x0008;
  return layout;
}

} // namespace

auto dtsFrameSamples(std::span<const uint8_t> frame) -> uint32_t {
  if (const auto c = parseDtsCore(frame)) return c->samples;
  return 0;
}

auto buildDdts(std::span<const uint8_t> frame, const Track& track, Track* describe)
    -> std::optional<std::vector<uint8_t>> {
  const auto core = parseDtsCore(frame);
  const uint32_t rate = core ? core->sample_rate : track.format.audio.sample_rate;
  const uint32_t bitrate = track.bitrate ? track.bitrate : (core ? core->bitrate : 0);
  const uint8_t depth = core ? core->pcm_bits : static_cast<uint8_t>(track.format.audio.bit_depth ? track.format.audio.bit_depth : 16);
  const uint32_t samples = core ? core->samples : 512;
  uint32_t duration_code = 0;
  for (uint32_t s = 512; s < samples && duration_code < 3; s <<= 1) ++duration_code;

  std::vector<uint8_t> out;
  BitWriter bw(out);
  bw.bits(rate, 32).bits(bitrate, 32).bits(bitrate, 32).bits(depth, 8);
  bw.bits(duration_code, 2);
  bw.bits(core && track.format.profile == OM_PROFILE_DTS ? 1 : 0, 5); // StreamConstruction
  bw.bits(core ? core->lfe : 0, 1);
  bw.bits(core && core->amode < 16 ? core->amode : 0, 6);
  bw.bits(core ? std::min<uint32_t>(core->frame_size - 1, 0x3FFF) : 0, 14);
  bw.bits(0, 1);  // StereoDownmix
  bw.bits(0, 3);  // RepresentationType
  bw.bits(core ? dtsChannelLayout(core->amode, core->lfe) : 0, 16);
  bw.bits(0, 1).bits(0, 1).bits(0, 1).bits(0, 5);
  bw.flush();

  if (describe && core) {
    auto& a = describe->format.audio;
    a.sample_rate = core->sample_rate;
    a.bit_depth = core->pcm_bits;
  }
  return out;
}

// ==== MPEG audio ===============================================================================

auto mpegAudioFrameSamples(std::span<const uint8_t> f, uint32_t* sample_rate) -> uint32_t {
  if (f.size() < 4 || f[0] != 0xFF || (f[1] & 0xE0) != 0xE0) return 0;
  const uint8_t version = (f[1] >> 3) & 3; // 3 MPEG-1, 2 MPEG-2, 0 MPEG-2.5
  const uint8_t layer = (f[1] >> 1) & 3;   // 3 Layer I, 2 Layer II, 1 Layer III
  const uint8_t rate_index = (f[2] >> 2) & 3;
  if (version == 1 || layer == 0 || rate_index == 3) return 0;
  static constexpr uint32_t RATES[] = {44100, 48000, 32000};
  if (sample_rate) {
    uint32_t rate = RATES[rate_index];
    if (version == 2) rate /= 2;
    if (version == 0) rate /= 4;
    *sample_rate = rate;
  }
  if (layer == 3) return 384;
  if (layer == 2) return 1152;
  return version == 3 ? 1152 : 576;
}

// ==== MPEG-1/2/4 visual ========================================================================

auto mpegVideoConfig(OMCodecId codec, std::span<const uint8_t> keyframe) -> std::vector<uint8_t> {
  // Start codes that end the configuration: a VOP or GOV for MPEG-4 Part 2, a picture or GOP for
  // MPEG-1/2.
  const bool mpeg4 = codec == OM_CODEC_MPEG4;
  for (size_t i = 0; i + 3 < keyframe.size(); ++i) {
    if (keyframe[i] != 0 || keyframe[i + 1] != 0 || keyframe[i + 2] != 1) continue;
    const uint8_t code = keyframe[i + 3];
    const bool stop = mpeg4 ? (code == 0xB6 || code == 0xB3) : (code == 0x00 || code == 0xB8);
    if (stop) return {keyframe.begin(), keyframe.begin() + static_cast<ptrdiff_t>(i)};
  }
  return {};
}

} // namespace openmedia::bmff
