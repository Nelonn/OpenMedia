#pragma once

// Codec configuration for ISO BMFF sample entries, derived from whatever the caller has: a
// configuration record, Annex-B parameter sets, or nothing but the first frames of the stream.
// Builders return box bodies, everything after the 8-byte box header, version and flags included
// for full boxes.

#include <openmedia/codec_defs.h>
#include <openmedia/track.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace openmedia::bmff {

// ---- NAL unit streams (H.264, HEVC, VVC) -----------------------------------------------------

enum class NalCodec : uint8_t { AVC, HEVC, VVC };

enum class NalRole : uint8_t {
  VCL,
  VPS,
  SPS,
  PPS,
  SPS_EXT, // AVC sequence parameter set extension
  APS,     // VVC adaptation parameter set
  DCI,     // VVC decoding capability information
  OPI,     // VVC operating point information
  AUD,
  PREFIX_SEI,
  SUFFIX_SEI,
  FILLER,
  END_OF_SEQUENCE,
  END_OF_STREAM,
  OTHER,
};

struct NalUnitRef {
  size_t prefix_offset = 0; // where its start code or length prefix begins in the payload
  size_t prefix_size = 0;   // bytes of start code or length prefix
  std::span<const uint8_t> nal;
};

// The NAL units of a payload, Annex-B or length prefixed. `length_size` is the prefix width a
// configuration record announced, 0 when there was none; a payload whose prefixes do not tile it
// exactly is read as Annex-B.
auto splitNalUnits(std::span<const uint8_t> payload, uint8_t length_size) -> std::vector<NalUnitRef>;

// Whether a payload is length prefixed with `length_size` byte prefixes that tile it exactly.
auto tilesAsLengthPrefixed(std::span<const uint8_t> payload, uint8_t length_size) -> bool;

auto nalUnitType(NalCodec codec, std::span<const uint8_t> nal) -> uint8_t;
auto nalRole(NalCodec codec, uint8_t type) -> NalRole;
// The id a parameter set is referred to by, -1 when there is none to read.
auto parameterSetId(NalCodec codec, NalRole role, std::span<const uint8_t> nal) -> int32_t;

inline auto isParameterSet(NalRole role) -> bool {
  return role == NalRole::VPS || role == NalRole::SPS || role == NalRole::PPS ||
         role == NalRole::SPS_EXT || role == NalRole::DCI || role == NalRole::OPI;
}

// What sdtp and trun sample flags say about a sample, from its NAL unit headers.
struct SampleDependency {
  uint8_t is_leading = 0;            // 0 unknown, 1 leading with dependency, 2 not leading, 3 leading without
  uint8_t depends_on = 0;            // 0 unknown, 1 depends on others, 2 does not (intra)
  uint8_t is_depended_on = 0;        // 0 unknown, 1 others may depend on it, 2 disposable
  uint8_t has_redundancy = 0;        // 0 unknown
};

auto nalSampleDependency(NalCodec codec, std::span<const NalUnitRef> units, bool sync) -> SampleDependency;

// Parameter sets keyed by kind and id, in the order a configuration record lists them.
class ParameterSets {
public:
  // false when an existing set of that id has other content.
  auto compatible(NalRole role, int32_t id, std::span<const uint8_t> nal) const -> bool;
  auto contains(NalRole role, int32_t id, std::span<const uint8_t> nal) const -> bool;
  void put(NalRole role, int32_t id, std::span<const uint8_t> nal);
  void addDeclarativeSei(std::span<const uint8_t> nal);

  auto empty() const -> bool { return sets_.empty(); }
  auto has(NalRole role) const -> bool;
  auto list(NalRole role) const -> std::vector<std::span<const uint8_t>>;
  auto seis() const -> const std::vector<std::vector<uint8_t>>& { return sei_; }

  auto operator==(const ParameterSets& other) const -> bool = default;

private:
  std::map<std::pair<uint8_t, int32_t>, std::vector<uint8_t>> sets_;
  std::vector<std::vector<uint8_t>> sei_;
};

// Fills `sets` from a track's extradata, a configuration record or Annex-B. Returns the length
// prefix width the record announced, 0 for Annex-B or nothing usable.
auto parameterSetsFromExtradata(NalCodec codec, std::span<const uint8_t> extradata,
                                ParameterSets& sets) -> uint8_t;

// Adds every parameter set and declarative SEI found in one access unit.
void collectParameterSets(NalCodec codec, std::span<const NalUnitRef> units, ParameterSets& sets);

struct VideoGeometry {
  uint32_t width = 0;
  uint32_t height = 0;
  uint8_t chroma_format_idc = 1;
  uint8_t bit_depth_luma = 8;
  uint8_t bit_depth_chroma = 8;
  OMProfile profile = OM_PROFILE_NONE;
  int32_t level = 0;
};

// Decoder configuration records (avcC, hvcC, and vvcC including its FullBox header). Empty when
// the sets lack what the record has to describe.
auto buildAvcC(const ParameterSets& sets) -> std::optional<std::vector<uint8_t>>;
auto buildHvcC(const ParameterSets& sets, bool complete) -> std::optional<std::vector<uint8_t>>;
auto buildVvcC(const ParameterSets& sets, bool complete) -> std::optional<std::vector<uint8_t>>;
// Picture size and depth as the sequence parameter set states them.
auto describeSps(NalCodec codec, const ParameterSets& sets) -> std::optional<VideoGeometry>;

// Fills in the level, bit depth and chroma format of a video track from its extradata.
void describeCodedVideo(Track& track);

// ---- AV1 ------------------------------------------------------------------------------------

// Drops temporal delimiters and padding, as AV1 in ISO BMFF requires. Empty when nothing is
// dropped, so the payload can go out as it came.
auto av1StripTemporalDelimiters(std::span<const uint8_t> payload) -> std::optional<std::vector<uint8_t>>;
// av1C from an existing record or from the sequence header OBU in `obus`.
auto buildAv1C(std::span<const uint8_t> extradata, std::span<const uint8_t> obus,
               Track* describe) -> std::optional<std::vector<uint8_t>>;

// ---- VP8 / VP9 ------------------------------------------------------------------------------

// vpcC version 1, from a keyframe and what the track already says.
auto buildVpcC(const Track& track, std::span<const uint8_t> extradata,
               std::span<const uint8_t> keyframe) -> std::vector<uint8_t>;

// ---- MPEG-4 Systems -------------------------------------------------------------------------

// ISO/IEC 14496-1 object type indications.
enum : uint8_t {
  OTI_MPEG4_VISUAL = 0x20,
  OTI_AAC = 0x40,
  OTI_MPEG2_VISUAL_MAIN = 0x61,
  OTI_MPEG2_AUDIO = 0x69,
  OTI_MPEG1_AUDIO = 0x6B,
  OTI_JPEG = 0x6C,
  OTI_PNG = 0x6D,
  OTI_VORBIS = 0xDD,
};
enum : uint8_t {
  STREAM_TYPE_VISUAL = 0x04,
  STREAM_TYPE_AUDIO = 0x05,
};

auto buildEsds(uint16_t es_id, uint8_t object_type, uint8_t stream_type,
               std::span<const uint8_t> decoder_specific_info, uint32_t buffer_size,
               uint32_t max_bitrate, uint32_t avg_bitrate) -> std::vector<uint8_t>;

// ---- AAC ------------------------------------------------------------------------------------

struct AdtsFrame {
  size_t header_size = 0;
  size_t frame_size = 0; // header included
  uint8_t audio_specific_config[2] = {};
  uint32_t sample_rate = 0;
  uint32_t channels = 0;
  uint32_t raw_blocks = 1;
};

auto parseAdtsFrame(std::span<const uint8_t> data) -> std::optional<AdtsFrame>;
// AudioSpecificConfig for a track that has none: from ADTS, else from rate, channels and profile.
auto synthesizeAudioSpecificConfig(const Track& track) -> std::vector<uint8_t>;

// ---- Other audio ----------------------------------------------------------------------------

// dOps from an `OpusHead` or a dOps body; synthesized for mono and stereo when there is neither.
auto buildDops(std::span<const uint8_t> extradata, uint32_t channels, int32_t pre_skip)
    -> std::optional<std::vector<uint8_t>>;
// Duration of an Opus packet, at 48 kHz, from its TOC.
auto opusPacketSamples(std::span<const uint8_t> packet) -> uint32_t;

// dfLa from bare STREAMINFO, `fLaC` and metadata blocks, or metadata blocks.
auto buildDfla(std::span<const uint8_t> extradata, std::span<const uint8_t> first_frame,
               Track* describe) -> std::optional<std::vector<uint8_t>>;
auto flacFrameSamples(std::span<const uint8_t> frame) -> uint32_t;

// The `alac` box body: FullBox header and the 24-byte ALACSpecificConfig.
auto buildAlacConfig(std::span<const uint8_t> extradata, Track* describe) -> std::optional<std::vector<uint8_t>>;

auto buildDac3(std::span<const uint8_t> frame, Track* describe) -> std::optional<std::vector<uint8_t>>;
auto buildDec3(std::span<const uint8_t> access_unit, Track* describe) -> std::optional<std::vector<uint8_t>>;
// Samples per E-AC-3 access unit; 1536 for AC-3.
auto eac3AccessUnitSamples(std::span<const uint8_t> access_unit) -> uint32_t;

auto buildDmlp(std::span<const uint8_t> access_unit, Track* describe) -> std::optional<std::vector<uint8_t>>;
auto truehdUnitSamples(std::span<const uint8_t> access_unit, uint32_t sample_rate) -> uint32_t;

auto buildDdts(std::span<const uint8_t> frame, const Track& track, Track* describe)
    -> std::optional<std::vector<uint8_t>>;
auto dtsFrameSamples(std::span<const uint8_t> frame) -> uint32_t;

// Samples per MPEG audio frame (MP1/MP2/MP3), 0 when `frame` does not start one.
auto mpegAudioFrameSamples(std::span<const uint8_t> frame, uint32_t* sample_rate = nullptr) -> uint32_t;

// ---- MPEG-1/2/4 visual ----------------------------------------------------------------------

// The configuration headers ahead of the first picture of a keyframe: VOS/VO/VOL for MPEG-4
// Part 2, the sequence header and its extensions for MPEG-2.
auto mpegVideoConfig(OMCodecId codec, std::span<const uint8_t> keyframe) -> std::vector<uint8_t>;

} // namespace openmedia::bmff
