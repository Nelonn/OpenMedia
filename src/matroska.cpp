#include <zlib.h>
#include <mkvmuxer/mkvmuxer.h>
#include <mkvmuxer/mkvwriter.h>
#include <mkvparser/mkvparser.h>
#include <mkvparser/mkvreader.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <bit>
#include <annexb.hpp>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <limits>
#include <map>
#include <bmff/codec_config.hpp>
#include <nal_config.hpp>
#include <optional>
#include <openmedia/audio.hpp>
#include <openmedia/format_api.hpp>
#include <openmedia/io.hpp>
#include <openmedia/log.hpp>
#include <openmedia/packet.hpp>
#include <openmedia/result.hpp>
#include <openmedia/track.hpp>
#include <openmedia/video.hpp>
#include <openmedia/metadata_keys.hpp>
#include <chrono>
#include <cstdio>
#include <span>
#include <util/color_codes.hpp>
#include <util/date_time.hpp>
#include <util/timescale.hpp>
#include <util/demuxer_base.hpp>
#include <util/io_util.hpp>
#include <util/language.hpp>
#include <util/loudness_tags.hpp>
#include <vector>

namespace openmedia {

// A frame rate read as a double (from FrameRate or 1e9 / DefaultDuration, whose whole nanoseconds
// round it): the common rate it is within 0.05 % of, else thousandths of a frame a second.
static auto matroskaFrameRate(double fps) -> Rational {
  static constexpr std::array<Rational, 22> COMMON {{
      {24000, 1001}, {24, 1}, {25, 1}, {30000, 1001}, {30, 1}, {48000, 1001}, {48, 1}, {50, 1},
      {60000, 1001}, {60, 1}, {72, 1}, {90, 1}, {96, 1}, {100, 1}, {120000, 1001}, {120, 1},
      {144, 1}, {165, 1}, {180, 1}, {240000, 1001}, {240, 1}, {15, 1}}};
  for (const Rational& r : COMMON) {
    const double v = static_cast<double>(r.num) / static_cast<double>(r.den);
    if (std::abs(fps - v) <= v * 0.0005) return r;
  }
  return Rational {static_cast<int32_t>(fps * 1000.0 + 0.5), 1000};
}

static constexpr uint64_t MKV_TRACK_ENTRY = 0xAE;
static constexpr uint64_t MKV_FLAG_DEFAULT = 0x88;
static constexpr uint64_t MKV_FLAG_FORCED = 0x55AA;

static constexpr uint64_t MKV_DATE_UTC = 0x4461;

static constexpr uint64_t MKV_TAG = 0x7373;
static constexpr uint64_t MKV_TARGETS = 0x63C0;
static constexpr uint64_t MKV_TARGET_TYPE_VALUE = 0x68CA;
static constexpr uint64_t MKV_TAG_TRACK_UID = 0x63C5;
static constexpr uint64_t MKV_SIMPLE_TAG = 0x67C8;
static constexpr uint64_t MKV_TAG_NAME = 0x45A3;
static constexpr uint64_t MKV_TAG_STRING = 0x4487;

static constexpr uint64_t MKV_CUES = 0x1C53BB6B;

static constexpr uint64_t MKV_TRACK_TYPE_SUBTITLE = 0x11;

static constexpr uint64_t MKV_CONTENT_ENCODINGS = 0x6D80;
static constexpr uint64_t MKV_CONTENT_ENCODING = 0x6240;
static constexpr uint64_t MKV_CONTENT_ENCODING_ORDER = 0x5031;
static constexpr uint64_t MKV_CONTENT_ENCODING_SCOPE = 0x5032;
static constexpr uint64_t MKV_CONTENT_COMPRESSION = 0x5034;
static constexpr uint64_t MKV_CONTENT_COMP_ALGO = 0x4254;
static constexpr uint64_t MKV_CONTENT_COMP_SETTINGS = 0x4255;
static constexpr uint64_t MKV_ATTACHMENTS = 0x1941A469;
static constexpr uint64_t MKV_ATTACHED_FILE = 0x61A7;
static constexpr uint64_t MKV_FILE_NAME = 0x466E;
static constexpr uint64_t MKV_FILE_MIME_TYPE = 0x4660;
static constexpr uint64_t MKV_FILE_DATA = 0x465C;

// TargetTypeValue 50 and above describe the album or movie rather than the
// individual track, which is what tells an ALBUM title from a TRACK title.
static constexpr uint64_t MKV_TARGET_TYPE_ALBUM = 50;
static constexpr uint64_t MKV_BLOCK_ADDITION_MAPPING = 0x41E4;
static constexpr uint64_t MKV_BLOCK_ADD_ID_VALUE = 0x41F0;
static constexpr uint64_t MKV_BLOCK_ADD_ID_TYPE = 0x41E7;
static constexpr uint64_t MKV_BLOCK_ADD_ID_EXTRA_DATA = 0x41ED;
static constexpr uint64_t MKV_BLOCK_ADD_ID_TYPE_DVCC = 0x64766343; // 'dvcC'
static constexpr uint64_t MKV_BLOCK_ADD_ID_TYPE_DVVC = 0x64767643; // 'dvvC'

struct EbmlElementView {
  uint64_t id = 0;
  uint64_t size = 0;
  size_t payload = 0;
  size_t end = 0;
};

static auto readEbmlVint(std::span<const uint8_t> data, size_t& pos, bool strip_marker) -> std::optional<uint64_t> {
  if (pos >= data.size()) return std::nullopt;

  const uint8_t first = data[pos];
  uint8_t marker = 0x80;
  size_t length = 1;
  while (length <= 8 && (first & marker) == 0) {
    marker >>= 1u;
    ++length;
  }
  if (length > 8 || pos + length > data.size()) return std::nullopt;

  uint64_t value = strip_marker ? (first & ~marker) : first;
  for (size_t i = 1; i < length; ++i) {
    value = (value << 8u) | data[pos + i];
  }

  pos += length;
  return value;
}

static auto nextEbmlElement(std::span<const uint8_t> data, size_t& pos) -> std::optional<EbmlElementView> {
  const auto id = readEbmlVint(data, pos, false);
  const auto size = readEbmlVint(data, pos, true);
  if (!id || !size) return std::nullopt;

  const size_t payload = pos;
  if (*size > data.size() - payload) return std::nullopt;
  const size_t end = payload + static_cast<size_t>(*size);
  pos = end;
  return EbmlElementView {.id = *id, .size = *size, .payload = payload, .end = end};
}

// The sample size of a PCM codec id, 0 for anything else.
static auto pcmBits(OMCodecId codec) -> uint32_t {
  switch (codec) {
    case OM_CODEC_PCM_U8: return 8;
    case OM_CODEC_PCM_S16LE:
    case OM_CODEC_PCM_S16BE: return 16;
    case OM_CODEC_PCM_S24LE:
    case OM_CODEC_PCM_S24BE: return 24;
    case OM_CODEC_PCM_S32LE:
    case OM_CODEC_PCM_S32BE:
    case OM_CODEC_PCM_F32LE: return 32;
    case OM_CODEC_PCM_F64LE: return 64;
    default: return 0;
  }
}

// A_PCM/INT/LIT, A_PCM/INT/BIG and A_PCM/FLOAT/IEEE come in as S16LE, S16BE and F32LE; the
// sample size is BitDepth's. 8-bit integer PCM is unsigned, as in WAV.
static auto pcmCodecOfDepth(OMCodecId codec, uint32_t bits) -> OMCodecId {
  if (codec == OM_CODEC_PCM_S16LE || codec == OM_CODEC_PCM_S16BE) {
    const bool big = codec == OM_CODEC_PCM_S16BE;
    switch (bits) {
      case 8: return OM_CODEC_PCM_U8;
      case 24: return big ? OM_CODEC_PCM_S24BE : OM_CODEC_PCM_S24LE;
      case 32: return big ? OM_CODEC_PCM_S32BE : OM_CODEC_PCM_S32LE;
      default: return codec;
    }
  }
  if (codec == OM_CODEC_PCM_F32LE && bits == 64) return OM_CODEC_PCM_F64LE;
  return codec;
}

// How many samples an audio frame decodes to, from what its codec states or always uses; 0 when
// that takes more than the frame. Opus counts at 48 kHz whatever the track's rate.
static auto audioFrameSamples(OMCodecId codec, std::span<const uint8_t> frame) -> uint32_t {
  switch (codec) {
    case OM_CODEC_AAC: return 1024;
    case OM_CODEC_AC3: return 1536;
    case OM_CODEC_EAC3: return bmff::eac3AccessUnitSamples(frame);
    case OM_CODEC_MP2:
    case OM_CODEC_MP3: return bmff::mpegAudioFrameSamples(frame);
    case OM_CODEC_OPUS: return bmff::opusPacketSamples(frame);
    case OM_CODEC_FLAC: return bmff::flacFrameSamples(frame);
    default: return 0;
  }
}

static auto readEbmlUInt(std::span<const uint8_t> data) -> std::optional<uint64_t> {
  if (data.empty() || data.size() > 8) return std::nullopt;
  uint64_t value = 0;
  for (const uint8_t b : data) value = (value << 8u) | b;
  return value;
}

static auto ebmlString(std::span<const uint8_t> data) -> std::string {
  // Matroska pads strings with trailing NULs rather than trimming the element.
  size_t size = data.size();
  while (size > 0 && data[size - 1] == 0) --size;
  return std::string(reinterpret_cast<const char*>(data.data()), size);
}

// EBML dates count nanoseconds from 2001-01-01T00:00:00 UTC and may be
// negative.
static auto ebmlDateToIso(std::span<const uint8_t> data) -> std::string {
  if (data.empty() || data.size() > 8) return {};

  int64_t nanoseconds = (data[0] & 0x80u) ? -1 : 0; // sign-extend
  for (const uint8_t b : data) nanoseconds = (nanoseconds << 8) | b;

  constexpr int64_t NS_PER_SECOND = 1'000'000'000LL;
  constexpr int64_t EPOCH_2001_UNIX = 978'307'200LL; // 2001-01-01 from 1970-01-01

  // Floor division, so a negative remainder still belongs to the earlier second.
  int64_t seconds = nanoseconds / NS_PER_SECOND;
  if (nanoseconds % NS_PER_SECOND < 0) --seconds;

  return date_time::formatIso8601Utc(seconds + EPOCH_2001_UNIX);
}

// The same name means different things by target, so TITLE and ARTIST resolve against it.
static auto metadataKeyForTagName(std::string_view name, uint64_t target_type)
    -> const Key* {
  const bool album_level = target_type >= MKV_TARGET_TYPE_ALBUM;

  if (name == "TITLE") return album_level ? &ALBUM : &TITLE;
  // Matroska's own spelling of ReplayGain; the album's at the album's level. Files muxed from
  // other containers carry REPLAYGAIN_TRACK_GAIN and the rest instead, read below.
  if (name == "REPLAYGAIN_GAIN") return album_level ? &REPLAYGAIN_ALBUM_GAIN : &REPLAYGAIN_TRACK_GAIN;
  if (name == "REPLAYGAIN_PEAK") return album_level ? &REPLAYGAIN_ALBUM_PEAK : &REPLAYGAIN_TRACK_PEAK;
  if (const Key* key = loudnessKeyForTagName(name)) return key;
  if (name == "ARTIST" || name == "LEAD_PERFORMER") {
    return album_level ? &ALBUM_ARTIST : &ARTIST;
  }

  static const struct {
    std::string_view name;
    const Key& key;
  } TABLE[] = {
      {"ALBUM", ALBUM},
      {"ALBUM_ARTIST", ALBUM_ARTIST},
      {"GENRE", GENRE},
      {"DATE", DATE},
      {"DATE_RELEASED", DATE},
      {"DATE_RECORDED", DATE},
      {"COMMENT", COMMENT},
      {"COMMENTS", COMMENT},
      {"DESCRIPTION", DESCRIPTION},
      {"COMPOSER", COMPOSER},
      {"ENCODER", ENCODER},
      {"COPYRIGHT", COPYRIGHT},
      {"LYRICS", LYRICS},
      {"PUBLISHER", PUBLISHER},
      {"LANGUAGE", LANGUAGE},
      {"PART_NUMBER", TRACK_NUMBER},
      {"TOTAL_PARTS", TRACK_TOTAL},
      {"BPM", BPM},
  };
  for (const auto& entry : TABLE) {
    if (entry.name == name) return &entry.key;
  }
  return nullptr;
}

// Keys whose values are counts rather than text.
static auto isNumericMetadataKey(const Key& key) -> bool {
  return key == TRACK_NUMBER || key == TRACK_TOTAL || key == DISC_NUMBER ||
         key == DISC_TOTAL || key == BPM;
}

static void setDolbyVisionConfigurationMetadata(Dictionary& metadata, std::span<const uint8_t> data) {
  if (data.size() < 4) return;

  const uint8_t major = data[0];
  const uint8_t minor = data[1];
  const uint8_t profile_level = data[2];
  const uint8_t flags = data[3];

  metadata.setBool(DOLBY_VISION_PRESENT, true);
  metadata.setBinary(DOLBY_VISION_CONFIG, data);
  metadata.setInt32(DOLBY_VISION_VERSION_MAJOR, major);
  metadata.setInt32(DOLBY_VISION_VERSION_MINOR, minor);
  metadata.setInt32(DOLBY_VISION_PROFILE, profile_level >> 1u);
  metadata.setInt32(DOLBY_VISION_LEVEL, ((profile_level & 0x01u) << 5u) | (flags >> 3u));
  metadata.setBool(DOLBY_VISION_RPU_PRESENT, (flags & 0x04u) != 0);
  metadata.setBool(DOLBY_VISION_EL_PRESENT, (flags & 0x02u) != 0);
  metadata.setBool(DOLBY_VISION_BL_PRESENT, (flags & 0x01u) != 0);

  if (data.size() >= 5) {
    metadata.setInt32(DOLBY_VISION_BL_SIGNAL_COMPATIBILITY_ID, data[4] >> 4u);
  }
}

class InputStreamMkvReader final : public mkvparser::IMkvReader {
  InputStream* stream_ = nullptr;
  std::optional<RandomRead> random_;
  int64_t end_ = -1;

public:
  explicit InputStreamMkvReader(InputStream* stream) {
    if (stream && stream->canSeek()) {
      stream_ = stream;
      // RandomRead requires a fixed length and caches it at construction.
      // A growing positional stream is addressable but has no final length.
      if (stream->size() >= 0) random_ = RandomRead(stream);
    }
  }

  auto Read(long long position, long length, unsigned char* buffer) -> int override {
    if (!stream_ || position < 0 || length < 0) return -1;
    if (random_) return random_->read(position, buffer, static_cast<size_t>(length)) ? 0 : -1;
    if (!stream_->seek(position, Whence::BEG)) return -1;
    // Read only what the parser needs. Read-ahead can block waiting for media
    // that has not been assembled yet, even when the requested header exists.
    const size_t got = stream_->read(std::span<uint8_t>(buffer, static_cast<size_t>(length)));
    if (got != static_cast<size_t>(length)) {
      end_ = position + static_cast<int64_t>(got);
      return -1;
    }
    return 0;
  }

  auto Length(long long* total, long long* available) -> int override {
    if (!stream_) return -1;
    const int64_t reported = stream_->size();
    const int64_t size = reported >= 0 ? reported : end_;
    if (total) *total = size;
    // IMkvReader permits total == -1. Reads of future bytes block in the
    // underlying stream until data arrives or EOF is known.
    if (available) *available = size >= 0 ? size : std::numeric_limits<int64_t>::max();
    return 0;
  }
};

// What a track's frames went through on their way into the file (ContentEncodings), undone to hand
// out the codec's own bytes: mkvmerge deflates subtitles unless told not to, and strips the bytes
// every frame of a track starts with.
struct FrameCompression {
  bool deflated = false;
  std::vector<uint8_t> stripped; // what goes back in front, when not deflated
};

// A frame inflates to no more than this: what claims more is damaged.
constexpr size_t MAX_INFLATED_FRAME = size_t {256} << 20;

auto inflateFrame(std::span<const uint8_t> packed) -> std::optional<std::vector<uint8_t>> {
  z_stream stream {};
  if (inflateInit(&stream) != Z_OK) return std::nullopt;
  std::vector<uint8_t> plain(std::max<size_t>(packed.size() * 4, 1024));
  stream.next_in = const_cast<Bytef*>(packed.data());
  stream.avail_in = static_cast<uInt>(packed.size());
  size_t done = 0;
  int status = Z_OK;
  while (status == Z_OK) {
    if (done == plain.size()) {
      if (plain.size() >= MAX_INFLATED_FRAME) break;
      plain.resize(plain.size() * 2);
    }
    stream.next_out = plain.data() + done;
    stream.avail_out = static_cast<uInt>(plain.size() - done);
    status = inflate(&stream, Z_NO_FLUSH);
    done = plain.size() - stream.avail_out;
  }
  inflateEnd(&stream);
  if (status != Z_STREAM_END) return std::nullopt;
  plain.resize(done);
  return plain;
}

class MatroskaDemuxer final : public BaseDemuxer {
  std::unique_ptr<InputStream> input_;
  std::unique_ptr<InputStreamMkvReader> mkv_reader_;
  std::unique_ptr<mkvparser::Segment> segment_;

  std::map<int32_t, int32_t> track_map_;

  // Length-prefixed NAL streams (CodecPrivate is an avcC/hvcC/vvcC record) are
  // rewritten to Annex-B on the way out; indexed by track index.
  std::map<int32_t, std::unique_ptr<BitStreamFilter>> bsf_;

  // By track index, in the order to undo them.
  std::map<int32_t, std::vector<FrameCompression>> compression_;

  const mkvparser::Cluster* current_cluster_ = nullptr;
  const mkvparser::BlockEntry* current_block_entry_ = nullptr;
  // A seek leaves current_block_entry_ on the entry to read, not on a read one.
  bool resume_at_entry_ = false;

  long long timecode_scale_ = 1'000'000LL;

  const mkvparser::Block* current_block_ = nullptr;
  int current_frame_index_ = 0;
  int32_t current_stream_index_ = 0;
  bool current_is_keyframe_ = false;
  int64_t current_timestamp_tc_ = 0;

  // A cluster can begin mid-GOP: the cue points inside it, and without cues a boundary is a
  // keyframe only by convention. Leading blocks reference undecoded pictures, so they are dropped.
  int32_t skip_to_keyframe_track_ = -1;
  int skipped_blocks_ = 0;

  // A track with unmarked keyframes would lose every block; a broken second beats nothing.
  static constexpr int MAX_SKIPPED_BLOCKS = 512;

public:
  MatroskaDemuxer() = default;
  ~MatroskaDemuxer() override { close(); }

  auto open(std::unique_ptr<InputStream> input) -> OMError override {
    input_ = std::move(input);
    if (!input_ || !input_->isValid()) return OM_IO_INVALID_STREAM;

    mkv_reader_ = std::make_unique<InputStreamMkvReader>(input_.get());

    long long pos = 0;
    mkvparser::EBMLHeader ebml_header;
    if (ebml_header.Parse(mkv_reader_.get(), pos) < 0)
      return OM_FORMAT_PARSE_FAILED;

    mkvparser::Segment* raw_segment = nullptr;
    if (mkvparser::Segment::CreateInstance(mkv_reader_.get(), pos, raw_segment) != 0)
      return OM_FORMAT_PARSE_FAILED;

    segment_.reset(raw_segment);

    if (segment_->ParseHeaders() < 0)
      return OM_FORMAT_PARSE_FAILED;

    const mkvparser::Tracks* tracks = segment_->GetTracks();
    if (!tracks) return OM_FORMAT_PARSE_FAILED;

    if (const mkvparser::SegmentInfo* info = segment_->GetInfo()) {
      timecode_scale_ = info->GetTimeCodeScale();
      if (timecode_scale_ <= 0) timecode_scale_ = 1'000'000LL;
    }

    if (OMError err = buildTrackMap(tracks); err != OM_SUCCESS)
      return err;

    parseSegmentInfoMetadata();
    parseTagsMetadata();
    parseAttachments();
    parseChapters();

    if (const mkvparser::SegmentInfo* info = segment_->GetInfo()) {
      const long long duration_ns = info->GetDuration();
      const long long timecode_scale = info->GetTimeCodeScale();
      int64_t duration = static_cast<int64_t>(static_cast<double>(duration_ns) / static_cast<double>(timecode_scale));
      for (Track& t : tracks_) {
        if (t.format.type != OM_MEDIA_ATTACHMENT) {
          t.duration = duration;
        }
      }
    }

    loadCues();

    long long load_pos = 0;
    long load_size = 0;
    if (segment_->LoadCluster(load_pos, load_size) < 0)
      return OM_FORMAT_PARSE_FAILED;

    current_cluster_ = segment_->GetFirst();

    return OM_SUCCESS;
  }

  void close() override {
    current_block_ = nullptr;
    current_frame_index_ = 0;
    current_block_entry_ = nullptr;
    resume_at_entry_ = false;
    current_cluster_ = nullptr;
    skip_to_keyframe_track_ = -1;
    skipped_blocks_ = 0;
    timecode_scale_ = 1'000'000LL;
    segment_.reset();
    mkv_reader_.reset();
    track_map_.clear();
    bsf_.clear();
    compression_.clear();
    selected_tracks_.clear();
    input_.reset();
  }

  auto selectTracks(std::span<const int32_t> indices) -> OMError override {
    selected_tracks_.assign(indices.begin(), indices.end());
    // The frames left in a laced block go with its track.
    if (current_block_ && !isSelected(current_stream_index_)) current_block_ = nullptr;
    return OM_SUCCESS;
  }

  auto readPacket() -> Result<Packet, OMError> override {
    while (true) {
      while (current_block_ && current_frame_index_ < current_block_->GetFrameCount()) {
        if (auto packet = readFrameFromCurrentBlock()) return std::move(*packet);
      }

      if (!current_cluster_ || current_cluster_->EOS())
        return Err(OM_FORMAT_END_OF_FILE);

      const mkvparser::BlockEntry* entry = nullptr;
      if (resume_at_entry_) {
        entry = current_block_entry_;
        resume_at_entry_ = false;
      } else if (!current_block_entry_) {
        if (current_cluster_->GetFirst(entry) < 0)
          return Err(OM_FORMAT_PARSE_FAILED);
      } else {
        if (current_cluster_->GetNext(current_block_entry_, entry) < 0)
          return Err(OM_FORMAT_PARSE_FAILED);
      }

      if (!entry || entry->EOS()) {
        auto next = advanceCluster(current_cluster_);
        if (next.isErr()) return Err(std::move(next).unwrapErr());

        current_cluster_ = next.unwrap();
        current_block_entry_ = nullptr;
        continue;
      }

      current_block_entry_ = entry;

      const mkvparser::Block* block = entry->GetBlock();
      if (!block || block->GetFrameCount() <= 0) continue;

      const long long track_num = block->GetTrackNumber();
      auto it = track_map_.find(static_cast<int32_t>(track_num));
      if (it == track_map_.end() || !isSelected(it->second)) continue;

      // What a seek landed in the middle of; see skip_to_keyframe_track_.
      if (it->second == skip_to_keyframe_track_) {
        if (!block->IsKey() && ++skipped_blocks_ < MAX_SKIPPED_BLOCKS) continue;
        skip_to_keyframe_track_ = -1;
      }

      current_block_ = block;
      current_frame_index_ = 0;
      current_stream_index_ = it->second;
      current_is_keyframe_ = block->IsKey();

      const long long raw_ns = block->GetTime(current_cluster_);
      // Convert nanoseconds to stream time base units (timecode scale units).
      // time_base = {timecode_scale_, 1_000_000_000}, so 1 unit = timecode_scale_ ns.
      current_timestamp_tc_ = raw_ns >= 0 ? raw_ns / timecode_scale_ : 0;
    }
  }

  auto seek(int32_t stream_idx, int64_t timestamp, SeekMode mode) -> OMError override {
    if (!segment_ || track_map_.empty()) return OM_FORMAT_PARSE_FAILED;
    if (timestamp < 0) return OM_COMMON_INVALID_ARGUMENT;

    const mkvparser::Tracks* tracks = segment_->GetTracks();
    if (!tracks) return OM_FORMAT_PARSE_FAILED;

    // Whole-file seeks follow the picture: sound answers with whatever is nearest, leaving the
    // picture to decode from mid-GOP.
    long long target_track_num = track_map_.begin()->first;
    for (const auto& [num, idx] : track_map_) {
      if (idx < static_cast<int32_t>(tracks_.size()) &&
          tracks_[static_cast<size_t>(idx)].format.type == OM_MEDIA_VIDEO) {
        target_track_num = num;
        break;
      }
    }
    if (track_map_.contains(static_cast<int32_t>(target_track_num)) &&
        tracks_[static_cast<size_t>(track_map_[static_cast<int32_t>(target_track_num)])].format.type != OM_MEDIA_VIDEO) {
      for (const auto& [num, idx] : track_map_) {
        if (idx < static_cast<int32_t>(tracks_.size()) &&
            tracks_[static_cast<size_t>(idx)].format.type == OM_MEDIA_AUDIO) {
          target_track_num = num;
          break;
        }
      }
    }
    if (stream_idx >= 0) {
      bool found = false;
      for (const auto& [num, idx] : track_map_) {
        if (idx == stream_idx) {
          target_track_num = num;
          found = true;
          break;
        }
      }
      if (!found) return OM_FORMAT_STREAM_NOT_FOUND;
    }

    const long long target_ns =
        (stream_idx < 0) ? timestamp * 1'000LL : timestamp * timecode_scale_;

    current_block_ = nullptr;
    current_frame_index_ = 0;
    current_block_entry_ = nullptr;
    resume_at_entry_ = false;
    current_cluster_ = nullptr;
    skip_to_keyframe_track_ = -1;
    skipped_blocks_ = 0;

    const mkvparser::Track* track = tracks->GetTrackByNumber(target_track_num);
    const mkvparser::Cues* cues = segment_->GetCues();

    const bool positioned = cues && track && canReachClusterByPosition() &&
                            seekWithCues(*cues, *track, target_ns, mode);
    if (!positioned) {
      if (const OMError err = seekByClusterScan(target_ns, mode); err != OM_SUCCESS)
        return err;
    }

    // Matroska indexes clusters; only DONT_SYNC asks for finer than that.
    if (mode == SeekMode::DONT_SYNC) {
      skipToNearestBlock(target_ns, target_track_num);
    } else if (const auto it = track_map_.find(static_cast<int32_t>(target_track_num)); it != track_map_.end()) {
      // Also where the track is not selected: it may be before it is next read.
      skip_to_keyframe_track_ = it->second;
    }

    return OM_SUCCESS;
  }

private:
  // Where the segment ends, relative to the start of its payload, or -1 when nothing says. A
  // segment of unknown size (written live) whose input has a known length runs to the end of it,
  // as nothing but the segment follows its header.
  auto segmentEnd() const -> long long {
    if (segment_->m_size >= 0) return segment_->m_size;
    long long total = -1;
    long long avail = 0;
    if (mkv_reader_->Length(&total, &avail) < 0 || total < segment_->m_start) return -1;
    return total - segment_->m_start;
  }

  // A cluster reached by position needs an end to look for the next one before; a segment
  // still growing, with no end at all, has to be walked in order.
  auto canReachClusterByPosition() const -> bool { return segmentEnd() >= 0; }

  // The parser only picks up cues before the first cluster, where playback muxers never put
  // them. Unread, seeking walks clusters from the start: tens of seconds on a long film.
  void loadCues() {
    if (segment_->GetCues() != nullptr) return;

    const mkvparser::SeekHead* seek_head = segment_->GetSeekHead();
    if (seek_head == nullptr) return;

    for (int i = 0; i < seek_head->GetCount(); ++i) {
      const mkvparser::SeekHead::Entry* entry = seek_head->GetEntry(i);
      if (entry == nullptr || static_cast<uint64_t>(entry->id) != MKV_CUES) continue;

      // Both the seek head's positions and ParseCues() count from the start of
      // the segment payload, so the offset goes across as it was read.
      long long pos = 0;
      long len = 0;
      if (segment_->ParseCues(entry->pos, pos, len) == 0) return;
    }
  }

  // A preloaded cluster is outside LoadCluster()'s sequential parse, so only GetNext() knows
  // what follows. Null means exhausted.
  auto advanceCluster(const mkvparser::Cluster* cluster)
      -> Result<const mkvparser::Cluster*, OMError> {
    // Segment::GetNext() looks for what follows a preloaded cluster only up to the segment's
    // size, which one of unknown size does not have.
    if (cluster->GetIndex() < 0 && segment_->m_size < 0) return clusterAfter(cluster);

    const mkvparser::Cluster* next = segment_->GetNext(cluster);

    while (next && next->EOS()) {
      long long load_pos = 0;
      long load_size = 0;
      const long rc = segment_->LoadCluster(load_pos, load_size);
      if (rc < 0) return Err(OM_FORMAT_PARSE_FAILED);
      if (rc > 0) {
        next = nullptr;
        break;
      }
      next = segment_->GetNext(cluster);
    }

    return Ok(next);
  }

  // The cluster after `cluster` up to segmentEnd(), found element by element. Null means none.
  auto clusterAfter(const mkvparser::Cluster* cluster) -> Result<const mkvparser::Cluster*, OMError> {
    const long long end = segmentEnd();
    if (end < 0) return Err(OM_FORMAT_PARSE_FAILED);
    const long long stop = segment_->m_start + end;

    // Parsed to its end, a cluster knows its size even when its header did not say.
    const auto endOf = [](const mkvparser::Cluster* c) -> long long {
      long long pos = 0;
      long len = 0;
      for (;;) {
        const long rc = c->Parse(pos, len);
        if (rc < 0) return -1;
        if (rc > 0) break;
      }
      const long long size = c->GetElementSize();
      return size > 0 ? c->m_element_start + size : -1;
    };

    long long pos = endOf(cluster);
    if (pos < 0) return Err(OM_FORMAT_PARSE_FAILED);

    while (pos < stop) {
      long len = 0;
      const long long id_pos = pos;
      if (mkvparser::GetUIntLength(mkv_reader_.get(), pos, len) != 0 || pos + len > stop) break;
      const long long id = mkvparser::ReadID(mkv_reader_.get(), pos, len);
      if (id < 0) break;
      pos += len;

      if (mkvparser::GetUIntLength(mkv_reader_.get(), pos, len) != 0 || pos + len > stop) break;
      const long long size = mkvparser::ReadUInt(mkv_reader_.get(), pos, len);
      if (size < 0) break;
      pos += len;
      const bool unknown_size = size == (1LL << (7 * len)) - 1;

      if (id == libwebm::kMkvCluster) {
        const mkvparser::Cluster* next = segment_->FindOrPreloadCluster(id_pos - segment_->m_start);
        if (next == nullptr) return Err(OM_FORMAT_PARSE_FAILED);
        long long parsed_pos = 0;
        long parsed_len = 0;
        const long entries =
            mkvparser::Cluster::HasBlockEntries(segment_.get(), id_pos - segment_->m_start, parsed_pos, parsed_len);
        if (entries < 0) return Err(OM_FORMAT_PARSE_FAILED);
        if (entries > 0) return Ok(next);
        pos = endOf(next); // an empty cluster: look past it
        if (pos < 0) return Err(OM_FORMAT_PARSE_FAILED);
        continue;
      }

      // Cues, tags and the like after the media; one of unknown size leaves nothing to follow.
      if (unknown_size) break;
      pos += size;
    }

    return Ok(nullptr);
  }

  // False when the cues cannot answer the seek and the caller should scan.
  auto seekWithCues(const mkvparser::Cues& cues, const mkvparser::Track& track,
                    long long target_ns, SeekMode mode) -> bool {
    // A damaged element leaves the parse position untouched, which DoneParsing()
    // alone never escapes.
    while (!cues.DoneParsing()) {
      if (!cues.LoadCuePoint()) break;
    }

    // Cues::Find() only ever returns the cue at or before the target, and cue
    // points need not index every track.
    const mkvparser::CuePoint::TrackPosition* prev_pos = nullptr;
    const mkvparser::CuePoint::TrackPosition* next_pos = nullptr;
    long long prev_ns = 0;
    long long next_ns = 0;

    for (const mkvparser::CuePoint* cp = cues.GetFirst(); cp != nullptr;
         cp = cues.GetNext(cp)) {
      const mkvparser::CuePoint::TrackPosition* tp = cp->Find(&track);
      if (!tp) continue;

      const long long cue_ns = cp->GetTime(segment_.get());
      if (cue_ns <= target_ns) {
        prev_pos = tp;
        prev_ns = cue_ns;
      } else {
        next_pos = tp;
        next_ns = cue_ns;
        break;
      }
    }

    const mkvparser::CuePoint::TrackPosition* chosen = nullptr;
    switch (mode) {
      case SeekMode::PREVIOUS_SYNC:
      case SeekMode::DONT_SYNC:
        chosen = prev_pos ? prev_pos : next_pos;
        break;

      case SeekMode::NEXT_SYNC:
        // A cue on the target already is the next sync point.
        chosen = (prev_pos && prev_ns == target_ns) ? prev_pos : next_pos;
        if (!chosen && prev_pos) {
          current_cluster_ = nullptr; // past the last sync point
          return true;
        }
        break;

      case SeekMode::CLOSEST_SYNC:
        if (prev_pos && next_pos) {
          chosen = (target_ns - prev_ns <= next_ns - target_ns) ? prev_pos : next_pos;
        } else {
          chosen = prev_pos ? prev_pos : next_pos;
        }
        break;
    }

    if (!chosen) return false;

    // CueClusterPosition and FindOrPreloadCluster() are both relative to the
    // start of the segment payload, so adding m_start would count it twice.
    current_cluster_ = segment_->FindOrPreloadCluster(chosen->m_pos);
    return current_cluster_ != nullptr;
  }

  // A cluster found by looking for one, and what its timecode turned out to be.
  struct ClusterProbe {
    const mkvparser::Cluster* cluster = nullptr;
    long long position = -1; // relative to the start of the segment payload
    long long time_ns = -1;
  };

  // A cluster id is four ordinary bytes and turns up in frame data, so a candidate counts once
  // its header and a block entry have been read.
  auto probeCluster(long long from, long long end) -> ClusterProbe {
    static constexpr uint8_t CLUSTER_ID[4] = {0x1F, 0x43, 0xB6, 0x75};
    // Each probe reads from a guessed position up to the next cluster; starting small keeps that
    // near a cluster's length instead of a whole window, which a slow input pays for in full.
    static constexpr size_t FIRST_WINDOW = 4 * 1024;
    static constexpr size_t WINDOW = 256 * 1024;

    long long total = 0;
    long long avail = 0;
    if (from < 0 || mkv_reader_->Length(&total, &avail) < 0 || total < 0) return {};

    const long long segment_start = segment_->m_start;
    const long long stop = std::min(segment_start + end, total);

    std::vector<uint8_t> window(WINDOW + sizeof(CLUSTER_ID) - 1);
    size_t window_size = FIRST_WINDOW;

    for (long long at = segment_start + from; at + static_cast<long long>(sizeof(CLUSTER_ID)) <= stop;) {
      const auto size = static_cast<size_t>(std::min<long long>(static_cast<long long>(window_size), stop - at));
      window_size = std::min(window_size * 2, window.size());
      if (mkv_reader_->Read(at, static_cast<long>(size), window.data()) < 0) break;

      for (size_t i = 0; i + sizeof(CLUSTER_ID) <= size; ++i) {
        if (memcmp(window.data() + i, CLUSTER_ID, sizeof(CLUSTER_ID)) != 0) continue;

        const long long position = at + static_cast<long long>(i) - segment_start;
        long long parsed_pos = 0;
        long parsed_len = 0;
        if (mkvparser::Cluster::HasBlockEntries(segment_.get(), position, parsed_pos, parsed_len) <= 0) continue;

        const mkvparser::Cluster* cluster = segment_->FindOrPreloadCluster(position);
        if (cluster == nullptr || cluster->EOS()) continue;
        const long long time_ns = cluster->GetTime();
        if (time_ns < 0) continue;

        return {cluster, position, time_ns};
      }

      // Each window overlaps the next by the length of the id, so one lying
      // across the boundary is still found.
      at += static_cast<long long>(size) - (sizeof(CLUSTER_ID) - 1);
    }

    return {};
  }

  // Without cues, walking costs the whole file. Positions and timecodes rise together, which
  // is all a binary search needs.
  auto seekByClusterScan(long long target_ns, SeekMode mode) -> OMError {
    if (!canReachClusterByPosition()) return seekByClusterWalk(target_ns, mode);

    const mkvparser::Cluster* first = segment_->GetFirst();
    if (first == nullptr || first->EOS()) return OM_FORMAT_PARSE_FAILED;

    const long long first_ns = first->GetTime();
    if (first_ns < 0) return OM_FORMAT_PARSE_FAILED;

    const mkvparser::Cluster* prev = nullptr;
    const mkvparser::Cluster* next = nullptr;
    long long prev_ns = 0;
    long long next_ns = 0;

    if (first_ns <= target_ns) {
      prev = first;
      prev_ns = first_ns;
    } else {
      next = first;
      next_ns = first_ns;
    }

    // Below `lo` is at or before the target, at or above `hi` after it.
    long long lo = first->GetPosition() + 1;
    long long hi = segmentEnd();

    while (lo < hi) {
      const long long mid = lo + (hi - lo) / 2;
      const ClusterProbe probe = probeCluster(mid, hi);
      if (probe.cluster == nullptr) {
        // No header in the upper half: whatever answers the seek is below it.
        hi = mid;
        continue;
      }

      if (probe.time_ns <= target_ns) {
        prev = probe.cluster;
        prev_ns = probe.time_ns;
        lo = probe.position + 1;
      } else {
        next = probe.cluster;
        next_ns = probe.time_ns;
        hi = probe.position;
      }
    }

    chooseCluster(prev, prev_ns, next, next_ns, target_ns, mode);
    return OM_SUCCESS;
  }

  // A segment still being written cannot be entered at a position; what exists bounds the cost.
  auto seekByClusterWalk(long long target_ns, SeekMode mode) -> OMError {
    const mkvparser::Cluster* prev = nullptr;
    const mkvparser::Cluster* next = nullptr;
    long long prev_ns = 0;
    long long next_ns = 0;

    for (const mkvparser::Cluster* cluster = segment_->GetFirst();
         cluster && !cluster->EOS();) {
      const long long timecode = cluster->GetTimeCode();
      if (timecode < 0) break; // the cluster could not be loaded

      const long long cluster_ns = timecode * timecode_scale_;
      if (cluster_ns > target_ns) {
        next = cluster;
        next_ns = cluster_ns;
        break;
      }

      prev = cluster;
      prev_ns = cluster_ns;

      auto advanced = advanceCluster(cluster);
      if (advanced.isErr()) return std::move(advanced).unwrapErr();
      cluster = advanced.unwrap();
    }

    chooseCluster(prev, prev_ns, next, next_ns, target_ns, mode);
    return OM_SUCCESS;
  }

  // Null means the seek ran off the end, which readPacket() reports as end of file.
  void chooseCluster(const mkvparser::Cluster* prev, long long prev_ns, const mkvparser::Cluster* next,
                     long long next_ns, long long target_ns, SeekMode mode) {
    switch (mode) {
      case SeekMode::NEXT_SYNC:
        current_cluster_ = (prev && prev_ns == target_ns) ? prev : next;
        break;

      case SeekMode::CLOSEST_SYNC:
        if (prev && next) {
          current_cluster_ = (target_ns - prev_ns <= next_ns - target_ns) ? prev : next;
        } else {
          current_cluster_ = prev ? prev : next;
        }
        break;

      default: // PREVIOUS_SYNC, DONT_SYNC
        current_cluster_ = prev ? prev : next;
        break;
    }
  }

  // DONT_SYNC wants the nearest block, not the nearest sync point, and only the
  // cluster it sits in is indexed.
  void skipToNearestBlock(long long target_ns, long long track_num) {
    const mkvparser::Cluster* cluster = current_cluster_;

    const mkvparser::Cluster* best_cluster = nullptr;
    const mkvparser::BlockEntry* best_entry = nullptr;
    long long best_delta = std::numeric_limits<long long>::max();

    bool finished = false;
    while (!finished && cluster && !cluster->EOS()) {
      const mkvparser::BlockEntry* entry = nullptr;
      if (cluster->GetFirst(entry) < 0) break;

      while (entry && !entry->EOS()) {
        const mkvparser::Block* block = entry->GetBlock();
        if (block && block->GetTrackNumber() == track_num) {
          const long long block_ns = block->GetTime(cluster);
          const long long delta = std::llabs(block_ns - target_ns);
          if (delta < best_delta) {
            best_delta = delta;
            best_entry = entry;
            best_cluster = cluster;
          } else if (block_ns > target_ns) {
            finished = true; // past the target and no longer improving
            break;
          }
        }

        const mkvparser::BlockEntry* following = nullptr;
        if (cluster->GetNext(entry, following) < 0) {
          finished = true;
          break;
        }
        entry = following;
      }

      if (finished) break;

      auto advanced = advanceCluster(cluster);
      if (advanced.isErr()) break;
      cluster = advanced.unwrap();
    }

    if (!best_entry) return;

    current_cluster_ = best_cluster;
    current_block_entry_ = best_entry;
    resume_at_entry_ = true;
  }

  // The duration of a frame `discard_ns` of whose sound is dropped, where its codec says how
  // long it is.
  void discardedDuration(Packet& pkt, long long discard_ns) const {
    if (pkt.stream_index < 0 || static_cast<size_t>(pkt.stream_index) >= tracks_.size()) return;
    const Track& track = tracks_[static_cast<size_t>(pkt.stream_index)];
    const OMCodecId codec = track.format.codec_id;
    const uint32_t rate = codec == OM_CODEC_OPUS ? 48000 : track.format.audio.sample_rate;
    const uint32_t samples = audioFrameSamples(codec, pkt.bytes);
    if (track.format.type != OM_MEDIA_AUDIO || rate == 0 || samples == 0 || track.time_base.num <= 0) return;
    const long double left_s = static_cast<long double>(samples) / rate - static_cast<long double>(discard_ns) / 1e9L;
    if (left_s <= 0) return;
    pkt.duration = static_cast<int64_t>(left_s * track.time_base.den / track.time_base.num + 0.5L);
  }

  // Empty where the frame does not inflate.
  auto readCompressedFrame(const mkvparser::Block::Frame& frame, const std::vector<FrameCompression>& compression)
      -> Result<std::optional<std::vector<uint8_t>>, OMError> {
    std::vector<uint8_t> bytes(static_cast<size_t>(frame.len));
    if (frame.Read(mkv_reader_.get(), bytes.data()) < 0) return Err(OM_FORMAT_PARSE_FAILED);
    for (const FrameCompression& step : compression) {
      if (step.deflated) {
        auto plain = inflateFrame(bytes);
        if (!plain) return Ok(std::optional<std::vector<uint8_t>> {});
        bytes = std::move(*plain);
      } else {
        bytes.insert(bytes.begin(), step.stripped.begin(), step.stripped.end());
      }
    }
    return Ok(std::optional(std::move(bytes)));
  }

  // Read here from the track's own bytes: libwebm looks at the encodings of pictures and sound alone,
  // and it is subtitles that are compressed.
  void readCompression(const mkvparser::Track& track, int32_t index) {
    constexpr uint64_t FRAMES = 1;
    constexpr uint64_t ZLIB = 0;
    constexpr uint64_t HEADER_STRIPPING = 3;
    // No description of a track comes near this: one that says so is damaged.
    constexpr long long MAX_TRACK_ENTRY = 64LL << 20;

    if (track.m_element_size <= 0 || track.m_element_size > MAX_TRACK_ENTRY) return;
    const std::vector<uint8_t> bytes = readElement(track.m_element_start, track.m_element_size);
    size_t at = 0;
    const auto entry = nextEbmlElement(bytes, at);
    if (!entry) return;

    const auto each = [](std::span<const uint8_t> parent, const auto& visit) {
      size_t pos = 0;
      while (pos < parent.size()) {
        const auto child = nextEbmlElement(parent, pos);
        if (!child) return;
        visit(child->id, parent.subspan(child->payload, child->end - child->payload));
      }
    };
    const auto number = [](std::span<const uint8_t> payload) {
      uint64_t value = 0;
      for (const uint8_t byte : payload) value = value << 8 | byte;
      return value;
    };

    struct Encoding {
      uint64_t order = 0;
      uint64_t scope = FRAMES;
      uint64_t algorithm = ZLIB;
      bool compression = false;
      std::vector<uint8_t> settings;
    };
    std::vector<Encoding> encodings;
    each(std::span(bytes).subspan(entry->payload, entry->end - entry->payload), [&](uint64_t id, std::span<const uint8_t> list) {
      if (id != MKV_CONTENT_ENCODINGS) return;
      each(list, [&](uint64_t encoding_id, std::span<const uint8_t> fields) {
        if (encoding_id != MKV_CONTENT_ENCODING) return;
        Encoding& encoding = encodings.emplace_back();
        each(fields, [&](uint64_t field, std::span<const uint8_t> value) {
          if (field == MKV_CONTENT_ENCODING_ORDER) encoding.order = number(value);
          if (field == MKV_CONTENT_ENCODING_SCOPE) encoding.scope = number(value);
          if (field != MKV_CONTENT_COMPRESSION) return;
          encoding.compression = true;
          each(value, [&](uint64_t setting, std::span<const uint8_t> content) {
            if (setting == MKV_CONTENT_COMP_ALGO) encoding.algorithm = number(content);
            if (setting == MKV_CONTENT_COMP_SETTINGS) encoding.settings.assign(content.begin(), content.end());
          });
        });
      });
    });

    // Undone from the last applied to the first.
    std::stable_sort(encodings.begin(), encodings.end(), [](const Encoding& a, const Encoding& b) { return a.order > b.order; });
    std::vector<FrameCompression> steps;
    for (Encoding& encoding : encodings) {
      if (!encoding.compression || (encoding.scope & FRAMES) == 0) continue;
      if (encoding.algorithm == ZLIB) {
        steps.push_back({.deflated = true});
      } else if (encoding.algorithm == HEADER_STRIPPING) {
        steps.push_back({.stripped = std::move(encoding.settings)});
      } else {
        log(OM_CATEGORY_DEMUXER, OM_LEVEL_WARNING, "Matroska: track {} is compressed in a way that is not read ({})", index,
            encoding.algorithm);
      }
    }
    if (!steps.empty()) compression_[index] = std::move(steps);
  }

  // Empty where the frame is damaged and stepped over: one bad subtitle does not end the film.
  auto readFrameFromCurrentBlock() -> std::optional<Result<Packet, OMError>> {
    const mkvparser::Block::Frame& frame =
        current_block_->GetFrame(current_frame_index_++);

    const auto bsf = bsf_.find(current_stream_index_);
    const BitStreamFilter* filter = bsf != bsf_.end() ? bsf->second.get() : nullptr;
    const std::span<const uint8_t> prefix = (filter && current_is_keyframe_)
                                                ? filter->keyframePrefix()
                                                : std::span<const uint8_t> {};

    Packet pkt;
    if (const auto packed = compression_.find(current_stream_index_); packed != compression_.end()) {
      auto unpacked = readCompressedFrame(frame, packed->second);
      if (unpacked.isErr()) return Err(std::move(unpacked).unwrapErr());
      const auto plain = std::move(unpacked).unwrap();
      if (!plain) {
        log(OM_CATEGORY_DEMUXER, OM_LEVEL_WARNING, "Matroska: a damaged compressed frame of track {} is skipped", current_stream_index_);
        return std::nullopt;
      }
      pkt.allocate(prefix.size() + plain->size());
      if (!plain->empty()) std::memcpy(pkt.bytes.data() + prefix.size(), plain->data(), plain->size());
    } else {
      pkt.allocate(prefix.size() + static_cast<size_t>(frame.len));
      if (frame.Read(mkv_reader_.get(), pkt.bytes.data() + prefix.size()) < 0)
        return Err(OM_FORMAT_PARSE_FAILED);
    }

    if (filter) {
      const std::span<uint8_t> payload = pkt.bytes.subspan(prefix.size());
      if (const auto filtered_size = filter->filterInPlace(payload)) {
        pkt.bytes = pkt.bytes.first(prefix.size() + *filtered_size);
      } else if (const auto filtered = filter->filter(payload); !filtered.bytes.empty()) {
        Packet reframed;
        reframed.allocate(prefix.size() + filtered.bytes.size());
        std::memcpy(reframed.bytes.data() + prefix.size(), filtered.bytes.data(), filtered.bytes.size());
        pkt.buffer = std::move(reframed.buffer);
        pkt.bytes = reframed.bytes;
      }
    }
    if (!prefix.empty()) std::memcpy(pkt.bytes.data(), prefix.data(), prefix.size());

    pkt.pts = current_timestamp_tc_;
    pkt.dts = current_timestamp_tc_;

    const auto* block_group = dynamic_cast<const mkvparser::BlockGroup*>(current_block_entry_);
    pkt.duration = (block_group && block_group->GetDurationTimeCode() > 0)
                       ? block_group->GetDurationTimeCode()
                       : 0;

    pkt.stream_index = current_stream_index_;
    // Sound decoded past the end and to be dropped: with no BlockDuration to say what is left,
    // it is the frame's length less the padding.
    if (const long long discard_ns = current_block_->GetDiscardPadding(); discard_ns > 0 && pkt.duration == 0) {
      discardedDuration(pkt, discard_ns);
    }
    pkt.is_keyframe = current_is_keyframe_;
    pkt.pos = static_cast<int64_t>(frame.pos);

    if (current_frame_index_ >= current_block_->GetFrameCount()) {
      current_block_ = nullptr;
    }

    return Ok(std::move(pkt));
  }

  auto buildTrackMap(const mkvparser::Tracks* tracks) -> OMError {
    const unsigned long count = tracks->GetTracksCount();
    int32_t next_index = 0;

    const Rational mkv_time_base = {
        static_cast<int32_t>(timecode_scale_),
        1'000'000'000};

    for (unsigned long i = 0; i < count; ++i) {
      const mkvparser::Track* t = tracks->GetTrackByIndex(i);
      if (!t) continue;

      const long type = t->GetType();
      if (type == mkvparser::Track::kVideo || type == mkvparser::Track::kAudio || type == mkvparser::Track::kSubtitle) {
        readCompression(*t, next_index);
      }

      if (type == mkvparser::Track::kVideo) {
        const auto* vt = static_cast<const mkvparser::VideoTrack*>(t);

        Track track {};
        track.index = next_index;
        track.id = static_cast<int32_t>(t->GetNumber());
        track.time_base = mkv_time_base;
        track.format.type = OM_MEDIA_VIDEO;
        track.format.codec_id = mkvCodecIdToOMCodec(t->GetCodecId());
        track.format.video.width = static_cast<uint32_t>(vt->GetWidth());
        track.format.video.height = static_cast<uint32_t>(vt->GetHeight());

        // The rate: FrameRate (deprecated, rarely written), else the track's DefaultDuration (the
        // nanoseconds of one frame, which ffmpeg, OBS and mkvmerge write), snapped to the rate it
        // stands for (16666666 ns is 60/1, 16683350 ns 60000/1001).
        double fps = vt->GetFrameRate();
        if (!(fps > 0) && t->GetDefaultDuration() > 0) fps = 1e9 / static_cast<double>(t->GetDefaultDuration());
        track.format.video.framerate = fps > 0 ? matroskaFrameRate(fps) : Rational {0, 1};

        size_t cp_size = 0;
        const unsigned char* cp = t->GetCodecPrivate(cp_size);
        if (cp && cp_size) {
          track.extradata.assign(cp, cp + cp_size);
          applyNalDecoderConfig(track, next_index);
          bmff::describeCodedVideo(track);
        }

        applyColour(vt, track);
        parseDolbyVisionBlockAdditionMapping(t, track);
        applyTrackMetadata(t, track);

        tracks_.push_back(track);
        track_map_[static_cast<int32_t>(t->GetNumber())] = next_index++;

      } else if (type == mkvparser::Track::kAudio) {
        const auto* at = static_cast<const mkvparser::AudioTrack*>(t);

        Track track {};
        track.index = next_index;
        track.id = static_cast<int32_t>(t->GetNumber());
        track.time_base = mkv_time_base;
        track.format.type = OM_MEDIA_AUDIO;
        track.format.codec_id = mkvCodecIdToOMCodec(t->GetCodecId());
        if (const char* cid = t->GetCodecId()) {
          if (strcmp(cid, "A_DTS/LOSSLESS") == 0) {
            track.format.profile = OM_PROFILE_DTS_HD_MA;
          } else if (strcmp(cid, "A_DTS/EXPRESS") == 0) {
            track.format.profile = OM_PROFILE_DTS_EXPRESS;
          } else if (strcmp(cid, "A_DTS/HD") == 0) {
            track.format.profile = OM_PROFILE_DTS_HD_HRA;
          } else if (strcmp(cid, "A_DTS") == 0) {
            track.format.profile = OM_PROFILE_DTS;
          }
        }
        track.format.audio.sample_rate = static_cast<uint32_t>(at->GetSamplingRate());
        track.format.audio.channels = static_cast<uint32_t>(at->GetChannels());
        track.format.audio.bit_depth = static_cast<uint32_t>(at->GetBitDepth());
        // The PCM codec ids name one sample size; Matroska's take it from BitDepth.
        track.format.codec_id = pcmCodecOfDepth(track.format.codec_id, track.format.audio.bit_depth);

        size_t cp_size = 0;
        const unsigned char* cp = t->GetCodecPrivate(cp_size);
        if (cp && cp_size) {
          track.extradata.assign(cp, cp + cp_size);
        }

        applyTrackMetadata(t, track);
        // CodecDelay is what Opus calls pre-skip, in nanoseconds, and the block timestamps count
        // it, which is what ENCODER_DELAY says.
        const uint32_t decoded_rate = track.format.codec_id == OM_CODEC_OPUS ? 48000 : track.format.audio.sample_rate;
        if (const unsigned long long delay_ns = t->GetCodecDelay(); delay_ns > 0 && decoded_rate > 0) {
          const auto frames = static_cast<int64_t>((static_cast<double>(delay_ns) * decoded_rate) / 1e9 + 0.5);
          if (frames > 0 && frames <= INT32_MAX) track.metadata.setInt32(ENCODER_DELAY, static_cast<int32_t>(frames));
        }

        tracks_.push_back(track);
        track_map_[static_cast<int32_t>(t->GetNumber())] = next_index++;
      } else if (type == mkvparser::Track::kSubtitle) {
        Track track {};
        track.index = next_index;
        track.id = static_cast<int32_t>(t->GetNumber());
        track.time_base = mkv_time_base;
        track.format.type = OM_MEDIA_SUBTITLE;
        track.format.codec_id = mkvCodecIdToOMCodec(t->GetCodecId());

        size_t cp_size = 0;
        const unsigned char* cp = t->GetCodecPrivate(cp_size);
        if (cp && cp_size) {
          track.extradata.assign(cp, cp + cp_size);
        }

        applyTrackMetadata(t, track);

        tracks_.push_back(track);
        track_map_[static_cast<int32_t>(t->GetNumber())] = next_index++;
      }
    }

    return OM_SUCCESS;
  }

  // Frames are length-prefixed NAL units but decoders here take Annex-B, so the extradata
  // becomes parameter sets and frames get a filter.
  void applyNalDecoderConfig(Track& track, int32_t stream_index) {
    // Some muxers store the parameter sets as a plain Annex-B stream instead of
    // a configuration record; those frames are already Annex-B too.
    if (isAnnexBBitstream(track.extradata)) return;

    std::optional<NalDecoderConfig> config;
    switch (track.format.codec_id) {
      case OM_CODEC_H264: config = parseAvcDecoderConfig(track.extradata); break;
      case OM_CODEC_H265: config = parseHevcDecoderConfig(track.extradata); break;
      case OM_CODEC_VVC: config = parseVvcDecoderConfig(track.extradata); break;
      default: return;
    }
    if (!config || config->annexb_extradata.empty()) return;

    if (config->profile_idc) {
      track.format.profile = config->constrained_baseline
                                 ? OM_PROFILE_H264_CONSTRAINED_BASELINE
                                 : static_cast<OMProfile>(config->profile_idc);
    }

    track.extradata = config->annexb_extradata;
    bsf_[stream_index] = std::make_unique<AnnexBFilter>(
        config->nal_length_size, std::move(config->annexb_extradata));
  }

  // Matroska stores chromaticities and luminance as floats; the pipeline uses SEI fixed point.
  static void applyColour(const mkvparser::VideoTrack* vt, Track& track) {
    const mkvparser::Colour* colour = vt->GetColour();
    if (!colour) return;

    auto& video = track.format.video;
    const long long absent = mkvparser::Colour::kValueNotPresent;

    if (colour->matrix_coefficients != absent) {
      video.color_space = color_codes::colorSpaceFromMatrix(
          static_cast<uint32_t>(colour->matrix_coefficients));
    }
    if (colour->transfer_characteristics != absent) {
      video.transfer_char = color_codes::transferFromCode(
          static_cast<uint32_t>(colour->transfer_characteristics));
    }
    if (colour->primaries != absent) {
      video.color_primaries = color_codes::primariesFromCode(
          static_cast<uint32_t>(colour->primaries));
      // Files that name the primaries but not the matrix are common; the
      // matrix that normally accompanies them is a better guess than BT.709.
      if (colour->matrix_coefficients == absent) {
        video.color_space = color_codes::colorSpaceFromPrimaries(
            static_cast<uint32_t>(colour->primaries));
      }
    }
    if (colour->range != absent) {
      // 0 unspecified, 1 broadcast (limited), 2 full, 3 defined by the matrix.
      switch (colour->range) {
        case 1: video.color_range = OM_COLOR_RANGE_LIMITED; break;
        case 2: video.color_range = OM_COLOR_RANGE_FULL; break;
        default: break;
      }
    }

    auto& cll = video.content_light_level;
    if (colour->max_cll != absent && colour->max_cll > 0) {
      cll.max_content_light_level = static_cast<uint16_t>(colour->max_cll);
      cll.has_value = true;
    }
    if (colour->max_fall != absent && colour->max_fall > 0) {
      cll.max_pic_average_light_level = static_cast<uint16_t>(colour->max_fall);
      cll.has_value = true;
    }

    const mkvparser::MasteringMetadata* mm = colour->mastering_metadata;
    if (!mm) return;

    // 0.00002 chromaticity and 0.0001 cd/m^2 units, SEI order: green, blue, red.
    auto chromaticity = [](const mkvparser::PrimaryChromaticity* c,
                           uint16_t (&out)[2]) -> bool {
      if (!c || c->x == mkvparser::MasteringMetadata::kValueNotPresent ||
          c->y == mkvparser::MasteringMetadata::kValueNotPresent) {
        return false;
      }
      out[0] = static_cast<uint16_t>(c->x * 50000.0f + 0.5f);
      out[1] = static_cast<uint16_t>(c->y * 50000.0f + 0.5f);
      return true;
    };

    auto& md = video.mastering_display;
    bool any = false;
    any |= chromaticity(mm->g, md.display_primaries[0]);
    any |= chromaticity(mm->b, md.display_primaries[1]);
    any |= chromaticity(mm->r, md.display_primaries[2]);
    any |= chromaticity(mm->white_point, md.white_point);

    if (mm->luminance_max != mkvparser::MasteringMetadata::kValueNotPresent) {
      md.max_display_mastering_luminance =
          static_cast<uint32_t>(mm->luminance_max * 10000.0f + 0.5f);
      any = true;
    }
    if (mm->luminance_min != mkvparser::MasteringMetadata::kValueNotPresent) {
      md.min_display_mastering_luminance =
          static_cast<uint32_t>(mm->luminance_min * 10000.0f + 0.5f);
      any = true;
    }
    md.has_value = any;
  }

  // Reads an element's bytes through the same reader mkvparser uses. Returns an
  // empty buffer when the range is unreadable or implausibly large.
  auto readElement(long long start, long long size) -> std::vector<uint8_t> {
    constexpr long long MAX_ELEMENT_SIZE = 64LL * 1024 * 1024;
    if (!mkv_reader_ || start < 0 || size <= 0 || size > MAX_ELEMENT_SIZE) return {};

    std::vector<uint8_t> buffer(static_cast<size_t>(size));
    if (mkv_reader_->Read(start, static_cast<long>(buffer.size()), buffer.data()) != 0) {
      return {};
    }
    return buffer;
  }

  // mkvparser exposes all but the date, so the element is walked for that.
  void parseSegmentInfoMetadata() {
    const mkvparser::SegmentInfo* info = segment_->GetInfo();
    if (!info) return;

    if (const char* title = info->GetTitleAsUTF8(); title && *title) {
      metadata_.setString(TITLE, std::string_view(title));
    }
    // The writing application is the one that produced the file; the muxing
    // library underneath it is a less useful answer, so it only fills in.
    const char* writing_app = info->GetWritingAppAsUTF8();
    if (!writing_app || !*writing_app) writing_app = info->GetMuxingAppAsUTF8();
    if (writing_app && *writing_app) {
      metadata_.setString(ENCODER, std::string_view(writing_app));
    }

    const auto buffer = readElement(info->m_start, info->m_size);
    if (buffer.empty()) return;

    size_t pos = 0;
    while (pos < buffer.size()) {
      const auto child = nextEbmlElement(buffer, pos);
      if (!child) return;
      if (child->id != MKV_DATE_UTC) continue;

      const auto payload = std::span<const uint8_t>(buffer).subspan(
          child->payload, child->end - child->payload);
      // DateUTC records when the file was written. The release date of the
      // content is a tag, and the two must not overwrite each other.
      if (auto created = ebmlDateToIso(payload); !created.empty()) {
        metadata_.setString(CREATION_TIME, created);
      }
      return;
    }
  }

  // The first edition's chapters, by their first display's title.
  void parseChapters() {
    const mkvparser::Chapters* chapters = segment_->GetChapters();
    if (!chapters || chapters->GetEditionCount() < 1) return;
    const mkvparser::Chapters::Edition* edition = chapters->GetEdition(0);
    if (!edition) return;
    for (int i = 0; i < edition->GetAtomCount(); ++i) {
      const mkvparser::Chapters::Atom* atom = edition->GetAtom(i);
      if (!atom) continue;
      Chapter chapter;
      // Plain nanoseconds, whatever the timecode scale; mkvparser's GetStartTime() would scale them.
      const long long start = atom->GetStartTimecode();
      const long long stop = atom->GetStopTimecode();
      chapter.start_us = std::max(start, 0LL) / 1000;
      chapter.end_us = stop > start ? stop / 1000 : -1;
      if (atom->GetDisplayCount() > 0) {
        if (const char* title = atom->GetDisplay(0)->GetString()) chapter.title = title;
      }
      chapters_.push_back(std::move(chapter));
    }
    std::ranges::stable_sort(chapters_, {}, &Chapter::start_us);
    for (size_t i = 0; i + 1 < chapters_.size(); ++i) {
      if (chapters_[i].end_us < 0) chapters_[i].end_us = chapters_[i + 1].start_us;
    }
  }

  // The payload of an element the seek head points at. mkvparser itself only takes what comes
  // before the first cluster, and tags may come after the last.
  auto seekElement(uint64_t id, long long& start, long long& size) -> bool {
    const mkvparser::SeekHead* head = segment_->GetSeekHead();
    if (!head || !mkv_reader_) return false;
    for (int i = 0; i < head->GetCount(); ++i) {
      const mkvparser::SeekHead::Entry* entry = head->GetEntry(i);
      if (!entry || entry->id != static_cast<long long>(id)) continue;
      const long long at = segment_->m_start + entry->pos;
      std::array<uint8_t, 12> header {};
      if (mkv_reader_->Read(at, static_cast<long>(header.size()), header.data()) != 0) return false;
      size_t pos = 0;
      const auto found = readEbmlVint(header, pos, false);
      const auto length = readEbmlVint(header, pos, true);
      if (!found || *found != id || !length) return false;
      start = at + static_cast<long long>(pos);
      size = static_cast<long long>(*length);
      return true;
    }
    return false;
  }

  // mkvparser parses SimpleTags but drops the targets, so the element is walked here.
  void parseTagsMetadata() {
    long long start = -1;
    long long size = 0;
    if (const mkvparser::Tags* tags = segment_->GetTags()) {
      start = tags->m_start;
      size = tags->m_size;
    } else if (!seekElement(libwebm::kMkvTags, start, size)) {
      return;
    }

    const auto buffer = readElement(start, size);
    if (buffer.empty()) return;

    const auto root = std::span<const uint8_t>(buffer);
    size_t pos = 0;
    while (pos < root.size()) {
      const auto tag = nextEbmlElement(root, pos);
      if (!tag) return;
      if (tag->id != MKV_TAG) continue;
      applyTag(root.subspan(tag->payload, tag->end - tag->payload));
    }
  }

  void applyTag(std::span<const uint8_t> tag) {
    uint64_t target_type = 0;
    uint64_t track_uid = 0;

    // Targets comes first in every file worth reading, but the element order is
    // not guaranteed, so the targets are collected before anything is applied.
    size_t pos = 0;
    while (pos < tag.size()) {
      const auto child = nextEbmlElement(tag, pos);
      if (!child) return;
      if (child->id != MKV_TARGETS) continue;

      const auto targets = tag.subspan(child->payload, child->end - child->payload);
      size_t target_pos = 0;
      while (target_pos < targets.size()) {
        const auto item = nextEbmlElement(targets, target_pos);
        if (!item) break;
        const auto payload = targets.subspan(item->payload, item->end - item->payload);
        if (item->id == MKV_TARGET_TYPE_VALUE) {
          target_type = readEbmlUInt(payload).value_or(0);
        } else if (item->id == MKV_TAG_TRACK_UID) {
          track_uid = readEbmlUInt(payload).value_or(0);
        }
      }
    }

    // A UID of zero, or one naming a track that was not published, means the
    // tag belongs to the file as a whole.
    Dictionary* target = &metadata_;
    if (track_uid != 0) {
      target = metadataForTrackUid(track_uid);
      if (!target) return;
    }

    pos = 0;
    while (pos < tag.size()) {
      const auto child = nextEbmlElement(tag, pos);
      if (!child) return;
      if (child->id != MKV_SIMPLE_TAG) continue;
      applySimpleTag(tag.subspan(child->payload, child->end - child->payload), *target,
                     target_type);
    }
  }

  void applySimpleTag(std::span<const uint8_t> simple_tag, Dictionary& target,
                      uint64_t target_type) {
    std::string name;
    std::string value;
    bool has_value = false;

    size_t pos = 0;
    while (pos < simple_tag.size()) {
      const auto child = nextEbmlElement(simple_tag, pos);
      if (!child) return;
      const auto payload = simple_tag.subspan(child->payload, child->end - child->payload);

      if (child->id == MKV_TAG_NAME) {
        name = ebmlString(payload);
      } else if (child->id == MKV_TAG_STRING) {
        value = ebmlString(payload);
        has_value = true;
      }
      // Nested SimpleTags qualify their parent rather than standing alone, and
      // there is nowhere to express that, so they are left out.
    }

    if (name.empty() || !has_value || value.empty()) return;

    // Dictionary keys are non-owning views, so only the predefined constants
    // can be stored; a tag outside the vocabulary has no key to live under.
    const Key* key = metadataKeyForTagName(name, target_type);
    if (!key) return;

    if (isNumericMetadataKey(*key)) {
      if (const int32_t number = std::atoi(value.c_str()); number > 0) {
        target.setInt32(*key, number);
      }
      return;
    }
    target.setString(*key, value);
  }

  auto metadataForTrackUid(uint64_t uid) -> Dictionary* {
    const mkvparser::Tracks* tracks = segment_->GetTracks();
    if (!tracks) return nullptr;

    for (unsigned long i = 0; i < tracks->GetTracksCount(); ++i) {
      const mkvparser::Track* t = tracks->GetTrackByIndex(i);
      if (!t || t->GetUid() != uid) continue;

      const auto it = track_map_.find(static_cast<int32_t>(t->GetNumber()));
      if (it == track_map_.end()) return nullptr;
      return &tracks_[static_cast<size_t>(it->second)].metadata;
    }
    return nullptr;
  }

  // mkvparser skips Attachments. Headers only, so stepping over clusters costs one read each.
  void parseAttachments() {
    if (!mkv_reader_ || segment_->m_size <= 0) return;

    const long long segment_end = segment_->m_start + segment_->m_size;
    long long pos = segment_->m_start;

    while (pos < segment_end) {
      uint8_t header[16] = {};
      const auto want = static_cast<long>(
          std::min<long long>(sizeof(header), segment_end - pos));
      if (want <= 0 || mkv_reader_->Read(pos, want, header) != 0) return;

      size_t cursor = 0;
      const auto span = std::span<const uint8_t>(header, static_cast<size_t>(want));
      const auto id = readEbmlVint(span, cursor, false);
      const auto size = readEbmlVint(span, cursor, true);
      if (!id || !size) return;

      const long long payload = pos + static_cast<long long>(cursor);
      if (*size > static_cast<uint64_t>(segment_end - payload)) return;

      if (*id == MKV_ATTACHMENTS) {
        applyAttachments(readElement(payload, static_cast<long long>(*size)));
        return;
      }
      pos = payload + static_cast<long long>(*size);
    }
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

  void applyAttachments(const std::vector<uint8_t>& buffer) {
    if (buffer.empty()) return;

    const auto root = std::span<const uint8_t>(buffer);
    size_t pos = 0;
    while (pos < root.size()) {
      const auto file = nextEbmlElement(root, pos);
      if (!file) return;
      if (file->id != MKV_ATTACHED_FILE) continue;

      const auto attachment = root.subspan(file->payload, file->end - file->payload);
      std::string name;
      std::string mime;
      std::span<const uint8_t> data;

      size_t item_pos = 0;
      while (item_pos < attachment.size()) {
        const auto item = nextEbmlElement(attachment, item_pos);
        if (!item) break;
        const auto payload = attachment.subspan(item->payload, item->end - item->payload);

        if (item->id == MKV_FILE_NAME) {
          name = ebmlString(payload);
        } else if (item->id == MKV_FILE_MIME_TYPE) {
          mime = ebmlString(payload);
        } else if (item->id == MKV_FILE_DATA) {
          data = payload;
        }
      }

      if (data.empty()) continue;

      if (name.size() >= 5 && tolowerAscii(name.substr(0, 5)) == "cover" && mime.starts_with("image/")) {
        metadata_.setBinary(COVER_ART, data);
        metadata_.setString(COVER_ART_MIME, mime);
      } else {
        Track att {};
        att.index = static_cast<int32_t>(tracks_.size());
        att.format.type = OM_MEDIA_ATTACHMENT;
        att.format.codec_id = detectFontCodec(mime, name);
        att.extradata.assign(data.begin(), data.end());
        att.metadata.setString(FILENAME, name);
        att.metadata.setString(MIMETYPE, mime);
        tracks_.push_back(std::move(att));
      }
    }
  }

  static auto tolowerAscii(std::string text) -> std::string {
    for (char& c : text) {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
  }

  // Unlike MP4's track_enabled, FlagDefault really singles one track out.
  void applyTrackMetadata(const mkvparser::Track* parser_track, Track& track) {
    if (const char* name = parser_track->GetNameAsUTF8(); name && *name) {
      track.metadata.setString(TITLE, std::string_view(name));
    }
    // Matroska's Language element defaults to "eng", and mkvmerge leaves it out
    // of English tracks for that reason; libwebm reports no language at all.
    const char* language = parser_track->GetLanguage();
    const std::string_view language_view =
        (language && *language) ? std::string_view(language) : std::string_view("eng");
    if (language_view != "und") {
      // As MP4 has it: ISO 639-2/T ("deu" for Matroska's "ger").
      const auto terminology = iso639T(language_view);
      track.metadata.setString(LANGUAGE, terminology ? std::string_view(*terminology) : language_view);
    }

    // FlagDefault is 1 unless the file says otherwise; FlagForced is 0.
    bool flag_default = true;
    bool flag_forced = false;

    const auto buffer = readElement(parser_track->m_element_start,
                                    parser_track->m_element_size);
    if (!buffer.empty()) {
      size_t pos = 0;
      if (const auto root = nextEbmlElement(buffer, pos); root && root->id == MKV_TRACK_ENTRY) {
        const auto entry = std::span<const uint8_t>(buffer).subspan(
            root->payload, root->end - root->payload);
        size_t entry_pos = 0;
        while (entry_pos < entry.size()) {
          const auto child = nextEbmlElement(entry, entry_pos);
          if (!child) break;
          const auto payload = entry.subspan(child->payload, child->end - child->payload);
          if (child->id == MKV_FLAG_DEFAULT) {
            flag_default = readEbmlUInt(payload).value_or(1) != 0;
          } else if (child->id == MKV_FLAG_FORCED) {
            flag_forced = readEbmlUInt(payload).value_or(0) != 0;
          }
        }
      }
    }

    auto disposition = static_cast<uint16_t>(track.disposition);
    if (flag_default) disposition |= OM_DISPOSITION_DEFAULT;
    if (flag_forced) disposition |= OM_DISPOSITION_FORCED;
    track.disposition = static_cast<OMDisposition>(disposition);
  }

  void parseDolbyVisionBlockAdditionMapping(const mkvparser::Track* parser_track, Track& track) {
    if (!parser_track || !mkv_reader_ || parser_track->m_element_size <= 0) return;
    if (parser_track->m_element_size > static_cast<long long>(std::numeric_limits<int>::max())) return;

    std::vector<uint8_t> track_entry(static_cast<size_t>(parser_track->m_element_size));
    if (mkv_reader_->Read(parser_track->m_element_start,
                          static_cast<long>(track_entry.size()),
                          track_entry.data()) != 0) {
      return;
    }

    size_t pos = 0;
    auto root = nextEbmlElement(track_entry, pos);
    if (!root || root->id != MKV_TRACK_ENTRY) return;

    auto payload = std::span<const uint8_t>(track_entry.data() + root->payload, root->end - root->payload);
    pos = 0;
    while (pos < payload.size()) {
      auto child = nextEbmlElement(payload, pos);
      if (!child) return;
      if (child->id != MKV_BLOCK_ADDITION_MAPPING) continue;

      auto mapping = payload.subspan(child->payload, child->end - child->payload);
      size_t mapping_pos = 0;
      std::optional<uint64_t> block_add_id;
      std::optional<uint64_t> block_add_type;
      std::span<const uint8_t> extra_data;

      while (mapping_pos < mapping.size()) {
        auto item = nextEbmlElement(mapping, mapping_pos);
        if (!item) return;

        auto item_payload = mapping.subspan(item->payload, item->end - item->payload);
        if (item->id == MKV_BLOCK_ADD_ID_VALUE) {
          block_add_id = readEbmlUInt(item_payload);
        } else if (item->id == MKV_BLOCK_ADD_ID_TYPE) {
          block_add_type = readEbmlUInt(item_payload);
        } else if (item->id == MKV_BLOCK_ADD_ID_EXTRA_DATA) {
          extra_data = item_payload;
        }
      }

      if (block_add_type == MKV_BLOCK_ADD_ID_TYPE_DVCC ||
          block_add_type == MKV_BLOCK_ADD_ID_TYPE_DVVC) {
        track.metadata.setBool(DOLBY_VISION_PRESENT, true);
        if (block_add_id) {
          track.metadata.setInt32(DOLBY_VISION_BLOCK_ADD_ID, static_cast<int32_t>(*block_add_id));
        }
        setDolbyVisionConfigurationMetadata(track.metadata, extra_data);
      }
    }
  }

  static auto mkvCodecIdToOMCodec(const char* id) -> OMCodecId {
    if (!id) return OM_CODEC_NONE;

    if (strcmp(id, "V_VP8") == 0) return OM_CODEC_VP8;
    if (strcmp(id, "V_VP9") == 0) return OM_CODEC_VP9;
    if (strcmp(id, "V_AV1") == 0) return OM_CODEC_AV1;
    if (strcmp(id, "V_MPEG4/ISO/AVC") == 0) return OM_CODEC_H264;
    if (strcmp(id, "V_MPEGH/ISO/HEVC") == 0) return OM_CODEC_H265;
    if (strcmp(id, "V_MPEG2") == 0) return OM_CODEC_MPEG2;
    if (strcmp(id, "V_MPEGI/ISO/VVC") == 0) return OM_CODEC_VVC;

    if (strcmp(id, "A_OPUS") == 0) return OM_CODEC_OPUS;
    if (strcmp(id, "A_VORBIS") == 0) return OM_CODEC_VORBIS;
    if (strcmp(id, "A_AAC") == 0) return OM_CODEC_AAC;
    if (strcmp(id, "A_MPEG/L3") == 0) return OM_CODEC_MP3;
    if (strcmp(id, "A_FLAC") == 0) return OM_CODEC_FLAC;
    if (strcmp(id, "A_ALAC") == 0) return OM_CODEC_ALAC;
    if (strcmp(id, "A_PCM/INT/LIT") == 0) return OM_CODEC_PCM_S16LE;
    if (strcmp(id, "A_PCM/INT/BIG") == 0) return OM_CODEC_PCM_S16BE;
    if (strcmp(id, "A_PCM/FLOAT/IEEE") == 0) return OM_CODEC_PCM_F32LE;
    if (strcmp(id, "A_AC3") == 0) return OM_CODEC_AC3;
    if (strcmp(id, "A_EAC3") == 0) return OM_CODEC_EAC3;
    if (strcmp(id, "A_TRUEHD") == 0) return OM_CODEC_TRUEHD;
    if (strcmp(id, "A_DTS") == 0) return OM_CODEC_DTS;
    if (strcmp(id, "A_DTS/EXPRESS") == 0) return OM_CODEC_DTS;
    if (strcmp(id, "A_DTS/LOSSLESS") == 0) return OM_CODEC_DTS;
    if (strcmp(id, "A_DTS/HD") == 0) return OM_CODEC_DTS;

    if (strcmp(id, "S_TEXT/UTF8") == 0) return OM_CODEC_SUBRIP;
    if (strcmp(id, "S_TEXT/ASS") == 0) return OM_CODEC_ASS;
    if (strcmp(id, "S_TEXT/SSA") == 0) return OM_CODEC_SSA;
    if (strcmp(id, "S_TEXT/WEBVTT") == 0) return OM_CODEC_WEBVTT;
    if (strcmp(id, "S_HDMV/PGS") == 0) return OM_CODEC_HDMV_PGS;
    if (strcmp(id, "S_VOBSUB") == 0) return OM_CODEC_VOBSUB;

    return OM_CODEC_NONE;
  }
};

// Holds what libwebm writes until the muxer flushes it, so the block a frame has just gone into
// can still be changed: libwebm only writes blocks in timestamp order, and a frame that shows
// later than it decodes gets its presentation time put into the block afterwards.
class OutputStreamMkvWriter final : public mkvmuxer::IMkvWriter {
  std::unique_ptr<OutputStream> output_;
  std::vector<uint8_t> held_;
  bool failed_ = false;
  // libwebm keeps room for five seek entries at the start of the segment and fills it in at the
  // end: where the segment's payload and that room start and end, and a copy of what went in.
  int64_t payload_pos_ = -1;
  int64_t seek_room_end_ = -1;
  std::vector<uint8_t> seek_room_;

public:
  explicit OutputStreamMkvWriter(std::unique_ptr<OutputStream> output)
      : output_(std::move(output)) {}

  ~OutputStreamMkvWriter() override { flush(); }

  auto Write(const void* buf, mkvmuxer::uint32 len) -> mkvmuxer::int32 override {
    if (!output_ || !output_->isValid() || !buf || len == 0 || failed_) return -1;
    const auto* bytes = static_cast<const uint8_t*>(buf);
    if (seek_room_end_ > payload_pos_) {
      const int64_t at = Position();
      const int64_t from = std::max(at, payload_pos_);
      const int64_t to = std::min<int64_t>(at + len, seek_room_end_);
      if (from < to) {
        std::copy(bytes + (from - at), bytes + (to - at), seek_room_.begin() + (from - payload_pos_));
      }
    }
    held_.insert(held_.end(), bytes, bytes + len);
    return 0;
  }

  auto Position() const -> mkvmuxer::int64 override {
    if (!output_) return -1;
    return output_->tell() + static_cast<mkvmuxer::int64>(held_.size());
  }

  auto Position(mkvmuxer::int64 position) -> mkvmuxer::int32 override {
    if (!output_ || !output_->canSeek() || !flush()) return -1;
    return output_->seek(position, Whence::BEG) ? 0 : -1;
  }

  auto Seekable() const -> bool override {
    return output_ && output_->canSeek();
  }

  void ElementStartNotify(mkvmuxer::uint64 element_id, mkvmuxer::int64 position) override {
    if (element_id == libwebm::kMkvSegment && payload_pos_ < 0) {
      payload_pos_ = position + 4 + 8; // the ID, then a size libwebm always codes in 8 bytes
    } else if (element_id == libwebm::kMkvInfo && payload_pos_ >= 0 && seek_room_end_ < 0) {
      // The room is all that comes before the Info, which libwebm writes right after it.
      seek_room_end_ = position;
      seek_room_.assign(static_cast<size_t>(std::max<int64_t>(position - payload_pos_, 0)), 0);
    }
  }

  // Swaps the seek entry for `replaced` for one to `id` at file offset `position`, and gives the
  // segment its size up to `end`: for an element written after libwebm has finished, which has
  // no room for a sixth entry. Returns false when the seek head is not as libwebm writes it.
  auto reindex(uint32_t replaced, uint32_t id, int64_t position, int64_t end) -> bool {
    if (!output_ || !output_->canSeek() || seek_room_.empty() || !flush()) return false;
    const std::span<const uint8_t> room = seek_room_;

    // The seek head as it stands: SeekHead { Seek { SeekID, SeekPosition } ... }.
    size_t pos = 0;
    uint64_t head_size = 0;
    if (readId(room, pos) != libwebm::kMkvSeekHead || !readSize(room, pos, head_size) ||
        head_size > room.size() - pos) {
      return false;
    }
    std::vector<std::pair<uint64_t, uint64_t>> entries; // (ID, offset in the segment)
    const size_t head_end = pos + head_size;
    while (pos < head_end) {
      uint64_t seek_size = 0;
      if (readId(room, pos) != libwebm::kMkvSeek || !readSize(room, pos, seek_size) || seek_size > head_end - pos) {
        return false;
      }
      const size_t seek_end = pos + seek_size;
      std::pair<uint64_t, uint64_t> entry {0, 0};
      while (pos < seek_end) {
        const uint64_t child = readId(room, pos);
        uint64_t size = 0;
        if (!readSize(room, pos, size) || size > 8 || size > seek_end - pos) return false;
        uint64_t value = 0;
        for (uint64_t i = 0; i < size; ++i) value = value << 8 | room[pos + i];
        pos += size;
        if (child == libwebm::kMkvSeekID) entry.first = value;
        if (child == libwebm::kMkvSeekPosition) entry.second = value;
      }
      if (entry.first != replaced) entries.push_back(entry);
    }
    entries.emplace_back(id, static_cast<uint64_t>(position - payload_pos_));

    // Laid out again, the rest of the room a Void: one of at least two bytes, so a single byte
    // left over goes into a wider position instead.
    std::vector<uint8_t> out;
    for (int widen = 0; widen < 2; ++widen) {
      std::vector<uint8_t> body;
      for (size_t i = 0; i < entries.size(); ++i) {
        std::vector<uint8_t> seek;
        putUInt(seek, libwebm::kMkvSeekID, entries[i].first, 0);
        putUInt(seek, libwebm::kMkvSeekPosition, entries[i].second, i == 0 ? widen : 0);
        putId(body, libwebm::kMkvSeek);
        putSize(body, seek.size());
        body.insert(body.end(), seek.begin(), seek.end());
      }
      out.clear();
      putId(out, libwebm::kMkvSeekHead);
      putSize(out, body.size());
      out.insert(out.end(), body.begin(), body.end());
      if (out.size() > room.size()) return false;
      if (room.size() - out.size() != 1) break;
    }
    const size_t left = room.size() - out.size();
    if (left == 1) return false;
    if (left > 0) {
      out.push_back(static_cast<uint8_t>(libwebm::kMkvVoid));
      if (left - 2 < 0x7F) {
        out.push_back(static_cast<uint8_t>(0x80 | (left - 2)));
      } else {
        out.push_back(0x01); // an 8-byte size
        for (int shift = 48; shift >= 0; shift -= 8) out.push_back(static_cast<uint8_t>((left - 9) >> shift));
      }
      out.resize(room.size(), 0);
    }

    std::array<uint8_t, 8> size_field {0x01};
    const auto segment_size = static_cast<uint64_t>(end - payload_pos_);
    for (int i = 1; i < 8; ++i) size_field[i] = static_cast<uint8_t>(segment_size >> (8 * (7 - i)));

    const bool ok = output_->seek(payload_pos_ - 8, Whence::BEG) && output_->write(size_field) == size_field.size() &&
                    output_->write(out) == out.size();
    return output_->seek(end, Whence::BEG) && ok;
  }

  // What has been written and not yet flushed.
  auto held() -> std::span<uint8_t> { return held_; }

  auto flush() -> bool {
    if (!held_.empty() && output_ && !failed_) {
      failed_ = output_->write(held_) != held_.size();
    }
    held_.clear();
    return !failed_;
  }

private:
  static auto readId(std::span<const uint8_t> data, size_t& pos) -> uint64_t {
    if (pos >= data.size() || data[pos] == 0) return 0;
    const int length = std::countl_zero(data[pos]) + 1;
    if (length > 4 || pos + length > data.size()) return 0;
    uint64_t id = 0;
    for (int i = 0; i < length; ++i) id = id << 8 | data[pos++];
    return id;
  }

  static auto readSize(std::span<const uint8_t> data, size_t& pos, uint64_t& size) -> bool {
    if (pos >= data.size() || data[pos] == 0) return false;
    const int length = std::countl_zero(data[pos]) + 1;
    if (pos + length > data.size()) return false;
    size = data[pos++] & (0xFF >> length);
    for (int i = 1; i < length; ++i) size = size << 8 | data[pos++];
    return true;
  }

  static void putId(std::vector<uint8_t>& out, uint64_t id) {
    int bytes = 1;
    while (bytes < 4 && (id >> (8 * bytes)) != 0) ++bytes;
    for (int i = bytes - 1; i >= 0; --i) out.push_back(static_cast<uint8_t>(id >> (8 * i)));
  }

  static void putSize(std::vector<uint8_t>& out, uint64_t size) {
    if (size < 0x7F) {
      out.push_back(static_cast<uint8_t>(0x80 | size));
    } else {
      out.push_back(static_cast<uint8_t>(0x40 | (size >> 8)));
      out.push_back(static_cast<uint8_t>(size));
    }
  }

  // An unsigned integer element in as few bytes as hold it, plus `extra`.
  static void putUInt(std::vector<uint8_t>& out, uint64_t id, uint64_t value, int extra) {
    int bytes = 1;
    while (bytes < 8 && (value >> (8 * bytes)) != 0) ++bytes;
    bytes = std::min(bytes + extra, 8);
    putId(out, id);
    putSize(out, static_cast<uint64_t>(bytes));
    for (int i = bytes - 1; i >= 0; --i) out.push_back(static_cast<uint8_t>(value >> (8 * i)));
  }
};

// ---- Subtitles, as Matroska's text codecs carry them --------------------------------------------

// The text of a 3GPP timed text sample: a 16-bit length, the text in UTF-8 or UTF-16 with a byte
// order mark, then style boxes Matroska has no place for.
static auto tx3gText(std::span<const uint8_t> sample) -> std::string {
  if (sample.size() < 2) return {};
  const size_t length = std::min<size_t>((size_t {sample[0]} << 8) | sample[1], sample.size() - 2);
  const auto text = sample.subspan(2, length);
  if (text.size() < 2 || !((text[0] == 0xFE && text[1] == 0xFF) || (text[0] == 0xFF && text[1] == 0xFE))) {
    return {reinterpret_cast<const char*>(text.data()), text.size()};
  }
  const bool big_endian = text[0] == 0xFE;
  std::string out;
  for (size_t i = 2; i + 1 < text.size(); i += 2) {
    uint32_t c = big_endian ? (text[i] << 8 | text[i + 1]) : (text[i + 1] << 8 | text[i]);
    if (c >= 0xD800 && c < 0xDC00 && i + 3 < text.size()) {
      const uint32_t low = big_endian ? (text[i + 2] << 8 | text[i + 3]) : (text[i + 3] << 8 | text[i + 2]);
      if (low >= 0xDC00 && low < 0xE000) {
        c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
        i += 2;
      }
    }
    if (c < 0x80) {
      out += static_cast<char>(c);
    } else if (c < 0x800) {
      out += static_cast<char>(0xC0 | c >> 6);
      out += static_cast<char>(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
      out += static_cast<char>(0xE0 | c >> 12);
      out += static_cast<char>(0x80 | (c >> 6 & 0x3F));
      out += static_cast<char>(0x80 | (c & 0x3F));
    } else {
      out += static_cast<char>(0xF0 | c >> 18);
      out += static_cast<char>(0x80 | (c >> 12 & 0x3F));
      out += static_cast<char>(0x80 | (c >> 6 & 0x3F));
      out += static_cast<char>(0x80 | (c & 0x3F));
    }
  }
  return out;
}

// The cue text of an ISO BMFF WebVTT sample: the payl boxes of its vttc boxes. Empty for a vtte,
// which only fills a gap. nullopt when the sample is not boxes, so already plain text.
static auto wvttText(std::span<const uint8_t> sample) -> std::optional<std::string> {
  auto boxes = [](std::span<const uint8_t> data, auto&& visit) -> bool {
    size_t pos = 0;
    while (pos + 8 <= data.size()) {
      const size_t size = (size_t {data[pos]} << 24) | (size_t {data[pos + 1]} << 16) |
                          (size_t {data[pos + 2]} << 8) | data[pos + 3];
      if (size < 8 || pos + size > data.size()) return false;
      visit(std::string_view(reinterpret_cast<const char*>(data.data() + pos + 4), 4),
            data.subspan(pos + 8, size - 8));
      pos += size;
    }
    return pos == data.size();
  };
  bool known = false;
  std::string text;
  const bool tiled = boxes(sample, [&](std::string_view type, std::span<const uint8_t> body) {
    if (type == "vtte") known = true;
    if (type != "vttc") return;
    known = true;
    boxes(body, [&](std::string_view inner, std::span<const uint8_t> payload) {
      if (inner != "payl") return;
      if (!text.empty()) text += '\n';
      text.append(reinterpret_cast<const char*>(payload.data()), payload.size());
    });
  });
  if (!tiled || !known) return std::nullopt;
  return text;
}

// An ASS event the way S_TEXT/ASS stores it: ReadOrder, Layer, Style, Name, MarginL, MarginR,
// MarginV, Effect, Text, the times being the block's. A script's "Dialogue:" line loses its
// Start and End fields and gains the read order; anything else is taken to be stored that way.
static auto assBlockText(std::string_view event, int64_t read_order) -> std::string {
  constexpr std::string_view DIALOGUE = "Dialogue:";
  if (!event.starts_with(DIALOGUE)) return std::string(event);
  event.remove_prefix(DIALOGUE.size());
  while (!event.empty() && event.front() == ' ') event.remove_prefix(1);
  while (!event.empty() && (event.back() == '\n' || event.back() == '\r')) event.remove_suffix(1);
  // Layer, Start, End, then the rest from Style on.
  const size_t layer_end = event.find(',');
  const size_t start_end = layer_end == std::string_view::npos ? layer_end : event.find(',', layer_end + 1);
  const size_t end_end = start_end == std::string_view::npos ? start_end : event.find(',', start_end + 1);
  if (end_end == std::string_view::npos) return std::string(event);
  return std::format("{},{},{}", read_order, event.substr(0, layer_end), event.substr(end_end + 1));
}

// What a player needs to show ASS with no script header of its own.
static constexpr std::string_view DEFAULT_ASS_HEADER =
    "[Script Info]\r\nScriptType: v4.00+\r\nPlayResX: 384\r\nPlayResY: 288\r\nScaledBorderAndShadow: yes\r\n\r\n"
    "[V4+ Styles]\r\nFormat: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, "
    "Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
    "MarginL, MarginR, MarginV, Encoding\r\n"
    "Style: Default,Arial,16,&Hffffff,&Hffffff,&H0,&H0,0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,0\r\n\r\n"
    "[Events]\r\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\r\n";

class MatroskaMuxer final : public BaseMuxer {
  // A packet waiting for its turn: libwebm takes frames of all tracks in one non-decreasing
  // order of time, and refuses the rest.
  struct Pending {
    int32_t track = -1;
    int64_t order_ns = 0;    // when it goes in: decode time, or the block time it will have
    int64_t pts_ns = 0;
    int64_t duration_ns = 0;
    bool keyframe = false;
    int64_t discard_ns = 0;  // DiscardPadding: decoded sound past the end of the track
    std::vector<uint8_t> data;
  };

  struct TrackState {
    uint64_t number = 0;
    OMMediaType type = OM_MEDIA_NONE;
    OMCodecId codec = OM_CODEC_NONE;
    Rational time_base {};
    // Priming the packets' times count, ENCODER_DELAY; with what was stamped before zero, the
    // CodecDelay a player subtracts from every block time.
    int64_t encoder_delay_ns = 0;
    // Priming stamped before zero, moved after it, since a Matroska block of the first cluster
    // cannot come before the cluster.
    int64_t priming_shift_ns = 0;
    bool seen = false;
    int64_t next_ns = 0;       // where a packet with no time at all goes
    size_t queued = 0;         // its packets in queue_
    // Whether its decode times are to be derived: -1 undecided until its first packet.
    int8_t derive_dts = -1;
    // Video with no decode times, waiting until enough later frames are known to give one.
    std::deque<Pending> reorder;
    int64_t last_derived_ns = std::numeric_limits<int64_t>::min();
    int64_t read_order = 0;    // of ASS events
    // Audio: the rate its frames decode at, the padding ENCODER_PADDING states, and its latest
    // packet, kept back until the next one shows it is not the last.
    uint32_t rate = 0;
    int64_t padding_ns = 0;
    std::optional<Pending> last;
  };

  // Frames that show in another order than they decode get a decode time from the smallest
  // presentation time among this many frames.
  static constexpr size_t REORDER_WINDOW = 16;
  // How far apart in time the tracks may get before the queue goes on without the one behind.
  static constexpr int64_t MAX_INTERLEAVE_NS = 10'000'000'000LL;

  std::unique_ptr<OutputStreamMkvWriter> mkv_writer_;
  std::unique_ptr<mkvmuxer::Segment> segment_;
  std::vector<TrackState> states_;
  std::map<std::pair<int64_t, uint64_t>, Pending> queue_; // by (order, arrival)
  uint64_t arrivals_ = 0;
  int32_t next_track_index_ = 0;
  static constexpr int64_t kDefaultTimecodeScale = 1'000'000LL;
  bool writing_started_ = false;
  // Added to every time so that none falls before zero.
  int64_t start_shift_ns_ = 0;
  uint64_t last_fed_ns_ = 0;
  uint64_t end_ns_ = 0;
  bool warned_late_ = false;
  // Cue times libwebm takes from the decode time of a keyframe, by (track, timecode), and the
  // presentation timecode that goes there instead.
  std::map<std::pair<uint64_t, uint64_t>, uint64_t> cue_times_;
  // Chapters and tags go into the segment header, which libwebm writes with the first frame.
  Dictionary metadata_;
  std::vector<Chapter> chapters_;
  // libwebm's seek head holds five entries: Info, Tracks, the first Cluster and Cues leave room
  // for Chapters or Tags, not both. With chapters the tags are written after everything else.
  std::unique_ptr<mkvmuxer::Tags> trailing_tags_;
  bool header_described_ = false;

public:
  MatroskaMuxer() = default;
  ~MatroskaMuxer() override { close(); }

  auto open(std::unique_ptr<OutputStream> output) -> OMError override {
    if (!output || !output->isValid()) {
      log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "Invalid output stream provided");
      return OM_IO_INVALID_STREAM;
    }

    mkv_writer_ = std::make_unique<OutputStreamMkvWriter>(std::move(output));

    segment_ = std::make_unique<mkvmuxer::Segment>();
    if (!segment_->Init(mkv_writer_.get())) {
      log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "Failed to initialize Matroska segment");
      return OM_FORMAT_MUXING_FAILED;
    }

    segment_->set_mode(mkvmuxer::Segment::kFile);

    segment_->OutputCues(true);

    mkvmuxer::SegmentInfo* info = segment_->GetSegmentInfo();
    if (info) {
      info->set_timecode_scale(kDefaultTimecodeScale);
      info->set_writing_app("OpenMedia");
    }

    opened_ = true;
    finalized_ = false;
    resetState();

    return OM_SUCCESS;
  }

  auto setMetadata(const Dictionary& metadata) -> OMError override {
    if (writing_started_ || finalized_) {
      log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "Matroska muxer: metadata goes in before the first packet");
      return OM_COMMON_INVALID_ARGUMENT;
    }
    metadata_ = metadata;
    return OM_SUCCESS;
  }

  auto setChapters(std::span<const Chapter> chapters) -> OMError override {
    if (writing_started_ || finalized_) {
      log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "Matroska muxer: chapters go in before the first packet");
      return OM_COMMON_INVALID_ARGUMENT;
    }
    chapters_.assign(chapters.begin(), chapters.end());
    std::ranges::stable_sort(chapters_, {}, &Chapter::start_us);
    return OM_SUCCESS;
  }

  void close() override {
    if (opened_ && !finalized_) {
      finalize();
    }
    segment_.reset();
    mkv_writer_.reset();
    resetState();
    BaseMuxer::close();
  }

  auto finalize() -> OMError override {
    if (finalized_ || !segment_) {
      return OM_SUCCESS;
    }

    // What the reorder windows and the interleaving queue still hold.
    for (size_t i = 0; i < states_.size(); ++i) {
      while (!states_[i].reorder.empty()) releaseReordered(static_cast<int32_t>(i));
      if (states_[i].last) {
        Pending last = std::move(*states_[i].last);
        states_[i].last.reset();
        trimLast(states_[i], last);
        enqueue(std::move(last));
      }
    }
    if (const OMError err = drain(true); err != OM_SUCCESS) return err;

    if (!writing_started_) {
      log(OM_CATEGORY_MUXER, OM_LEVEL_WARNING, "Finalizing muxer without writing any frames");
      startWriting();
    }

    // Seek to a keyframe's presentation time, which the cues otherwise give as its decode time.
    if (mkvmuxer::Cues* cues = segment_->GetCues()) {
      for (int32_t i = 0; i < cues->cue_entries_size(); ++i) {
        mkvmuxer::CuePoint* cue = cues->GetCueByIndex(i);
        if (!cue) continue;
        const auto it = cue_times_.find({cue->track(), cue->time()});
        if (it != cue_times_.end()) cue->set_time(it->second);
      }
    }
    // The last frame to show is not always the last to decode, which is all libwebm goes by.
    const uint64_t scale = timecodeScale();
    if (end_ns_ > 0) segment_->set_duration(static_cast<double>(end_ns_) / static_cast<double>(scale));

    const bool finalized = segment_->Finalize();
    bool flushed = mkv_writer_->flush();
    if (finalized && flushed && trailing_tags_ && trailing_tags_->Count() > 0) {
      // The tags that had no seek entry left in the header go last, in the place of the entry
      // for the first cluster, which no player needs.
      const int64_t tags_at = mkv_writer_->Position();
      flushed = trailing_tags_->Write(mkv_writer_.get()) && mkv_writer_->flush();
      if (flushed && !mkv_writer_->reindex(libwebm::kMkvCluster, libwebm::kMkvTags, tags_at, mkv_writer_->Position())) {
        log(OM_CATEGORY_MUXER, OM_LEVEL_WARNING, "Matroska muxer: tags written after the clusters without a seek entry");
      }
    }
    if (!finalized || !flushed) {
      log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "Failed to finalize Matroska segment");
      return OM_FORMAT_MUXING_FAILED;
    }

    finalized_ = true;
    return OM_SUCCESS;
  }

  auto addTrack(const Track& track) -> int32_t override {
    if (!opened_ || finalized_ || writing_started_) {
      log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "Cannot add track: muxer not in valid state");
      return -1;
    }

    uint64_t track_number = 0;

    if (track.format.type == OM_MEDIA_VIDEO) {
      track_number = addVideoTrack(track);
    } else if (track.format.type == OM_MEDIA_AUDIO) {
      track_number = addAudioTrack(track);
    } else if (track.format.type == OM_MEDIA_SUBTITLE) {
      track_number = addSubtitleTrack(track);
    } else {
      log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "Unsupported track type for Matroska muxing");
      return -1;
    }

    if (track_number == 0) {
      log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "Failed to add track to Matroska segment");
      return -1;
    }
    nameTrack(segment_->GetTrackByNumber(track_number), track);

    const int32_t track_index = next_track_index_++;

    TrackState state;
    state.number = track_number;
    state.type = track.format.type;
    state.codec = track.format.codec_id;
    state.time_base = track.time_base;
    if (track.format.type == OM_MEDIA_AUDIO) {
      const uint32_t rate = track.format.codec_id == OM_CODEC_OPUS ? 48000 : track.format.audio.sample_rate;
      const int32_t delay = track.metadata.getInt32(ENCODER_DELAY, 0);
      if (delay > 0 && rate > 0) state.encoder_delay_ns = static_cast<int64_t>(delay) * 1'000'000'000LL / rate;
      const int32_t padding = track.metadata.getInt32(ENCODER_PADDING, 0);
      if (padding > 0 && rate > 0) state.padding_ns = static_cast<int64_t>(padding) * 1'000'000'000LL / rate;
      state.rate = rate;
    }
    states_.push_back(std::move(state));

    Track stored_track = track;
    stored_track.index = track_index;
    tracks_.push_back(stored_track);

    return track_index;
  }

  auto writePacket(const Packet& packet) -> OMError override {
    if (!opened_ || finalized_) {
      log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "Cannot write packet: muxer not in valid state");
      return OM_FORMAT_MUXING_FAILED;
    }

    if (packet.stream_index < 0 || packet.stream_index >= static_cast<int32_t>(states_.size())) {
      log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, std::format("No track found for stream index, {}", packet.stream_index));
      return OM_FORMAT_STREAM_NOT_FOUND;
    }

    TrackState& st = states_[static_cast<size_t>(packet.stream_index)];
    if (st.time_base.num <= 0 || st.time_base.den <= 0) {
      log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "Track has no valid time base");
      return OM_FORMAT_INVALID_TIMESTAMP;
    }

    // -1 means unset; any other time, negative ones included, is a time.
    const bool has_pts = packet.pts != -1;
    const bool has_dts = packet.dts != -1;
    Pending p;
    p.track = packet.stream_index;
    p.pts_ns = has_pts ? toNs(packet.pts, st.time_base) : has_dts ? toNs(packet.dts, st.time_base) : st.next_ns;
    p.duration_ns = packet.duration > 0 ? toNs(packet.duration, st.time_base) : 0;
    p.keyframe = packet.is_keyframe;
    st.next_ns = p.pts_ns + p.duration_ns;

    if (st.type == OM_MEDIA_SUBTITLE) {
      std::optional<std::string> text = subtitleText(st, packet.bytes);
      if (!text) return OM_SUCCESS; // a gap between cues, which Matroska leaves empty
      p.data.assign(text->begin(), text->end());
    } else {
      p.data.assign(packet.bytes.begin(), packet.bytes.end());
    }

    if (st.type == OM_MEDIA_AUDIO) {
      // Priming before zero: the first packet has the earliest time, and the header, CodecDelay
      // included, is not out until every track has had one.
      if (!st.seen && !writing_started_ && p.pts_ns < 0) st.priming_shift_ns = -p.pts_ns;
      p.order_ns = p.pts_ns + st.priming_shift_ns;
    } else if (st.type == OM_MEDIA_VIDEO) {
      if (st.derive_dts < 0) {
        // A codec that may reorder frames, without decode times of its own: the Matroska demuxer
        // stamps each frame's presentation time as its decode time too.
        const OMCodecId c = st.codec;
        const bool reorders = c == OM_CODEC_H264 || c == OM_CODEC_HEVC || c == OM_CODEC_VVC ||
                              c == OM_CODEC_MPEG4 || c == OM_CODEC_H262 || c == OM_CODEC_EVC;
        st.derive_dts = reorders && has_pts && (!has_dts || packet.dts == packet.pts) ? 1 : 0;
      }
      if (st.derive_dts == 1 || !has_dts) {
        st.seen = true;
        st.reorder.push_back(std::move(p));
        if (st.reorder.size() > REORDER_WINDOW) releaseReordered(packet.stream_index);
        return drain(false);
      }
      // Frames that had no decode time go first, in the order they came.
      while (!st.reorder.empty()) releaseReordered(packet.stream_index);
      p.order_ns = toNs(packet.dts, st.time_base);
    } else {
      p.order_ns = p.pts_ns;
    }
    st.seen = true;
    if (st.type == OM_MEDIA_AUDIO) {
      // Only the last packet carries the padding, and which one that is shows at the end.
      std::optional<Pending> previous = std::exchange(st.last, std::move(p));
      if (previous) enqueue(std::move(*previous));
      return drain(false);
    }
    enqueue(std::move(p));
    return drain(false);
  }

private:
  void resetState() {
    states_.clear();
    queue_.clear();
    arrivals_ = 0;
    next_track_index_ = 0;
    writing_started_ = false;
    start_shift_ns_ = 0;
    last_fed_ns_ = 0;
    end_ns_ = 0;
    warned_late_ = false;
    cue_times_.clear();
    header_described_ = false;
    metadata_ = {};
    chapters_.clear();
    trailing_tags_.reset();
  }

  auto timecodeScale() const -> uint64_t {
    const mkvmuxer::SegmentInfo* info = segment_ ? segment_->GetSegmentInfo() : nullptr;
    return info && info->timecode_scale() > 0 ? info->timecode_scale() : kDefaultTimecodeScale;
  }

  // Floored, so that order is kept before zero too.
  static auto toNs(int64_t ts, Rational tb) -> int64_t {
    if (tb.num <= 0) return 0;
    return mulDivFloor(ts, int64_t {tb.num} * 1'000'000'000LL, tb.den);
  }

  void enqueue(Pending p) {
    ++states_[static_cast<size_t>(p.track)].queued;
    const int64_t order = p.order_ns;
    queue_.emplace(std::pair {order, arrivals_++}, std::move(p));
  }

  // The last packet of an audio track: what it decodes to past the end of the sound, as the
  // stated padding or as a duration short of the frame's, becomes its DiscardPadding, and its
  // duration what is left.
  static void trimLast(const TrackState& st, Pending& p) {
    if (st.rate == 0) return;
    constexpr int64_t NS = 1'000'000'000LL;
    const uint32_t samples = audioFrameSamples(st.codec, p.data);
    const int64_t full_ns = samples ? static_cast<int64_t>(samples) * NS / st.rate : p.duration_ns;
    if (full_ns <= 0) return;
    const int64_t shortfall = p.duration_ns > 0 ? full_ns - p.duration_ns : 0;
    int64_t discard = std::clamp<int64_t>(std::max(shortfall, st.padding_ns), 0, full_ns);
    // In whole samples: a duration in milliseconds says the end only to within one.
    discard = (discard * st.rate + NS / 2) / NS * NS / st.rate;
    if (discard <= 0) return;
    p.discard_ns = discard;
    p.duration_ns = full_ns - discard;
  }

  // The oldest frame of a track without decode times goes on with the earliest presentation time
  // among the frames known: no later than its own, and no earlier than the one before.
  void releaseReordered(int32_t track) {
    TrackState& st = states_[static_cast<size_t>(track)];
    if (st.reorder.empty()) return;
    int64_t earliest = st.reorder.front().pts_ns;
    for (const Pending& p : st.reorder) earliest = std::min(earliest, p.pts_ns);
    Pending p = std::move(st.reorder.front());
    st.reorder.pop_front();
    p.order_ns = std::max(earliest, st.last_derived_ns);
    st.last_derived_ns = p.order_ns;
    enqueue(std::move(p));
  }

  // The next frame may go once every audio and video track has one waiting, or once the queue
  // spans so much time that a track still behind has most likely ended.
  auto ready() const -> bool {
    if (queue_.empty()) return false;
    const int64_t span = queue_.rbegin()->first.first - queue_.begin()->first.first;
    if (span > MAX_INTERLEAVE_NS) return true;
    return std::all_of(states_.begin(), states_.end(), [](const TrackState& st) {
      return (st.type != OM_MEDIA_AUDIO && st.type != OM_MEDIA_VIDEO) || st.queued > 0;
    });
  }

  auto drain(bool all) -> OMError {
    while (!queue_.empty() && (all || ready())) {
      if (!writing_started_) startWriting();
      Pending p = std::move(queue_.begin()->second);
      queue_.erase(queue_.begin());
      --states_[static_cast<size_t>(p.track)].queued;
      if (const OMError err = writeFrame(p); err != OM_SUCCESS) return err;
    }
    return OM_SUCCESS;
  }

  // Before the first frame, which writes the header: the shift that keeps every time at or past
  // zero, and each audio track's CodecDelay.
  void startWriting() {
    int64_t earliest = 0;
    for (const auto& [key, p] : queue_) {
      const TrackState& st = states_[static_cast<size_t>(p.track)];
      if (st.type != OM_MEDIA_AUDIO) earliest = std::min(earliest, p.pts_ns);
    }
    start_shift_ns_ = -earliest;

    for (const TrackState& st : states_) {
      if (st.type != OM_MEDIA_AUDIO) continue;
      auto* track = segment_->GetTrackByNumber(st.number);
      if (!track) continue;
      const int64_t delay = st.encoder_delay_ns + st.priming_shift_ns;
      if (delay > 0) track->set_codec_delay(static_cast<uint64_t>(delay));
      // What the Opus mapping asks of a player that seeks: 80 ms of sound decoded and dropped.
      if (st.codec == OM_CODEC_OPUS) track->set_seek_pre_roll(80'000'000ULL);
    }

    // libwebm defaults to 30-second clusters. Audio-only cues index those
    // clusters, so use a one-second interval to keep seeking responsive.
    // Video retains its GOP boundaries.
    if (std::none_of(states_.begin(), states_.end(), [](const TrackState& st) { return st.type == OM_MEDIA_VIDEO; })) {
      segment_->set_max_cluster_duration(1'000'000'000ULL);
    }

    describeHeader();
    writing_started_ = true;
  }

  auto writeFrame(const Pending& p) -> OMError {
    if (!writing_started_) startWriting();
    const TrackState& st = states_[static_cast<size_t>(p.track)];

    // Decode times may start before zero where presentation times do not.
    int64_t order = std::max<int64_t>(p.order_ns + start_shift_ns_, 0);
    if (order < static_cast<int64_t>(last_fed_ns_)) {
      // Only a packet that came after the queue had moved on without its track.
      if (!warned_late_) {
        log(OM_CATEGORY_MUXER, OM_LEVEL_WARNING, "Matroska muxer: packet arrived too late, its time moves up");
        warned_late_ = true;
      }
      order = static_cast<int64_t>(last_fed_ns_);
    }
    const auto fed = static_cast<uint64_t>(order);
    last_fed_ns_ = fed;
    const uint64_t scale = timecodeScale();
    uint64_t shown = fed;

    bool added = false;
    if (st.type == OM_MEDIA_SUBTITLE) {
      added = segment_->AddMetadata(p.data.data(), p.data.size(), st.number, fed,
                                    static_cast<uint64_t>(std::max<int64_t>(p.duration_ns, 0)));
    } else if (p.discard_ns > 0) {
      // A BlockGroup: DiscardPadding, and the duration of what is left to hear.
      mkvmuxer::Frame frame;
      added = frame.Init(p.data.data(), p.data.size());
      if (added) {
        frame.set_track_number(st.number);
        frame.set_timestamp(fed);
        frame.set_is_key(p.keyframe);
        frame.set_discard_padding(p.discard_ns);
        if (p.duration_ns > 0) frame.set_duration(static_cast<uint64_t>(p.duration_ns));
        added = segment_->AddGenericFrame(&frame);
      }
    } else {
      added = segment_->AddFrame(p.data.data(), p.data.size(), st.number, fed, p.keyframe);
    }
    if (added && st.type == OM_MEDIA_VIDEO) {
      // libwebm went by the decode time; the block's own is the presentation time.
      shown = static_cast<uint64_t>(std::max<int64_t>(p.pts_ns + start_shift_ns_, 0));
      const int64_t delta = static_cast<int64_t>(shown / scale) - static_cast<int64_t>(fed / scale);
      if (delta != 0 && !setBlockTime(p, delta)) {
        log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "Matroska muxer: cannot give a frame its presentation time");
        return OM_FORMAT_MUXING_FAILED;
      }
      if (p.keyframe) cue_times_.emplace(std::pair {st.number, fed / scale}, shown / scale);
    }
    if (!added || !mkv_writer_->flush()) {
      log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "Failed to add frame to Matroska segment");
      return OM_FORMAT_MUXING_FAILED;
    }
    end_ns_ = std::max(end_ns_, shown + static_cast<uint64_t>(std::max<int64_t>(p.duration_ns, 0)));
    return OM_SUCCESS;
  }

  // A video frame is the last thing libwebm writes when it takes one, as a SimpleBlock: its
  // timecode, flags and then the frame, so the timecode sits just before the frame's bytes.
  auto setBlockTime(const Pending& p, int64_t delta) -> bool {
    const std::span<uint8_t> held = mkv_writer_->held();
    const size_t size = p.data.size();
    if (held.size() < size + 3) return false;
    const size_t at = held.size() - size - 3;
    if (!std::equal(p.data.begin(), p.data.end(), held.begin() + static_cast<ptrdiff_t>(at + 3))) return false;
    if (((held[at + 2] & 0x80) != 0) != p.keyframe) return false;
    const int64_t relative = static_cast<int16_t>(held[at] << 8 | held[at + 1]) + delta;
    if (relative < std::numeric_limits<int16_t>::min() || relative > std::numeric_limits<int16_t>::max()) return false;
    const auto value = static_cast<uint16_t>(static_cast<int16_t>(relative));
    held[at] = static_cast<uint8_t>(value >> 8);
    held[at + 1] = static_cast<uint8_t>(value);
    return true;
  }

  // A cue's text as the track's Matroska codec carries it; nullopt for none at all.
  auto subtitleText(TrackState& st, std::span<const uint8_t> bytes) -> std::optional<std::string> {
    std::string text;
    if (st.codec == OM_CODEC_MOV_TEXT) {
      text = tx3gText(bytes);
    } else if (st.codec == OM_CODEC_WEBVTT) {
      text = wvttText(bytes).value_or(std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    } else {
      text.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
      if (st.codec == OM_CODEC_ASS || st.codec == OM_CODEC_SSA) text = assBlockText(text, st.read_order++);
    }
    if (text.empty()) return std::nullopt;
    return text;
  }

  // Tags, the creation date and chapters, for the header the first frame writes.
  void describeHeader() {
    if (header_described_) return;
    header_described_ = true;

    // libwebm's tags carry no targets, so they all describe the file.
    static const struct {
      const Key& key;
      const char* name;
    } TAGS[] = {
        {TITLE, "TITLE"},
        {ARTIST, "ARTIST"},
        {ALBUM_ARTIST, "ALBUM_ARTIST"},
        {ALBUM, "ALBUM"},
        {GENRE, "GENRE"},
        {DATE, "DATE_RELEASED"},
        {COMMENT, "COMMENT"},
        {DESCRIPTION, "DESCRIPTION"},
        {COMPOSER, "COMPOSER"},
        {COPYRIGHT, "COPYRIGHT"},
        {LYRICS, "LYRICS"},
        {PUBLISHER, "PUBLISHER"},
        {TRACK_NUMBER, "PART_NUMBER"},
        {TRACK_TOTAL, "TOTAL_PARTS"},
        {BPM, "BPM"},
        {REPLAYGAIN_TRACK_GAIN, "REPLAYGAIN_TRACK_GAIN"},
        {REPLAYGAIN_TRACK_PEAK, "REPLAYGAIN_TRACK_PEAK"},
        {REPLAYGAIN_ALBUM_GAIN, "REPLAYGAIN_ALBUM_GAIN"},
        {REPLAYGAIN_ALBUM_PEAK, "REPLAYGAIN_ALBUM_PEAK"},
        {R128_TRACK_GAIN, "R128_TRACK_GAIN"},
        {R128_ALBUM_GAIN, "R128_ALBUM_GAIN"},
    };
    mkvmuxer::Tag* tag = nullptr;
    for (const auto& entry : TAGS) {
      const Value* value = metadata_.get(entry.key);
      if (!value) continue;
      const std::string text = value->toString();
      if (text.empty()) continue;
      if (!tag && !chapters_.empty()) trailing_tags_ = std::make_unique<mkvmuxer::Tags>();
      if (!tag) tag = trailing_tags_ ? trailing_tags_->AddTag() : segment_->AddTag();
      if (tag) tag->add_simple_tag(entry.name, text.c_str());
    }

    if (mkvmuxer::SegmentInfo* info = segment_->GetSegmentInfo()) {
      if (const std::string encoder = metadata_.getString(ENCODER); !encoder.empty()) {
        info->set_writing_app(encoder.c_str());
      }
      // DateUTC counts nanoseconds from 2001-01-01.
      if (const auto unix_seconds = date_time::parseIso8601Utc(metadata_.getString(CREATION_TIME))) {
        constexpr int64_t EPOCH_2001_UNIX = 978'307'200LL;
        info->set_date_utc((*unix_seconds - EPOCH_2001_UNIX) * 1'000'000'000LL);
      }
    }

    // ChapterTimeStart and ChapterTimeEnd count plain nanoseconds, but libwebm's set_time divides
    // by the timecode scale: with the scale at 1 for the call the times go in as they are.
    mkvmuxer::SegmentInfo* info = segment_->GetSegmentInfo();
    const uint64_t timecode_scale = info ? info->timecode_scale() : kDefaultTimecodeScale;
    for (size_t i = 0; i < chapters_.size() && info; ++i) {
      const Chapter& c = chapters_[i];
      mkvmuxer::Chapter* chapter = segment_->AddChapter();
      if (!chapter) break;
      const std::string id = std::to_string(i + 1);
      chapter->set_id(id.c_str());
      // libwebm always writes an end: the next chapter's start, else the stated end, else the start.
      int64_t end_us = c.end_us > c.start_us ? c.end_us : c.start_us;
      if (i + 1 < chapters_.size() && c.end_us <= c.start_us) end_us = chapters_[i + 1].start_us;
      const auto start_ns = static_cast<uint64_t>(std::max<int64_t>(c.start_us, 0) * 1000);
      info->set_timecode_scale(1);
      chapter->set_time(*segment_, start_ns, static_cast<uint64_t>(std::max<int64_t>(end_us, 0) * 1000));
      info->set_timecode_scale(timecode_scale);
      chapter->add_string(c.title.c_str(), nullptr, nullptr);
    }
  }

  // Mirror of applyColour on the way out: without this a remux of an HDR10
  // source would lose everything the Colour element carried.
  static void writeColour(mkvmuxer::VideoTrack* video_track, const Track& track) {
    const auto& video = track.format.video;
    mkvmuxer::Colour colour;
    bool any = false;

    if (video.color_space != OM_COLOR_SPACE_UNKNOWN) {
      colour.set_matrix_coefficients(color_codes::matrixFromColorSpace(video.color_space));
      any = true;
    }
    if (video.transfer_char != OM_TRANSFER_UNKNOWN) {
      colour.set_transfer_characteristics(color_codes::codeFromTransfer(video.transfer_char));
      any = true;
    }
    if (video.color_primaries != OM_PRIMARIES_UNKNOWN) {
      colour.set_primaries(color_codes::codeFromPrimaries(video.color_primaries));
      any = true;
    }
    if (video.color_range != OM_COLOR_RANGE_UNSPECIFIED) {
      colour.set_range(video.color_range == OM_COLOR_RANGE_FULL ? 2u : 1u);
      any = true;
    }

    if (video.content_light_level.has_value) {
      colour.set_max_cll(video.content_light_level.max_content_light_level);
      colour.set_max_fall(video.content_light_level.max_pic_average_light_level);
      any = true;
    }

    if (video.mastering_display.has_value) {
      const auto& md = video.mastering_display;
      auto chromaticity = [](const uint16_t (&v)[2]) {
        return mkvmuxer::PrimaryChromaticity(static_cast<float>(v[0]) / 50000.0f,
                                             static_cast<float>(v[1]) / 50000.0f);
      };
      // display_primaries is in SEI order: green, blue, red.
      const mkvmuxer::PrimaryChromaticity g = chromaticity(md.display_primaries[0]);
      const mkvmuxer::PrimaryChromaticity b = chromaticity(md.display_primaries[1]);
      const mkvmuxer::PrimaryChromaticity r = chromaticity(md.display_primaries[2]);
      const mkvmuxer::PrimaryChromaticity wp = chromaticity(md.white_point);

      mkvmuxer::MasteringMetadata mastering;
      if (mastering.SetChromaticity(&r, &g, &b, &wp)) {
        mastering.set_luminance_max(static_cast<float>(md.max_display_mastering_luminance) / 10000.0f);
        mastering.set_luminance_min(static_cast<float>(md.min_display_mastering_luminance) / 10000.0f);
        if (colour.SetMasteringMetadata(mastering)) any = true;
      }
    }

    // Colour::Valid() rejects out-of-range values; writing an invalid element
    // would fail the whole segment, so drop it instead.
    if (any && colour.Valid()) video_track->SetColour(colour);
  }

  // Name and Language. A track without a language is written "und": left out, Matroska reads it
  // as English.
  static void nameTrack(mkvmuxer::Track* out, const Track& track) {
    if (!out) return;
    if (const std::string title = track.metadata.getString(TITLE); !title.empty()) {
      out->set_name(title.c_str());
    }
    const auto language = iso639B(track.metadata.getString(LANGUAGE));
    out->set_language(language ? language->c_str() : "und");
  }

  auto addVideoTrack(const Track& track) -> uint64_t {
    const uint64_t track_number = segment_->AddVideoTrack(
        track.format.video.width, track.format.video.height, 0);

    if (track_number == 0) {
      return 0;
    }

    auto* video_track = static_cast<mkvmuxer::VideoTrack*>(
        segment_->GetTrackByNumber(track_number));

    if (!video_track) {
      return 0;
    }

    const char* codec_id = omCodecToMkvCodec(track.format.codec_id);
    if (codec_id) {
      video_track->set_codec_id(codec_id);
    }

    if (track.format.video.framerate.den > 0 && track.format.video.framerate.num > 0) {
      const double fps =
          static_cast<double>(track.format.video.framerate.num) /
          static_cast<double>(track.format.video.framerate.den);
      video_track->set_frame_rate(fps);
    }

    if (!track.extradata.empty()) {
      video_track->SetCodecPrivate(track.extradata.data(),
                                   track.extradata.size());
    }

    if (track.format.video.width > 0 && track.format.video.height > 0) {
      video_track->set_display_width(track.format.video.width);
      video_track->set_display_height(track.format.video.height);
    }

    writeColour(video_track, track);

    if (const Value* value = track.metadata.get(DOLBY_VISION_BLOCK_ADD_ID)) {
      if (auto block_add_id = value->toInt64(); block_add_id && *block_add_id > 0) {
        video_track->set_max_block_additional_id(static_cast<uint64_t>(*block_add_id));
      }
    }

    return track_number;
  }

  auto addSubtitleTrack(const Track& track) -> uint64_t {
    const OMCodecId codec = track.format.codec_id;
    const char* codec_id = nullptr;
    switch (codec) {
      case OM_CODEC_SUBRIP:
      case OM_CODEC_MOV_TEXT: codec_id = "S_TEXT/UTF8"; break;
      case OM_CODEC_ASS: codec_id = "S_TEXT/ASS"; break;
      case OM_CODEC_SSA: codec_id = track.extradata.empty() ? "S_TEXT/ASS" : "S_TEXT/SSA"; break;
      case OM_CODEC_WEBVTT: codec_id = "S_TEXT/WEBVTT"; break;
      default:
        log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "Matroska muxer: only text subtitles (SubRip, 3GPP text, ASS, WebVTT) go in");
        return 0;
    }

    mkvmuxer::Track* subtitle_track = segment_->AddTrack(0);
    if (!subtitle_track) return 0;
    subtitle_track->set_type(MKV_TRACK_TYPE_SUBTITLE);
    subtitle_track->set_codec_id(codec_id);
    if (codec == OM_CODEC_ASS || codec == OM_CODEC_SSA) {
      // The script header: styles and the events' format, without which no event can be read.
      if (!track.extradata.empty()) {
        subtitle_track->SetCodecPrivate(track.extradata.data(), track.extradata.size());
      } else {
        subtitle_track->SetCodecPrivate(reinterpret_cast<const uint8_t*>(DEFAULT_ASS_HEADER.data()),
                                        DEFAULT_ASS_HEADER.size());
      }
    }
    return subtitle_track->number();
  }

  auto addAudioTrack(const Track& track) -> uint64_t {
    const uint64_t track_number = segment_->AddAudioTrack(
        track.format.audio.sample_rate, track.format.audio.channels, 0);

    if (track_number == 0) {
      return 0;
    }

    auto* audio_track = static_cast<mkvmuxer::AudioTrack*>(
        segment_->GetTrackByNumber(track_number));

    if (!audio_track) {
      return 0;
    }

    // PCM's BitDepth is what tells its sample size, so it comes from the codec; S16 with a
    // depth of 24 or 32 beside it, as callers wrote deeper PCM before there were codec ids for
    // it, is taken as that depth.
    const OMCodecId codec = pcmCodecOfDepth(track.format.codec_id, track.format.audio.bit_depth);
    const char* codec_id = omCodecToMkvCodec(codec, track.format.profile);
    if (codec_id) {
      audio_track->set_codec_id(codec_id);
    }

    if (const uint32_t pcm_bits = pcmBits(codec)) {
      audio_track->set_bit_depth(pcm_bits);
    } else if (track.format.audio.bit_depth > 0) {
      audio_track->set_bit_depth(track.format.audio.bit_depth);
    }

    if (!track.extradata.empty()) {
      audio_track->SetCodecPrivate(track.extradata.data(),
                                   track.extradata.size());
    }

    return track_number;
  }

  static auto omCodecToMkvCodec(OMCodecId codec_id, OMProfile profile = OM_PROFILE_NONE) -> const char* {
    switch (codec_id) {
      // Video codecs
      case OM_CODEC_VP8:
        return mkvmuxer::Tracks::kVp8CodecId;
      case OM_CODEC_VP9:
        return mkvmuxer::Tracks::kVp9CodecId;
      case OM_CODEC_AV1:
        return mkvmuxer::Tracks::kAv1CodecId;
      case OM_CODEC_H264:
        return "V_MPEG4/ISO/AVC";
      case OM_CODEC_H265:
        return "V_MPEGH/ISO/HEVC";
      case OM_CODEC_MPEG2:
        return "V_MPEG2";
      case OM_CODEC_VVC:
        return "V_MPEGI/ISO/VVC";

      // Audio codecs
      case OM_CODEC_OPUS:
        return mkvmuxer::Tracks::kOpusCodecId;
      case OM_CODEC_VORBIS:
        return mkvmuxer::Tracks::kVorbisCodecId;
      case OM_CODEC_AAC:
        return "A_AAC";
      case OM_CODEC_MP3:
        return "A_MPEG/L3";
      case OM_CODEC_FLAC:
        return "A_FLAC";
      case OM_CODEC_ALAC:
        return "A_ALAC";
      case OM_CODEC_PCM_U8:
      case OM_CODEC_PCM_S16LE:
      case OM_CODEC_PCM_S24LE:
      case OM_CODEC_PCM_S32LE:
        return "A_PCM/INT/LIT";
      case OM_CODEC_PCM_S16BE:
      case OM_CODEC_PCM_S24BE:
      case OM_CODEC_PCM_S32BE:
        return "A_PCM/INT/BIG";
      case OM_CODEC_PCM_F32LE:
      case OM_CODEC_PCM_F64LE:
        return "A_PCM/FLOAT/IEEE";
      case OM_CODEC_AC3:
        return "A_AC3";
      case OM_CODEC_EAC3:
        return "A_EAC3";
      case OM_CODEC_TRUEHD:
        return "A_TRUEHD";
      case OM_CODEC_DTS:
        if (profile == OM_PROFILE_DTS_HD_MA) return "A_DTS/LOSSLESS";
        if (profile == OM_PROFILE_DTS_EXPRESS) return "A_DTS/EXPRESS";
        if (profile == OM_PROFILE_DTS_HD_HRA) return "A_DTS/HD";
        return "A_DTS";

      default:
        return nullptr;
    }
  }
};

const FormatDescriptor FORMAT_MATROSKA = {
    .container_id = OM_CONTAINER_MKV,
    .name = "matroska",
    .long_name = "Matroska / WebM",
    .demuxer_factory = [] { return std::make_unique<MatroskaDemuxer>(); },
    .muxer_factory = [] { return std::make_unique<MatroskaMuxer>(); },
};

} // namespace openmedia
