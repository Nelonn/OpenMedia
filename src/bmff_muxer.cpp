// ISO Base Media File Format muxer: MP4, MOV, M4A, 3GP and CMAF, progressive or fragmented.
//
// Packets come in with timestamps in their track's time base. Each becomes a sample once the next
// packet of its track says how long it lasts. A progressive file keeps every sample's description
// for the sample tables and writes the payloads out chunk by chunk, interleaved across tracks by
// time; a fragmented file buffers a fragment's worth and writes it as `moof` + `mdat`.
//
// Codec configuration is derived from the bitstream wherever the track does not carry it, so the
// output of any encoder or demuxer can go in as it is: Annex-B or length-prefixed NAL units,
// ADTS, AV1 with temporal delimiters, subtitles as text.

#include <bmff/box_writer.hpp>
#include <bmff/codec_config.hpp>
#include <bmff/muxer.hpp>

#include <openmedia/log.hpp>
#include <openmedia/metadata_keys.hpp>
#include <openmedia/muxer_options.hpp>
#include <util/color_codes.hpp>
#include <util/date_time.hpp>
#include <util/io_util.hpp>
#include <util/language.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <functional>
#include <numeric>
#include <queue>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#include <filesystem>
#include <io.h>
#include <process.h>
#include <share.h>
#include <sys/stat.h>
#include <system_error>
#endif

namespace openmedia {
namespace {

using namespace bmff;
namespace opt = muxer_option;

constexpr int64_t MICROS = 1'000'000;
// Packet::pts/dts as a default-constructed packet leaves them.
constexpr int64_t UNSET_TS = -1;
// Seconds between the ISO BMFF epoch, 1904-01-01, and the Unix one.
constexpr int64_t EPOCH_1904_OFFSET = 2'082'844'800;
constexpr int64_t NO_TIME = std::numeric_limits<int64_t>::min();

// v * mul / div, rounded to nearest, without overflowing for mul and div up to 2^32.
auto rescale(int64_t v, uint64_t mul, uint64_t div) -> int64_t {
  if (div == 0) return 0;
  const bool negative = v < 0;
  const uint64_t m = negative ? 0 - static_cast<uint64_t>(v) : static_cast<uint64_t>(v);
  const uint64_t q = m / div;
  const uint64_t r = m % div;
  const uint64_t result = q * mul + (r * mul + div / 2) / div;
  return negative ? -static_cast<int64_t>(result) : static_cast<int64_t>(result);
}

auto fitsU32(int64_t v) -> bool { return v >= 0 && v <= static_cast<int64_t>(UINT32_MAX); }
auto fitsI32(int64_t v) -> bool { return v >= INT32_MIN && v <= INT32_MAX; }

// ==== Options ==================================================================================

enum class Brand : uint8_t { AUTO, MP4, MOV, M4A, THREEGP, CMAF };
enum class SegmentIndex : uint8_t { NONE, SEGMENT, GLOBAL };

auto brandFromName(std::string_view name) -> std::optional<Brand> {
  if (name.empty() || name == "auto") return Brand::AUTO;
  if (name == "mp4") return Brand::MP4;
  if (name == "mov" || name == "qt") return Brand::MOV;
  if (name == "m4a") return Brand::M4A;
  if (name == "3gp") return Brand::THREEGP;
  if (name == "cmaf") return Brand::CMAF;
  return std::nullopt;
}

struct Options {
  Brand brand = Brand::AUTO;
  bool faststart = false;
  uint64_t staging_limit = 64u << 20;
  uint32_t moov_padding = 0;
  int64_t chunk_duration_us = 500'000;
  uint64_t max_chunk_bytes = 4u << 20;
  int64_t max_interleave_delta_us = 10 * MICROS;
  uint64_t max_interleave_bytes = 64u << 20;
  bool fragmented = false;
  int64_t fragment_duration_us = 0;
  bool fragment_sync_only = true;
  uint64_t fragment_max_bytes = 0;
  SegmentIndex segment_index = SegmentIndex::NONE;
  bool write_styp = false;
  bool write_mfra = true;
  uint32_t movie_timescale = 0;
  uint32_t video_timescale = 0;
  bool edit_lists = true;
  bool negative_cts = false;
  bool normalize_start = true;
  bool in_band_parameter_sets = false;
  std::optional<int64_t> creation_time;
};

void applyBrandDefaults(Options& o, bool negative_cts_given) {
  if (o.brand != Brand::CMAF) return;
  o.fragmented = true;
  o.write_styp = true;
  if (!negative_cts_given) o.negative_cts = true;
}

auto parseOptions(const Dictionary& d, Options& o) -> OMError {
  bool ok = true;
  auto number = [&](const Key& key, int64_t lo, int64_t hi, auto& out) {
    const Value* v = d.get(key);
    if (!v) return;
    const auto n = v->toInt64();
    if (!n || *n < lo || *n > hi) {
      log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "MP4 muxer: option {} is out of range", key.view());
      ok = false;
      return;
    }
    out = static_cast<std::remove_reference_t<decltype(out)>>(*n);
  };
  auto flag = [&](const Key& key, bool& out) {
    if (d.contains(key)) out = d.getBool(key, out);
  };
  auto word = [&](const Key& key) -> std::optional<std::string> {
    const Value* v = d.get(key);
    if (!v) return std::nullopt;
    return v->toString();
  };

  if (const auto s = word(opt::MP4_BRAND)) {
    const auto brand = brandFromName(*s);
    if (!brand) {
      log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "MP4 muxer: unknown brand '{}'", *s);
      return OM_COMMON_INVALID_ARGUMENT;
    }
    o.brand = *brand;
  }
  if (const auto s = word(opt::MP4_SEGMENT_INDEX)) {
    if (*s == "none") o.segment_index = SegmentIndex::NONE;
    else if (*s == "segment") o.segment_index = SegmentIndex::SEGMENT;
    else if (*s == "global") o.segment_index = SegmentIndex::GLOBAL;
    else return OM_COMMON_INVALID_ARGUMENT;
  }
  if (const auto s = word(opt::MP4_PARAMETER_SETS)) {
    if (*s == "out_of_band") o.in_band_parameter_sets = false;
    else if (*s == "in_band") o.in_band_parameter_sets = true;
    else return OM_COMMON_INVALID_ARGUMENT;
  }

  flag(opt::FRAGMENTED, o.fragmented);
  flag(opt::FRAGMENT_AT_SYNC_ONLY, o.fragment_sync_only);
  flag(opt::MP4_FASTSTART, o.faststart);
  flag(opt::MP4_WRITE_STYP, o.write_styp);
  flag(opt::MP4_WRITE_MFRA, o.write_mfra);
  flag(opt::MP4_EDIT_LISTS, o.edit_lists);
  flag(opt::MP4_NEGATIVE_CTS_OFFSETS, o.negative_cts);
  flag(opt::MP4_NORMALIZE_START, o.normalize_start);

  constexpr int64_t I64_MAX = std::numeric_limits<int64_t>::max();
  number(opt::FRAGMENT_DURATION_US, 0, I64_MAX, o.fragment_duration_us);
  number(opt::FRAGMENT_MAX_BYTES, 0, I64_MAX, o.fragment_max_bytes);
  number(opt::MP4_STAGING_MEMORY_LIMIT, 0, I64_MAX, o.staging_limit);
  number(opt::MP4_MOOV_PADDING, 0, 1 << 30, o.moov_padding);
  number(opt::MP4_CHUNK_DURATION_US, 1, I64_MAX, o.chunk_duration_us);
  number(opt::MP4_MAX_INTERLEAVE_DELTA_US, 0, I64_MAX, o.max_interleave_delta_us);
  number(opt::MP4_MOVIE_TIMESCALE, 0, UINT32_MAX, o.movie_timescale);
  number(opt::MP4_VIDEO_TIMESCALE, 0, UINT32_MAX, o.video_timescale);
  if (const Value* v = d.get(opt::CREATION_TIME)) {
    if (const auto n = v->toInt64()) o.creation_time = *n;
    else ok = false;
  }
  if (!ok) return OM_COMMON_INVALID_ARGUMENT;
  applyBrandDefaults(o, d.contains(opt::MP4_NEGATIVE_CTS_OFFSETS));
  return OM_SUCCESS;
}

// ==== Output ===================================================================================

class Sink {
  OutputStream* out_ = nullptr;
  int64_t pos_ = 0;
  bool failed_ = false;

public:
  void reset(OutputStream* out) {
    out_ = out;
    pos_ = out ? std::max<int64_t>(out->tell(), 0) : 0;
    failed_ = false;
  }

  auto write(std::span<const uint8_t> data) -> bool {
    if (failed_ || !out_) return false;
    if (data.empty()) return true;
    const size_t n = out_->write(data);
    pos_ += static_cast<int64_t>(n);
    if (n != data.size()) {
      failed_ = true;
      log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "MP4 muxer: short write ({} of {} bytes)", n, data.size());
    }
    return !failed_;
  }

  // Overwrites bytes written earlier, then returns to the end.
  auto patch(int64_t at, std::span<const uint8_t> data) -> bool {
    if (failed_ || !out_ || !out_->canSeek()) return false;
    if (!out_->seek(at, Whence::BEG) || out_->write(data) != data.size() || !out_->seek(pos_, Whence::BEG)) {
      failed_ = true;
      log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "MP4 muxer: cannot seek back to update a header");
      return false;
    }
    return true;
  }

  // Moves the bytes in [from, pos()) `by` further into the output, the last block first so that
  // none is overwritten before it is read, as FFmpeg's faststart does. The position ends at the
  // new end.
  auto shift(int64_t from, int64_t by) -> bool {
    if (failed_ || !canReadBack() || from > pos_ || by < 0) return false;
    if (by == 0) return true;
    std::vector<uint8_t> block(static_cast<size_t>(std::min<int64_t>(pos_ - from, 4 << 20)));
    for (int64_t left = pos_; left > from;) {
      const auto n = static_cast<size_t>(std::min<int64_t>(left - from, static_cast<int64_t>(block.size())));
      left -= static_cast<int64_t>(n);
      const std::span<uint8_t> chunk(block.data(), n);
      if (!out_->seek(left, Whence::BEG) || out_->read(chunk) != n || !out_->seek(left + by, Whence::BEG) ||
          out_->write(chunk) != n) {
        return fault("cannot move the media data to make room for the movie box");
      }
    }
    pos_ += by;
    return out_->seek(pos_, Whence::BEG) || fault("cannot seek to the end of the output");
  }

  auto pos() const -> int64_t { return pos_; }
  auto canSeek() const -> bool { return out_ && out_->canSeek(); }
  // Whether what was written can be moved in place rather than held back until it can go out.
  auto canReadBack() const -> bool { return out_ && out_->canSeek() && out_->canRead(); }
  auto failed() const -> bool { return failed_; }
  void flush() {
    if (out_) out_->flush();
  }

private:
  auto fault(std::string_view what) -> bool {
    failed_ = true;
    log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "MP4 muxer: {}", what);
    return false;
  }
};

// A scratch file that goes away when closed. Windows' tmpfile() is deprecated there and, by
// Microsoft's documentation, makes the file in the root of the drive, which a user may not be
// allowed to write: there it is made in the temporary directory instead.
auto openTemporaryFile() -> std::FILE* {
#if defined(_WIN32)
  std::error_code error;
  const std::filesystem::path dir = std::filesystem::temp_directory_path(error);
  if (error) return nullptr;
  static std::atomic<uint32_t> counter {0};
  for (int attempt = 0; attempt < 64; ++attempt) {
    const std::filesystem::path path =
        dir / std::format(L"openmedia-{}-{}.tmp", _getpid(), counter.fetch_add(1));
    int fd = -1;
    const errno_t opened = _wsopen_s(&fd, path.c_str(),
                                     _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY | _O_TEMPORARY | _O_SHORT_LIVED,
                                     _SH_DENYRW, _S_IREAD | _S_IWRITE);
    if (opened == 0) {
      if (std::FILE* file = _fdopen(fd, "w+b")) return file;
      _close(fd);
      return nullptr;
    }
    if (opened != EEXIST) return nullptr;
  }
  return nullptr;
#else
  return std::tmpfile();
#endif
}

// Bytes held back until the boxes that go ahead of them are known, for an output that cannot be
// read back to move them in place: in memory up to a limit, past it in a temporary file.
class Staging {
  std::vector<uint8_t> memory_;
  std::FILE* file_ = nullptr;
  uint64_t size_ = 0;
  uint64_t limit_ = 0;
  bool failed_ = false;

public:
  explicit Staging(uint64_t limit) : limit_(limit) {}
  Staging(const Staging&) = delete;
  auto operator=(const Staging&) -> Staging& = delete;
  ~Staging() {
    if (file_) std::fclose(file_);
  }

  auto append(std::span<const uint8_t> data) -> bool {
    if (failed_) return false;
    if (!file_ && memory_.size() + data.size() <= limit_) {
      memory_.insert(memory_.end(), data.begin(), data.end());
    } else {
      if (!file_) {
        file_ = openTemporaryFile();
        if (!file_ || (!memory_.empty() && std::fwrite(memory_.data(), 1, memory_.size(), file_) != memory_.size())) {
          log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "MP4 muxer: cannot create a temporary file to stage media data in");
          failed_ = true;
          return false;
        }
        memory_ = {};
      }
      if (!data.empty() && std::fwrite(data.data(), 1, data.size(), file_) != data.size()) {
        log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "MP4 muxer: writing the temporary file failed");
        failed_ = true;
        return false;
      }
    }
    size_ += data.size();
    return true;
  }

  auto failed() const -> bool { return failed_; }

  auto copyTo(Sink& sink) -> bool {
    if (failed_) return false;
    if (!file_) return sink.write(memory_);
    if (std::fflush(file_) != 0 || std::fseek(file_, 0, SEEK_SET) != 0) return false;
    std::vector<uint8_t> block(1u << 20);
    uint64_t left = size_;
    while (left > 0) {
      const size_t want = static_cast<size_t>(std::min<uint64_t>(left, block.size()));
      if (std::fread(block.data(), 1, want, file_) != want) return false;
      if (!sink.write(std::span(block).first(want))) return false;
      left -= want;
    }
    return true;
  }
};

// A sample's bytes: the packet's own reference-counted buffer when they go out unchanged, else a
// copy.
struct Payload {
  std::shared_ptr<Buffer> keep;
  std::vector<uint8_t> own;
  std::span<const uint8_t> view;

  Payload() = default;
  Payload(Payload&& o) noexcept { *this = std::move(o); }
  auto operator=(Payload&& o) noexcept -> Payload& {
    const bool owned = !o.own.empty() && o.view.data() == o.own.data();
    keep = std::move(o.keep);
    own = std::move(o.own);
    view = owned ? std::span<const uint8_t>(own) : o.view;
    o.view = {};
    return *this;
  }
  Payload(const Payload&) = delete;
  auto operator=(const Payload&) -> Payload& = delete;

  static auto owning(std::vector<uint8_t> bytes) -> Payload {
    Payload p;
    p.own = std::move(bytes);
    p.view = p.own;
    return p;
  }
  static auto of(const Packet& packet, std::span<const uint8_t> bytes) -> Payload {
    if (packet.buffer) {
      const auto whole = packet.buffer->bytes();
      if (bytes.data() >= whole.data() && bytes.data() + bytes.size() <= whole.data() + whole.size()) {
        Payload p;
        p.keep = packet.buffer;
        p.view = bytes;
        return p;
      }
    }
    return owning({bytes.begin(), bytes.end()});
  }
  auto size() const -> size_t { return view.size(); }
};

// ==== Tracks ===================================================================================

enum class Kind : uint8_t { VIDEO, AUDIO, SUBTITLE, TIMECODE, CHAPTERS };

// How a packet's bytes become a sample.
enum class Framing : uint8_t {
  RAW,
  NAL,  // to 4-byte length prefixes, parameter sets to the sample entry
  ADTS, // ADTS headers stripped, several frames split into samples
  AV1,  // temporal delimiters dropped
  TX3G, // subtitle text to 3GPP timed text
  WVTT, // subtitle text to WebVTT cue boxes
};

struct CencKey {
  bool is_protected = false;
  uint8_t iv_size = 0; // 0 with is_protected: constant_iv
  uint8_t crypt = 0;
  uint8_t skip = 0;
  uint8_t kid[16] = {};
  uint8_t constant_iv[16] = {};
  // Written out rather than defaulted: a defaulted one makes the type trivially comparable, and
  // MSVC's std::find then takes the 36 bytes for a machine word to compare and fails to build.
  auto operator==(const CencKey& o) const -> bool {
    return is_protected == o.is_protected && iv_size == o.iv_size && crypt == o.crypt && skip == o.skip &&
           std::memcmp(kid, o.kid, sizeof(kid)) == 0 && std::memcmp(constant_iv, o.constant_iv, sizeof(constant_iv)) == 0;
  }
};

struct CryptoRecord {
  uint32_t key = 0; // into MuxTrack::keys
  uint8_t iv[16] = {};
  uint8_t iv_size = 0;
  uint32_t sub_first = 0;
  uint32_t sub_count = 0;
};

struct SampleRecord {
  int64_t dts = 0; // track timescale, the track's own timeline
  int64_t cto = 0; // composition minus decode time
  uint32_t duration = 0;
  uint32_t size = 0;
  uint32_t description = 1;
  bool sync = false;
  uint8_t sdtp = 0; // is_leading(2) sample_depends_on(2) sample_is_depended_on(2) has_redundancy(2)
  int32_t crypto = -1;
};

struct ChunkRecord {
  uint64_t offset = 0; // from the start of the media data
  uint32_t first_sample = 0;
  uint32_t samples = 0;
  uint32_t description = 1;
};

// A sample on its way: payload and timing as they came, duration still to settle.
struct Unit {
  Payload payload;
  int64_t dts = 0;
  int64_t pts = 0;
  int64_t duration = 0; // from the packet, 0 when it said nothing
  bool sync = false;
  uint8_t sdtp = 0;
  uint32_t description = 1;
  std::optional<SampleEncryption> encryption;
};

struct FragmentSample {
  SampleRecord record;
  Payload payload;
};

struct MuxTrack {
  Track source; // as addTrack() took it
  Track info;   // with what the bitstream told since
  int32_t index = -1;
  uint32_t id = 0;
  Kind kind = Kind::VIDEO;
  OMCodecId codec = OM_CODEC_NONE;
  uint32_t handler = 0;
  uint32_t entry_type = 0;
  uint32_t timescale = 1000;
  int64_t tb_num = 1;
  int64_t tb_den = 1000;
  Framing framing = Framing::RAW;

  // NAL streams: one sample entry per set of parameter sets the stream went through.
  std::optional<NalCodec> nal;
  uint8_t in_length_size = 0;
  std::vector<ParameterSets> descriptions = std::vector<ParameterSets>(1);
  bool warned_in_band_change = false;

  // What the sample entry is derived from when the track does not carry it.
  std::vector<uint8_t> first_sync_sample;
  std::vector<uint8_t> derived_config; // AudioSpecificConfig out of ADTS

  // Gapless, in track ticks: priming before zero and padding at the end.
  int64_t delay_ticks = 0;
  int64_t padding_ticks = 0;

  // PCM. QuickTime counts every audio frame as a sample of its own.
  bool qt_pcm = false;
  uint32_t pcm_frame_bytes = 0;

  // Timing. Without decode timestamps (Matroska, raw streams) they are derived from the
  // presentation ones: the n-th sample in decode order decodes at the n-th smallest pts.
  int8_t derive_dts = -1; // -1 undecided
  std::deque<Unit> reorder;
  std::priority_queue<int64_t, std::vector<int64_t>, std::greater<>> reorder_pts;
  std::optional<Unit> held;
  bool have_samples = false;
  int64_t first_dts = 0;
  int64_t last_dts = 0;
  int64_t min_pts = 0;
  int64_t max_pts_end = 0;
  int64_t min_cto = 0;
  uint32_t last_duration = 0;
  int64_t next_audio_dts = NO_TIME; // where the next audio frame starts, by sample count
  int64_t received_us = NO_TIME;
  int64_t media_duration = 0; // sum of durations

  // For esds and btrt
  uint64_t total_bytes = 0;
  uint32_t max_sample_size = 0;
  uint64_t sample_count = 0;

  // Progressive layout
  std::vector<SampleRecord> samples;
  std::vector<ChunkRecord> chunks;
  std::vector<Payload> open_chunk;
  uint64_t open_chunk_bytes = 0;
  int64_t open_chunk_start = 0;

  // Fragmented layout
  std::vector<FragmentSample> fragment;
  int64_t origin_ticks = 0; // what decode times count from
  int64_t cts_shift = 0;    // subtracted from composition offsets
  int64_t edit_media_time = 0;
  bool timing_fixed = false;
  int64_t fragmented_duration = 0;
  size_t elst_pos = SIZE_MAX; // where the init segment holds the edit's duration
  int64_t elst_at = -1;       // the same in the file, to patch once the end is known
  bool warned_negative = false;

  // Common Encryption
  std::vector<CencKey> keys;
  bool key_seeded = false; // keys[0] came from the track's metadata, not yet from a packet
  std::vector<CryptoRecord> crypto;
  std::vector<SubsampleEntry> subsamples;
  OMEncryptionScheme scheme = OM_ENCRYPTION_NONE;
  bool any_subsamples = false;

  bool fill_gaps = false;
  int64_t cue_end = NO_TIME; // where the last cue, settled on its own duration, ends

  // Timecode
  uint32_t tmcd_flags = 0;
  uint32_t tmcd_frame_duration = 1;
  uint8_t tmcd_fps = 0;

  uint32_t chapter_ref = 0;
  uint32_t timecode_ref = 0;
  bool enabled = true;
  uint16_t alternate_group = 0;

  auto toTicks(int64_t v) const -> int64_t {
    return rescale(v * tb_num, timescale, static_cast<uint64_t>(tb_den));
  }
  auto ticksToUs(int64_t t) const -> int64_t { return rescale(t, MICROS, timescale); }
  auto isProtected() const -> bool { return !keys.empty() && keys.front().is_protected; }
};

struct ReadyChunk {
  MuxTrack* track = nullptr;
  size_t chunk = 0;
  int64_t start_us = 0;
  uint64_t sequence = 0;
  std::vector<Payload> payloads;
  uint64_t bytes = 0;
};

struct TfraEntry {
  int64_t time = 0;
  uint64_t moof_offset = 0; // from where the fragments start
  uint32_t traf = 1;
  uint32_t sample = 1;
};

struct SegmentRef {
  uint64_t size = 0;
  int64_t earliest = 0;
  int64_t duration = 0;
  bool sap = false;
};

// ==== Small helpers ============================================================================

auto iso639(std::string_view lang) -> std::optional<uint16_t> {
  const auto code = iso639T(lang);
  if (!code) return std::nullopt;
  const std::string& c = *code;
  return static_cast<uint16_t>(((c[0] - 0x60) << 10) | ((c[1] - 0x60) << 5) | (c[2] - 0x60));
}

constexpr uint16_t LANGUAGE_UND = ((('u' - 0x60) << 10) | (('n' - 0x60) << 5) | ('d' - 0x60));

auto utf8Length(std::string_view s) -> size_t {
  return static_cast<size_t>(std::ranges::count_if(s, [](char c) { return (static_cast<uint8_t>(c) & 0xC0) != 0x80; }));
}

auto looksLikeBoxes(std::span<const uint8_t> d, std::initializer_list<uint32_t> types) -> bool {
  if (d.size() < 8) return false;
  const uint32_t size = load_u32_be(d.data());
  const uint32_t type = load_u32_be(d.data() + 4);
  return size >= 8 && size <= d.size() && std::ranges::find(types, type) != types.end();
}

// ---- Subtitle text -------------------------------------------------------------------------

struct StyledText {
  std::string text;
  struct Run {
    uint16_t start = 0;
    uint16_t end = 0;
    uint8_t face = 0; // 1 bold, 2 italic, 4 underline
  };
  std::vector<Run> runs;
};

// Plain text with bold, italic and underline runs, out of SubRip's HTML-like tags or ASS override
// blocks. Every other tag is dropped.
auto styleText(std::string_view in, bool ass) -> StyledText {
  StyledText out;
  uint8_t face = 0;
  uint8_t run_face = 0;
  size_t run_start = 0;
  auto close_run = [&] {
    const size_t at = utf8Length(out.text);
    if (run_face && at > run_start) {
      out.runs.push_back({static_cast<uint16_t>(std::min<size_t>(run_start, UINT16_MAX)),
                          static_cast<uint16_t>(std::min<size_t>(at, UINT16_MAX)), run_face});
    }
    run_start = at;
    run_face = face;
  };
  auto set_face = [&](uint8_t bit, bool on) {
    const auto next = static_cast<uint8_t>(on ? (face | bit) : (face & ~bit));
    if (next == face) return;
    face = next;
    close_run();
  };

  for (size_t i = 0; i < in.size(); ++i) {
    const char c = in[i];
    if (ass && c == '\\' && i + 1 < in.size()) {
      const char n = in[i + 1];
      if (n == 'N' || n == 'n' || n == 'h') {
        out.text.push_back(n == 'h' ? ' ' : '\n');
        ++i;
        continue;
      }
    }
    if (ass && c == '{') {
      const size_t end = in.find('}', i);
      if (end == std::string_view::npos) break;
      const std::string_view block = in.substr(i + 1, end - i - 1);
      for (size_t k = 0; k + 2 < block.size(); ++k) {
        if (block[k] != '\\') continue;
        const char tag = block[k + 1];
        const char value = block[k + 2];
        if ((tag == 'b' || tag == 'i' || tag == 'u') && (value == '0' || value == '1')) {
          set_face(tag == 'b' ? 1 : tag == 'i' ? 2 : 4, value == '1');
        }
      }
      i = end;
      continue;
    }
    if (!ass && c == '<') {
      const size_t end = in.find('>', i);
      if (end == std::string_view::npos) {
        out.text.push_back(c);
        continue;
      }
      std::string tag;
      for (const char t : in.substr(i + 1, end - i - 1)) tag.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(t))));
      const bool closing = !tag.empty() && tag[0] == '/';
      const std::string_view name = std::string_view(tag).substr(closing ? 1 : 0);
      if (name == "b" || name == "i" || name == "u") set_face(name == "b" ? 1 : name == "i" ? 2 : 4, !closing);
      i = end;
      continue;
    }
    if (c == '\r') continue;
    out.text.push_back(c);
  }
  face = 0;
  close_run();
  while (!out.text.empty() && (out.text.back() == '\n' || out.text.back() == ' ')) out.text.pop_back();
  return out;
}

// The Text field of an ASS event as Matroska stores it (ReadOrder, Layer, Style, Name, MarginL,
// MarginR, MarginV, Effect, Text), or of a whole "Dialogue:" line.
auto assEventText(std::string_view event) -> std::string_view {
  const size_t commas = event.starts_with("Dialogue:") ? 9 : 8;
  size_t pos = 0;
  for (size_t i = 0; i < commas; ++i) {
    pos = event.find(',', pos);
    if (pos == std::string_view::npos) return event;
    ++pos;
  }
  return event.substr(pos);
}

auto tx3gSample(const StyledText& s) -> std::vector<uint8_t> {
  BoxWriter w;
  const size_t len = std::min<size_t>(s.text.size(), UINT16_MAX);
  w.u16(static_cast<uint16_t>(len));
  w.str(std::string_view(s.text).substr(0, len));
  if (!s.runs.empty()) {
    w.begin(fourcc("styl"));
    w.u16(static_cast<uint16_t>(std::min<size_t>(s.runs.size(), UINT16_MAX)));
    for (const auto& run : s.runs) {
      w.u16(run.start).u16(run.end);
      w.u16(1); // font-ID
      w.u8(run.face);
      w.u8(18);          // font-size
      w.u32(0xFFFFFFFF); // text-color-rgba
    }
    w.end();
  }
  return w.take();
}

auto wvttSample(std::string_view text) -> std::vector<uint8_t> {
  BoxWriter w;
  if (text.empty()) {
    w.begin(fourcc("vtte"));
    w.end();
    return w.take();
  }
  w.begin(fourcc("vttc"));
  w.begin(fourcc("payl"));
  w.str(text);
  w.end();
  w.end();
  return w.take();
}

// ---- Timecode ------------------------------------------------------------------------------

struct Timecode {
  uint32_t frame = 0;
  bool drop = false;
};

auto parseTimecode(std::string_view s, uint32_t fps) -> std::optional<Timecode> {
  int64_t v[4] = {};
  size_t field = 0;
  bool drop = false;
  int64_t digits = -1;
  for (size_t i = 0; i <= s.size(); ++i) {
    if (i == s.size() || s[i] == ':' || s[i] == ';' || s[i] == '.') {
      if (digits < 0 || field >= 4) return std::nullopt;
      v[field++] = digits;
      digits = -1;
      if (i < s.size() && s[i] != ':') drop = true;
    } else if (s[i] >= '0' && s[i] <= '9') {
      digits = std::max<int64_t>(digits, 0) * 10 + (s[i] - '0');
      if (digits > 1'000'000) return std::nullopt;
    } else {
      return std::nullopt;
    }
  }
  if (field != 4 || fps == 0) return std::nullopt;
  int64_t frames = ((v[0] * 60 + v[1]) * 60 + v[2]) * fps + v[3];
  if (drop) {
    // Drop-frame skips 2 frame numbers (4 at 60 fps) every minute but every tenth.
    const int64_t dropped = fps / 15;
    const int64_t minutes = v[0] * 60 + v[1];
    frames -= dropped * (minutes - minutes / 10);
  }
  if (!fitsU32(frames)) return std::nullopt;
  return Timecode {static_cast<uint32_t>(frames), drop};
}

// The `data` type of a cover image: JPEG, PNG or BMP.
auto coverType(std::span<const uint8_t> d) -> uint32_t {
  if (d.size() >= 4 && d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G') return 14;
  if (d.size() >= 2 && d[0] == 'B' && d[1] == 'M') return 27;
  return 13;
}

// Frames of reordering a stream without decode times is allowed: H.264's largest DPB.
constexpr size_t REORDER_DEPTH = 16;

// Codec headers some demuxers (Ogg) hand over as packets. The sample entry carries them.
auto isCodecHeader(OMCodecId codec, std::span<const uint8_t> d) -> bool {
  auto starts = [&](std::string_view magic, size_t at = 0) {
    return d.size() >= at + magic.size() && std::memcmp(d.data() + at, magic.data(), magic.size()) == 0;
  };
  switch (codec) {
    case OM_CODEC_OPUS: return starts("OpusHead") || starts("OpusTags");
    case OM_CODEC_VORBIS: return !d.empty() && (d[0] == 1 || d[0] == 3 || d[0] == 5) && starts("vorbis", 1);
    case OM_CODEC_FLAC: return d.size() < 2 || d[0] != 0xFF || (d[1] & 0xFE) != 0xF8;
    default: return false;
  }
}

auto isPcm(OMCodecId c) -> bool {
  return c == OM_CODEC_PCM_U8 || c == OM_CODEC_PCM_S16LE || c == OM_CODEC_PCM_S16BE || c == OM_CODEC_PCM_S24LE ||
         c == OM_CODEC_PCM_S24BE || c == OM_CODEC_PCM_S32LE || c == OM_CODEC_PCM_S32BE || c == OM_CODEC_PCM_F32LE ||
         c == OM_CODEC_PCM_F64LE;
}

// ==== The muxer ================================================================================

class BMFFMuxer final : public Muxer {
public:
  explicit BMFFMuxer(std::string_view default_brand) {
    if (const auto brand = brandFromName(default_brand)) requested_.brand = *brand;
    applyBrandDefaults(requested_, false);
    options_ = requested_;
  }
  ~BMFFMuxer() override { close(); }

  auto open(std::unique_ptr<OutputStream> output) -> OMError override;
  void close() override;
  auto addTrack(const Track& track) -> int32_t override;
  auto writePacket(const Packet& packet) -> OMError override;
  auto finalize() -> OMError override;
  auto flush() -> OMError override;

  auto setOptions(const Dictionary& options) -> OMError override {
    if (started_) {
      log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "MP4 muxer: options go in before the first packet");
      return OM_COMMON_INVALID_ARGUMENT;
    }
    Options next = requested_;
    if (const OMError err = parseOptions(options, next); err != OM_SUCCESS) return err;
    requested_ = next;
    options_ = next;
    return OM_SUCCESS;
  }

  auto setMetadata(const Dictionary& metadata) -> OMError override {
    if (finalized_ || init_frozen_) return OM_COMMON_INVALID_ARGUMENT;
    metadata_ = metadata;
    return OM_SUCCESS;
  }

  auto setChapters(std::span<const Chapter> chapters) -> OMError override {
    if (finalized_ || init_frozen_) return OM_COMMON_INVALID_ARGUMENT;
    if (!chapters.empty() && options_.fragmented) {
      log(OM_CATEGORY_MUXER, OM_LEVEL_WARNING, "MP4 muxer: a fragmented file keeps chapters in `chpl` only");
    }
    chapters_.assign(chapters.begin(), chapters.end());
    std::ranges::stable_sort(chapters_, {}, &Chapter::start_us);
    return OM_SUCCESS;
  }

private:
  struct MoovContext {
    int64_t payload_base = 0; // where the media data starts in the file
    int64_t moov_offset = 0;  // where moov will go
    bool co64 = false;
    bool fragmented = false;
    bool mehd = false;
    int64_t fragment_duration = 0; // movie timescale
    size_t* mehd_pos = nullptr;    // out: where mehd's duration sits in the result
    bool patchable_edits = false;  // edit durations get patched in at the end
  };

  struct EditPlan {
    bool write = false;
    int64_t empty_movie = 0;
    int64_t media_time = 0;
    int64_t duration_movie = 0;
    int64_t cts_shift = 0;
  };

  // ---- State ----
  Options requested_; // as set; options_ is what this file is being written with
  Options options_;
  std::unique_ptr<OutputStream> output_;
  Sink sink_;
  Dictionary metadata_;
  std::vector<Chapter> chapters_;
  std::vector<std::unique_ptr<MuxTrack>> tracks_;
  std::vector<Track> covers_;
  std::vector<std::vector<uint8_t>> cover_images_;
  std::vector<Track> attachments_;
  std::vector<uint64_t> attachment_offsets_;
  int32_t next_index_ = 0;
  bool opened_ = false;
  bool started_ = false;
  bool finalized_ = false;
  OMError fatal_ = OM_SUCCESS;
  Brand brand_ = Brand::MP4;
  uint64_t creation_ = 0; // 1904 epoch
  uint32_t movie_timescale_ = 1000;

  // Global timing
  bool global_fixed_ = false;
  int64_t global_ticks_ = 0;
  uint32_t global_timescale_ = 1;
  int64_t first_packet_us_ = NO_TIME;

  // Progressive
  int64_t mdat_header_at_ = -1;
  uint64_t media_bytes_ = 0;
  std::unique_ptr<Staging> staging_;
  std::vector<ReadyChunk> ready_;
  uint64_t ready_bytes_ = 0;
  uint64_t chunk_sequence_ = 0;

  // Fragmented
  bool init_frozen_ = false; // sample entries are decided
  uint32_t sequence_ = 0;
  uint64_t fragment_bytes_ = 0;
  int64_t fragment_start_ticks_ = 0;
  bool fragment_open_ = false;
  MuxTrack* leading_ = nullptr;
  int64_t mehd_at_ = -1;
  int64_t fragments_base_ = 0;
  uint64_t fragment_stream_bytes_ = 0;
  std::vector<std::vector<TfraEntry>> tfra_;
  std::vector<SegmentRef> segments_;

  // ---- Setup ----
  void resetState();
  auto fail(OMError err, std::string_view what) -> OMError;
  auto setupTrack(MuxTrack& t) -> bool;
  auto chooseTimescale(const MuxTrack& t) const -> uint32_t;
  void chooseBrand();
  void start();
  auto mov() const -> bool { return brand_ == Brand::MOV; }

  // ---- Packets ----
  auto makeUnits(MuxTrack& t, const Packet& packet, std::vector<Unit>& units) -> OMError;
  auto nalUnit(MuxTrack& t, const Packet& packet, Unit& unit) -> OMError;
  auto protectedNalUnit(MuxTrack& t, const Packet& packet, Unit& unit) -> OMError;
  auto deliver(MuxTrack& t, Unit unit) -> OMError;
  auto releaseReordered(MuxTrack& t, size_t keep) -> OMError;
  void submit(MuxTrack& t, Unit unit);
  void settle(MuxTrack& t, Unit& held, int64_t next_dts);
  void settleLast(MuxTrack& t);
  void settleCue(MuxTrack& t, int64_t until);
  void commit(MuxTrack& t, Unit unit, int64_t duration);
  void recordCrypto(MuxTrack& t, SampleRecord& rec, const Unit& unit);
  auto lastDuration(const MuxTrack& t, const Unit& unit) const -> int64_t;
  auto frameTicks(const MuxTrack& t, std::span<const uint8_t> bytes) const -> int64_t;

  // ---- Progressive ----
  void closeChunk(MuxTrack& t);
  void pump(bool drain);
  auto writeMedia(std::span<const uint8_t> bytes) -> bool;
  void fixGlobalOffset();
  auto editPlan(const MuxTrack& t) const -> EditPlan;
  auto finalizeProgressive() -> OMError;
  void addChapterTrack();
  void addTimecodeTrack();

  // ---- Fragmented ----
  void fixFragmentTiming();
  auto readyToCut() const -> bool;
  void cutFragment(int64_t cut_us, bool everything);
  auto emitFragmentBytes(std::span<const uint8_t> bytes) -> bool;
  auto buildInit(int64_t duration, size_t* mehd_pos) -> std::vector<uint8_t>;
  auto finalizeFragmented() -> OMError;
  auto sampleFlags(const SampleRecord& r) const -> uint32_t;
  auto fragmentEditDuration(const MuxTrack& t) const -> int64_t;

  // ---- Boxes ----
  auto ftyp() const -> std::vector<uint8_t>;
  auto styp() const -> std::vector<uint8_t>;
  auto movieDuration() const -> int64_t;
  auto buildMoov(const MoovContext& ctx) -> std::vector<uint8_t>;
  void writeTrak(BoxWriter& w, MuxTrack& t, const MoovContext& ctx);
  void writeStbl(BoxWriter& w, MuxTrack& t, const MoovContext& ctx);
  void writeSampleEntry(BoxWriter& w, MuxTrack& t, size_t description);
  void writeVisualEntry(BoxWriter& w, MuxTrack& t, size_t description);
  void writeAudioEntry(BoxWriter& w, MuxTrack& t);
  void writeVisualExtras(BoxWriter& w, MuxTrack& t);
  void writeProtection(BoxWriter& w, const MuxTrack& t);
  void writeSampleEncryption(BoxWriter& w, const MuxTrack& t, std::span<const SampleRecord> records,
                             int64_t saio_base, bool fragment);
  void writeRollGroup(BoxWriter& w, const MuxTrack& t, uint32_t count, bool fragment);
  void writeUdta(BoxWriter& w);
  void writeIlst(BoxWriter& w);
  void writeTrackUdta(BoxWriter& w, const MuxTrack& t);
  void writeAttachmentItems(BoxWriter& w, const MoovContext& ctx);
  auto rollDistance(const MuxTrack& t) const -> int16_t;
};

// ==== Setup ====================================================================================

void BMFFMuxer::resetState() {
  options_ = requested_;
  output_.reset();
  tracks_.clear();
  covers_.clear();
  cover_images_.clear();
  attachments_.clear();
  attachment_offsets_.clear();
  next_index_ = 0;
  started_ = finalized_ = false;
  fatal_ = OM_SUCCESS;
  brand_ = Brand::MP4;
  creation_ = 0;
  movie_timescale_ = 1000;
  global_fixed_ = false;
  global_ticks_ = 0;
  global_timescale_ = 1;
  first_packet_us_ = NO_TIME;
  mdat_header_at_ = -1;
  media_bytes_ = 0;
  staging_.reset();
  ready_.clear();
  ready_bytes_ = 0;
  chunk_sequence_ = 0;
  init_frozen_ = false;
  sequence_ = 0;
  fragment_bytes_ = 0;
  fragment_start_ticks_ = 0;
  fragment_open_ = false;
  leading_ = nullptr;
  mehd_at_ = -1;
  fragments_base_ = 0;
  fragment_stream_bytes_ = 0;
  tfra_.clear();
  segments_.clear();
}

auto BMFFMuxer::open(std::unique_ptr<OutputStream> output) -> OMError {
  if (!output || !output->isValid()) {
    log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "MP4 muxer: invalid output stream");
    return OM_IO_INVALID_STREAM;
  }
  if (opened_) close();
  resetState();
  output_ = std::move(output);
  sink_.reset(output_.get());
  opened_ = true;
  return OM_SUCCESS;
}

void BMFFMuxer::close() {
  if (opened_ && !finalized_) finalize();
  output_.reset();
  sink_.reset(nullptr);
  opened_ = false;
}

auto BMFFMuxer::fail(OMError err, std::string_view what) -> OMError {
  log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "MP4 muxer: {}", what);
  if (fatal_ == OM_SUCCESS) fatal_ = err;
  return err;
}

auto BMFFMuxer::chooseTimescale(const MuxTrack& t) const -> uint32_t {
  Rational tb = t.info.time_base;
  if (tb.num > 0 && tb.den > 0) {
    const int32_t g = std::gcd(tb.num, tb.den);
    tb = {tb.num / g, tb.den / g};
  }
  const bool tb_ok = tb.num > 0 && tb.den > 0;
  switch (t.kind) {
    case Kind::AUDIO: {
      const uint32_t rate = t.codec == OM_CODEC_OPUS ? 48000 : t.info.format.audio.sample_rate;
      if (rate) return rate;
      return tb_ok ? static_cast<uint32_t>(tb.den) : 48000;
    }
    case Kind::VIDEO: {
      if (options_.video_timescale) return options_.video_timescale;
      if (!tb_ok) return 90000;
      // A millisecond time base under a known frame rate takes a timescale the rate divides, so
      // 23.976 fps keeps exact durations instead of alternating 41 and 42 ms.
      const Rational fr = t.info.format.video.framerate;
      if (tb.num == 1 && tb.den <= 1000 && fr.num > 0 && fr.den > 0 && fr.num <= 240000) {
        const uint32_t scale = static_cast<uint32_t>(fr.num) * (fr.den == 1 ? 1000u : 1u);
        if (scale >= static_cast<uint32_t>(tb.den)) return scale;
      }
      return static_cast<uint32_t>(tb.den);
    }
    default: return tb_ok ? static_cast<uint32_t>(tb.den) : 1000;
  }
}

auto BMFFMuxer::setupTrack(MuxTrack& t) -> bool {
  const auto& f = t.info.format;
  t.codec = f.codec_id;
  const bool qt = mov();

  auto unsupported = [&](std::string_view why = {}) {
    log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "MP4 muxer: track {}: codec {:#010x} cannot go into ISO BMFF{}{}", t.index,
        static_cast<uint32_t>(t.codec), why.empty() ? "" : ": ", why);
    return false;
  };

  switch (f.type) {
    case OM_MEDIA_VIDEO: t.kind = Kind::VIDEO; t.handler = fourcc("vide"); break;
    case OM_MEDIA_AUDIO: t.kind = Kind::AUDIO; t.handler = fourcc("soun"); break;
    case OM_MEDIA_SUBTITLE: t.kind = Kind::SUBTITLE; break;
    default: return unsupported("not audio, video or subtitles");
  }

  const bool in_band = options_.in_band_parameter_sets;
  switch (t.codec) {
    // ---- Video
    case OM_CODEC_H264:
      t.nal = NalCodec::AVC;
      t.framing = Framing::NAL;
      t.entry_type = in_band ? fourcc("avc3") : fourcc("avc1");
      break;
    case OM_CODEC_HEVC:
      t.nal = NalCodec::HEVC;
      t.framing = Framing::NAL;
      t.entry_type = in_band ? fourcc("hev1") : fourcc("hvc1");
      break;
    case OM_CODEC_VVC:
      t.nal = NalCodec::VVC;
      t.framing = Framing::NAL;
      t.entry_type = in_band ? fourcc("vvi1") : fourcc("vvc1");
      break;
    case OM_CODEC_AV1: t.framing = Framing::AV1; t.entry_type = fourcc("av01"); break;
    case OM_CODEC_VP9: t.entry_type = fourcc("vp09"); break;
    case OM_CODEC_VP8: t.entry_type = fourcc("vp08"); break;
    case OM_CODEC_EVC:
      if (t.info.extradata.empty()) return unsupported("EVC needs its evcC as extradata");
      t.entry_type = fourcc("evc1");
      break;
    case OM_CODEC_MPEG4:
    case OM_CODEC_H262: t.entry_type = fourcc("mp4v"); break;
    case OM_CODEC_JPEG: t.entry_type = qt ? fourcc("jpeg") : fourcc("mp4v"); break;
    case OM_CODEC_PNG: t.entry_type = qt ? fourcc("png ") : fourcc("mp4v"); break;
    case OM_CODEC_H263: t.entry_type = fourcc("s263"); break;
    case OM_CODEC_VC3:
      // Avid's tag for the DNxHR resolutions, as FFmpeg writes them; AVdn for DNxHD, and for
      // a stream of unknown profile, which every reader also takes for either.
      t.entry_type = f.profile >= OM_PROFILE_DNXHR_LB && f.profile <= OM_PROFILE_DNXHR_444
                         ? fourcc("AVdh")
                         : fourcc("AVdn");
      break;
    case OM_CODEC_PRORES:
      // Not stated: 422, which is what the FFmpeg encoders make of 4:2:2 pictures.
      switch (f.profile) {
        case OM_PROFILE_PRORES_PROXY: t.entry_type = fourcc("apco"); break;
        case OM_PROFILE_PRORES_LT: t.entry_type = fourcc("apcs"); break;
        case OM_PROFILE_PRORES_HQ: t.entry_type = fourcc("apch"); break;
        case OM_PROFILE_PRORES_4444: t.entry_type = fourcc("ap4h"); break;
        case OM_PROFILE_PRORES_XQ: t.entry_type = fourcc("ap4x"); break;
        default: t.entry_type = fourcc("apcn"); break;
      }
      break;

    // ---- Audio
    case OM_CODEC_AAC:
    case OM_CODEC_MP3:
    case OM_CODEC_MP2: t.entry_type = fourcc("mp4a"); break;
    case OM_CODEC_VORBIS:
      if (t.info.extradata.empty()) return unsupported("Vorbis needs its headers as extradata");
      t.entry_type = fourcc("mp4a");
      break;
    case OM_CODEC_OPUS: t.entry_type = fourcc("Opus"); break;
    case OM_CODEC_FLAC: t.entry_type = fourcc("fLaC"); break;
    case OM_CODEC_ALAC:
      if (t.info.extradata.size() < 24) return unsupported("ALAC needs its configuration as extradata");
      t.entry_type = fourcc("alac");
      break;
    case OM_CODEC_AC3: t.entry_type = fourcc("ac-3"); break;
    case OM_CODEC_EAC3: t.entry_type = fourcc("ec-3"); break;
    case OM_CODEC_AC4:
      if (t.info.extradata.empty()) return unsupported("AC-4 needs its dac4 as extradata");
      t.entry_type = fourcc("ac-4");
      break;
    case OM_CODEC_TRUEHD: t.entry_type = fourcc("mlpa"); break;
    case OM_CODEC_DTS:
      switch (f.profile) {
        case OM_PROFILE_DTS_HD_HRA: t.entry_type = fourcc("dtsh"); break;
        case OM_PROFILE_DTS_HD_MA: t.entry_type = fourcc("dtsl"); break;
        case OM_PROFILE_DTS_EXPRESS: t.entry_type = fourcc("dtse"); break;
        default: t.entry_type = fourcc("dtsc"); break;
      }
      break;
    case OM_CODEC_PCM_U8:
    case OM_CODEC_PCM_S16LE:
    case OM_CODEC_PCM_S16BE:
    case OM_CODEC_PCM_S24LE:
    case OM_CODEC_PCM_S24BE:
    case OM_CODEC_PCM_S32LE:
    case OM_CODEC_PCM_S32BE:
    case OM_CODEC_PCM_F32LE:
    case OM_CODEC_PCM_F64LE: {
      uint32_t bits = 16;
      if (t.codec == OM_CODEC_PCM_U8) bits = 8;
      else if (t.codec == OM_CODEC_PCM_S24LE || t.codec == OM_CODEC_PCM_S24BE) bits = 24;
      else if (t.codec == OM_CODEC_PCM_S32LE || t.codec == OM_CODEC_PCM_S32BE || t.codec == OM_CODEC_PCM_F32LE) bits = 32;
      else if (t.codec == OM_CODEC_PCM_F64LE) bits = 64;
      if (f.audio.channels == 0) return unsupported("PCM without a channel count");
      t.info.format.audio.bit_depth = bits;
      t.pcm_frame_bytes = bits / 8 * f.audio.channels;
      if (qt) {
        t.qt_pcm = true;
        switch (t.codec) {
          case OM_CODEC_PCM_U8: t.entry_type = fourcc("raw "); break;
          case OM_CODEC_PCM_S16LE: t.entry_type = fourcc("sowt"); break;
          case OM_CODEC_PCM_S16BE: t.entry_type = fourcc("twos"); break;
          case OM_CODEC_PCM_S24LE:
          case OM_CODEC_PCM_S24BE: t.entry_type = fourcc("in24"); break;
          case OM_CODEC_PCM_S32LE:
          case OM_CODEC_PCM_S32BE: t.entry_type = fourcc("in32"); break;
          case OM_CODEC_PCM_F32LE: t.entry_type = fourcc("fl32"); break;
          default: t.entry_type = fourcc("fl64"); break;
        }
      } else {
        if (t.codec == OM_CODEC_PCM_U8) return unsupported("unsigned PCM has no MP4 form; write MOV");
        const bool is_float = t.codec == OM_CODEC_PCM_F32LE || t.codec == OM_CODEC_PCM_F64LE;
        t.entry_type = is_float ? fourcc("fpcm") : fourcc("ipcm");
      }
      break;
    }

    // ---- Subtitles
    case OM_CODEC_MOV_TEXT:
    case OM_CODEC_SUBRIP:
    case OM_CODEC_ASS:
    case OM_CODEC_SSA:
      t.entry_type = fourcc("tx3g");
      t.handler = fourcc("sbtl");
      t.fill_gaps = true;
      if (t.codec != OM_CODEC_MOV_TEXT) t.framing = Framing::TX3G;
      break;
    case OM_CODEC_WEBVTT:
      t.entry_type = fourcc("wvtt");
      t.handler = fourcc("text");
      t.fill_gaps = true;
      t.framing = Framing::WVTT;
      break;
    case OM_CODEC_TTML:
      t.entry_type = fourcc("stpp");
      t.handler = fourcc("subt");
      break;
    case OM_CODEC_CEA608:
      t.entry_type = fourcc("c608");
      t.handler = fourcc("clcp");
      break;
    default: return unsupported();
  }

  // Dolby Vision streams without a compatible base layer take sample entries of their own.
  if (t.nal && t.info.metadata.getBool(DOLBY_VISION_PRESENT)) {
    const std::string entry = t.info.metadata.getString(DOLBY_VISION_SAMPLE_ENTRY);
    const int32_t profile = t.info.metadata.getInt32(DOLBY_VISION_PROFILE, -1);
    if (entry == "dvh1" || entry == "dvhe" || entry == "dva1" || entry == "dvav") {
      const bool hevc = entry[2] == 'h';
      if (hevc == (t.codec == OM_CODEC_HEVC)) {
        t.entry_type = hevc ? (in_band ? fourcc("dvhe") : fourcc("dvh1")) : (in_band ? fourcc("dvav") : fourcc("dva1"));
      }
    } else if (profile == 5 && t.codec == OM_CODEC_HEVC) {
      t.entry_type = in_band ? fourcc("dvhe") : fourcc("dvh1");
    }
  }

  t.timescale = chooseTimescale(t);
  if (t.info.time_base.num > 0 && t.info.time_base.den > 0) {
    t.tb_num = t.info.time_base.num;
    t.tb_den = t.info.time_base.den;
    const int64_t g = std::gcd(t.tb_num, t.tb_den);
    t.tb_num /= g;
    t.tb_den /= g;
  } else {
    t.tb_num = 1;
    t.tb_den = t.timescale;
  }

  if (t.kind == Kind::AUDIO) {
    const uint32_t decoder_rate = t.codec == OM_CODEC_OPUS ? 48000 : f.audio.sample_rate;
    if (decoder_rate) {
      const int32_t delay = t.info.metadata.getInt32(ENCODER_DELAY, 0);
      const int32_t padding = t.info.metadata.getInt32(ENCODER_PADDING, 0);
      if (delay > 0) t.delay_ticks = rescale(delay, t.timescale, decoder_rate);
      if (padding > 0) t.padding_ticks = rescale(padding, t.timescale, decoder_rate);
    }
  }

  if (t.nal) t.in_length_size = parameterSetsFromExtradata(*t.nal, t.info.extradata, t.descriptions.front());

  // A track whose packets will be protected can say so up front, so a sample entry written before
  // its first protected packet (a fragmented file's, with a clear lead) already says it.
  if (t.info.metadata.getBool(ENCRYPTED)) {
    if (const auto kid = t.info.metadata.getBinary(ENCRYPTION_KEY_ID); kid && kid->size() == 16) {
      CencKey key;
      key.is_protected = true;
      key.iv_size = 8;
      std::memcpy(key.kid, kid->data(), 16);
      const std::string scheme = t.info.metadata.getString(ENCRYPTION_SCHEME);
      if (scheme == "cbcs") {
        t.scheme = OM_ENCRYPTION_CBCS;
        key.iv_size = 16;
        key.crypt = 1;
        key.skip = 9;
      } else if (scheme == "cens") {
        t.scheme = OM_ENCRYPTION_CENS;
      } else if (scheme == "cbc1") {
        t.scheme = OM_ENCRYPTION_CBC1;
        key.iv_size = 16;
      } else {
        t.scheme = OM_ENCRYPTION_CENC;
      }
      t.keys.push_back(key);
      t.key_seeded = true;
    }
  }
  return true;
}

void BMFFMuxer::chooseBrand() {
  if (options_.brand != Brand::AUTO) {
    brand_ = options_.brand;
    return;
  }
  brand_ = Brand::MP4;
  bool all_itunes_audio = !tracks_.empty();
  for (auto& t : tracks_) {
    const OMCodecId c = t->source.format.codec_id;
    if (c == OM_CODEC_PRORES || c == OM_CODEC_VC3 || c == OM_CODEC_PNG || isPcm(c)) {
      brand_ = Brand::MOV;
      return;
    }
    if (t->source.format.type != OM_MEDIA_AUDIO || (c != OM_CODEC_AAC && c != OM_CODEC_ALAC)) all_itunes_audio = false;
  }
  if (all_itunes_audio && !options_.fragmented) brand_ = Brand::M4A;
}

auto BMFFMuxer::addTrack(const Track& track) -> int32_t {
  if (!opened_ || finalized_ || started_) {
    log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "MP4 muxer: tracks go in after open() and before the first packet");
    return -1;
  }
  const int32_t index = next_index_;

  // Cover art rides in the metadata, attachments in the file's item list: neither is a track.
  if (track.isCover() || track.format.type == OM_MEDIA_IMAGE) {
    Track cover = track;
    cover.index = index;
    covers_.push_back(std::move(cover));
    cover_images_.emplace_back();
    ++next_index_;
    return index;
  }
  if (track.isAttachment()) {
    if (track.extradata.empty()) {
      log(OM_CATEGORY_MUXER, OM_LEVEL_WARNING, "MP4 muxer: an attachment without data is left out");
      return -1;
    }
    Track att = track;
    att.index = index;
    attachments_.push_back(std::move(att));
    ++next_index_;
    return index;
  }

  auto t = std::make_unique<MuxTrack>();
  t->source = track;
  t->info = track;
  t->index = index;
  // A brand guess, settled at the first packet once every track is known.
  brand_ = options_.brand == Brand::AUTO ? (isPcm(track.format.codec_id) ? Brand::MOV : Brand::MP4) : options_.brand;
  if (!setupTrack(*t)) return -1;
  tracks_.push_back(std::move(t));
  ++next_index_;
  return index;
}

void BMFFMuxer::start() {
  if (started_) return;
  started_ = true;

  // The brand is chosen from all the tracks, and decides how some codecs are stored.
  chooseBrand();
  for (auto& t : tracks_) {
    auto fresh = std::make_unique<MuxTrack>();
    fresh->source = t->source;
    fresh->info = t->source;
    fresh->index = t->index;
    if (setupTrack(*fresh)) t = std::move(fresh);
  }

  for (size_t i = 0; i < tracks_.size(); ++i) tracks_[i]->id = static_cast<uint32_t>(i + 1);
  for (const Kind kind : {Kind::VIDEO, Kind::AUDIO, Kind::SUBTITLE}) {
    for (auto& t : tracks_) {
      if (!leading_ && t->kind == kind) leading_ = t.get();
    }
  }

  // Creation time: the option, else the metadata's, else now.
  int64_t unix_time = 0;
  if (options_.creation_time) {
    unix_time = *options_.creation_time;
  } else if (const auto parsed = date_time::parseIso8601Utc(metadata_.getString(CREATION_TIME))) {
    unix_time = *parsed;
  } else {
    unix_time = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  }
  creation_ = unix_time > 0 ? static_cast<uint64_t>(unix_time + EPOCH_1904_OFFSET) : 0;

  // Movie timescale: sample exact for the first audio track, else the video's own.
  movie_timescale_ = options_.movie_timescale;
  for (auto& t : tracks_) {
    if (!movie_timescale_ && t->kind == Kind::AUDIO && t->timescale >= 1000 && t->timescale <= 384000) {
      movie_timescale_ = t->timescale;
    }
  }
  for (auto& t : tracks_) {
    if (!movie_timescale_ && t->kind == Kind::VIDEO && t->timescale >= 1000 && t->timescale <= 1'000'000) {
      movie_timescale_ = t->timescale;
    }
  }
  if (!movie_timescale_) movie_timescale_ = 1000;

  // One enabled track per kind unless several are marked default, subtitles only where marked;
  // alternatives share a group.
  for (const Kind kind : {Kind::VIDEO, Kind::AUDIO, Kind::SUBTITLE}) {
    std::vector<MuxTrack*> of_kind;
    for (auto& t : tracks_) {
      if (t->kind == kind) of_kind.push_back(t.get());
    }
    auto marked = [](const MuxTrack* t) { return (t->info.disposition & (OM_DISPOSITION_DEFAULT | OM_DISPOSITION_FORCED)) != 0; };
    const bool any_marked = std::ranges::any_of(of_kind, marked);
    for (size_t i = 0; i < of_kind.size(); ++i) {
      MuxTrack* t = of_kind[i];
      t->enabled = kind == Kind::SUBTITLE || any_marked ? marked(t) : i == 0;
      if (of_kind.size() > 1) t->alternate_group = static_cast<uint16_t>(kind == Kind::AUDIO ? 1 : kind == Kind::SUBTITLE ? 2 : 3);
    }
  }

  if (!sink_.canSeek() && !options_.fragmented) options_.faststart = true;

  if (options_.fragmented) {
    if (brand_ == Brand::CMAF && tracks_.size() > 1) {
      log(OM_CATEGORY_MUXER, OM_LEVEL_WARNING, "MP4 muxer: a CMAF track file holds one track; this one has {}", tracks_.size());
    }
    // The sidx goes ahead of the segments: written straight out, they are moved behind it at the end.
    if (options_.segment_index == SegmentIndex::GLOBAL && !sink_.canReadBack()) {
      staging_ = std::make_unique<Staging>(options_.staging_limit);
    }
    tfra_.resize(tracks_.size());
    return;
  }

  // An output that can be read back takes the media data as usual, and finalize() moves it behind
  // the moov.
  if (options_.faststart && !sink_.canReadBack()) {
    staging_ = std::make_unique<Staging>(options_.staging_limit);
    return;
  }
  // ftyp, then an 8-byte `free` the mdat header grows into should the media outgrow 4 GiB.
  sink_.write(ftyp());
  BoxWriter w;
  w.u32(8).u32(fourcc("free"));
  w.u32(8).u32(fourcc("mdat"));
  mdat_header_at_ = sink_.pos();
  sink_.write(w.view());
}

// ==== Packets ==================================================================================

auto BMFFMuxer::writePacket(const Packet& packet) -> OMError {
  if (!opened_ || finalized_) return OM_FORMAT_MUXING_FAILED;
  if (fatal_ != OM_SUCCESS) return fatal_;

  int32_t index = packet.stream_index;
  if (index < 0 && tracks_.size() == 1 && covers_.empty() && attachments_.empty()) index = tracks_.front()->index;
  for (size_t i = 0; i < covers_.size(); ++i) {
    if (covers_[i].index == index) {
      cover_images_[i].assign(packet.bytes.begin(), packet.bytes.end());
      return OM_SUCCESS;
    }
  }

  start();
  if (fatal_ != OM_SUCCESS) return fatal_;
  MuxTrack* track = nullptr;
  for (auto& t : tracks_) {
    if (t->index == index) track = t.get();
  }
  if (!track) {
    log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "MP4 muxer: no track {}", packet.stream_index);
    return OM_FORMAT_STREAM_NOT_FOUND;
  }
  if (packet.bytes.empty() && track->kind != Kind::SUBTITLE) return OM_SUCCESS;

  if (isCodecHeader(track->codec, packet.bytes)) return OM_SUCCESS;

  std::vector<Unit> units;
  if (const OMError err = makeUnits(*track, packet, units); err != OM_SUCCESS) return err;
  for (Unit& unit : units) {
    if (track->derive_dts == 1) {
      track->reorder_pts.push(unit.pts);
      track->reorder.push_back(std::move(unit));
      if (const OMError err = releaseReordered(*track, REORDER_DEPTH); err != OM_SUCCESS) return err;
    } else if (const OMError err = deliver(*track, std::move(unit)); err != OM_SUCCESS) {
      return err;
    }
  }
  if (sink_.failed() || (staging_ && staging_->failed())) return fail(OM_IO_WRITE_FAILED, "writing failed");
  return fatal_;
}

auto BMFFMuxer::makeUnits(MuxTrack& t, const Packet& packet, std::vector<Unit>& units) -> OMError {
  Unit unit;
  if (packet.pts == UNSET_TS && packet.dts == UNSET_TS) {
    // No timestamps at all: carry on from the previous packet.
    unit.dts = t.held ? t.held->dts + std::max<int64_t>(lastDuration(t, *t.held), 1) : 0;
    unit.pts = unit.dts;
  } else {
    const int64_t dts = packet.dts != UNSET_TS ? packet.dts : packet.pts;
    const int64_t pts = packet.pts != UNSET_TS ? packet.pts : packet.dts;
    unit.dts = t.toTicks(dts) - t.delay_ticks;
    unit.pts = t.toTicks(pts) - t.delay_ticks;
  }
  unit.duration = packet.duration > 0 ? t.toTicks(packet.duration) : 0;
  unit.sync = packet.is_keyframe || t.kind != Kind::VIDEO;
  if (packet.encryption && packet.encryption->scheme != OM_ENCRYPTION_NONE) unit.encryption = *packet.encryption;

  if (t.derive_dts < 0) {
    // A stream that may reorder frames but comes without decode times of its own.
    const bool reorders = t.codec == OM_CODEC_H264 || t.codec == OM_CODEC_HEVC || t.codec == OM_CODEC_VVC ||
                          t.codec == OM_CODEC_MPEG4 || t.codec == OM_CODEC_H262 || t.codec == OM_CODEC_EVC;
    t.derive_dts = reorders && packet.pts != UNSET_TS && (packet.dts == UNSET_TS || packet.dts == packet.pts) ? 1 : 0;
  }
  if (first_packet_us_ == NO_TIME) first_packet_us_ = t.ticksToUs(unit.dts);

  const std::span<const uint8_t> bytes = packet.bytes;
  switch (t.framing) {
    case Framing::NAL: {
      const OMError err = unit.encryption ? protectedNalUnit(t, packet, unit) : nalUnit(t, packet, unit);
      if (err != OM_SUCCESS) return err;
      break;
    }

    case Framing::AV1:
      if (!unit.encryption) {
        if (auto stripped = av1StripTemporalDelimiters(bytes)) unit.payload = Payload::owning(std::move(*stripped));
      }
      if (!unit.payload.size()) unit.payload = Payload::of(packet, bytes);
      break;

    case Framing::TX3G: {
      std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
      const bool ass = t.codec == OM_CODEC_ASS || t.codec == OM_CODEC_SSA;
      if (ass) text = assEventText(text);
      unit.payload = Payload::owning(tx3gSample(styleText(text, ass)));
      break;
    }

    case Framing::WVTT:
      if (looksLikeBoxes(bytes, {fourcc("vttc"), fourcc("vtte"), fourcc("vtta")})) {
        unit.payload = Payload::of(packet, bytes);
      } else {
        unit.payload = Payload::owning(wvttSample({reinterpret_cast<const char*>(bytes.data()), bytes.size()}));
      }
      break;

    case Framing::ADTS:
    case Framing::RAW:
      if (t.codec == OM_CODEC_AAC && t.framing == Framing::RAW && !unit.encryption && t.sample_count == 0 && !t.held &&
          parseAdtsFrame(bytes)) {
        t.framing = Framing::ADTS;
      }
      if (t.framing == Framing::RAW) unit.payload = Payload::of(packet, bytes);
      break;
  }

  if (t.framing == Framing::ADTS) {
    // Every ADTS frame is one AAC frame and one sample; the packet's time is shared out evenly.
    std::vector<std::pair<size_t, size_t>> frames;
    size_t pos = 0;
    while (pos < bytes.size()) {
      const auto frame = parseAdtsFrame(bytes.subspan(pos));
      if (!frame || frame->frame_size <= frame->header_size) break;
      if (t.derived_config.empty() && t.info.extradata.empty()) {
        t.derived_config.assign(frame->audio_specific_config, frame->audio_specific_config + 2);
        if (!t.info.format.audio.sample_rate) t.info.format.audio.sample_rate = frame->sample_rate;
        if (!t.info.format.audio.channels) t.info.format.audio.channels = frame->channels;
      }
      frames.emplace_back(pos + frame->header_size, frame->frame_size - frame->header_size);
      pos += frame->frame_size;
    }
    if (frames.empty()) return fail(OM_FORMAT_INVALID_PACKET, "an AAC packet is neither raw nor ADTS");
    const uint32_t rate = std::max<uint32_t>(t.info.format.audio.sample_rate, 1);
    const int64_t per_frame = unit.duration > 0 ? unit.duration / static_cast<int64_t>(frames.size())
                                                : rescale(1024, t.timescale, rate);
    for (size_t i = 0; i < frames.size(); ++i) {
      Unit u;
      u.dts = unit.dts + per_frame * static_cast<int64_t>(i);
      u.pts = unit.pts + per_frame * static_cast<int64_t>(i);
      u.duration = frames.size() > 1 ? per_frame : unit.duration;
      u.sync = true;
      u.payload = Payload::of(packet, bytes.subspan(frames[i].first, frames[i].second));
      units.push_back(std::move(u));
    }
    return OM_SUCCESS;
  }

  // The first sync sample is what a sample entry is derived from where the track says nothing.
  if (unit.sync && t.first_sync_sample.empty() && !unit.encryption) {
    bool keep = false;
    switch (t.codec) {
      case OM_CODEC_VP8:
      case OM_CODEC_VP9:
      case OM_CODEC_AV1:
      case OM_CODEC_AC3:
      case OM_CODEC_EAC3:
      case OM_CODEC_DTS:
      case OM_CODEC_TRUEHD: keep = true; break;
      case OM_CODEC_FLAC:
      case OM_CODEC_MPEG4:
      case OM_CODEC_H262: keep = t.info.extradata.empty(); break;
      default: break;
    }
    if (keep) t.first_sync_sample.assign(unit.payload.view.begin(), unit.payload.view.end());
  }

  // Audio timestamps in a time base coarser than the samples (Matroska's milliseconds) are
  // rounded: frames that follow on within that rounding are laid end to end by sample count.
  if (t.kind == Kind::AUDIO) {
    const int64_t tick = rescale(t.tb_num, t.timescale, static_cast<uint64_t>(t.tb_den));
    const int64_t frame = tick > 1 ? frameTicks(t, unit.payload.view) : 0;
    if (frame > 0) {
      if (t.next_audio_dts != NO_TIME && std::abs(unit.dts - t.next_audio_dts) <= tick) {
        unit.pts += t.next_audio_dts - unit.dts;
        unit.dts = t.next_audio_dts;
      }
      if (unit.duration > 0 && std::abs(unit.duration - frame) <= tick) unit.duration = frame;
      t.next_audio_dts = unit.dts + frame;
    }
  }
  units.push_back(std::move(unit));
  return OM_SUCCESS;
}

// Annex-B or length-prefixed NAL units to 4-byte length prefixes. Parameter sets the sample entry
// already holds are dropped; new ones join it while nothing has used it yet. A change later on
// opens another sample entry in a progressive file and stays in the samples of a fragmented one.
auto BMFFMuxer::nalUnit(MuxTrack& t, const Packet& packet, Unit& unit) -> OMError {
  const NalCodec codec = *t.nal;
  const auto units = splitNalUnits(packet.bytes, t.in_length_size);
  if (units.empty()) return fail(OM_FORMAT_INVALID_PACKET, "a video packet holds no NAL units");

  const bool used = t.held.has_value() || t.sample_count > 0;
  const bool frozen = options_.fragmented && (init_frozen_ || used);
  ParameterSets* sets = &t.descriptions.back();

  bool conflict = false;
  for (const NalUnitRef& u : units) {
    const NalRole role = nalRole(codec, nalUnitType(codec, u.nal));
    if (!isParameterSet(role)) continue;
    const int32_t id = parameterSetId(codec, role, u.nal);
    if (id >= 0 && !sets->compatible(role, id, u.nal)) conflict = true;
  }
  bool in_band = options_.in_band_parameter_sets;
  if (conflict) {
    if (!used) {
      *sets = {};
    } else if (!options_.fragmented) {
      t.descriptions.emplace_back();
      sets = &t.descriptions.back();
    } else {
      in_band = true;
      if (!t.warned_in_band_change) {
        log(OM_CATEGORY_MUXER, OM_LEVEL_WARNING,
            "MP4 muxer: track {} changes parameter sets midway; a fragmented file keeps them in the samples", t.index);
        t.warned_in_band_change = true;
      }
    }
  }

  std::vector<uint8_t> out;
  out.reserve(packet.bytes.size() + units.size() * 2);
  auto append = [&](std::span<const uint8_t> nal) {
    const size_t at = out.size();
    out.resize(at + 4 + nal.size());
    store_u32_be(out.data() + at, static_cast<uint32_t>(nal.size()));
    std::memcpy(out.data() + at + 4, nal.data(), nal.size());
  };
  bool changed = t.in_length_size != 4 || !tilesAsLengthPrefixed(packet.bytes, 4);
  for (const NalUnitRef& u : units) {
    const NalRole role = nalRole(codec, nalUnitType(codec, u.nal));
    if (role == NalRole::AUD) {
      changed = true;
      continue;
    }
    if (isParameterSet(role)) {
      const int32_t id = parameterSetId(codec, role, u.nal);
      bool in_entry = false;
      if (id >= 0) {
        if (sets->contains(role, id, u.nal)) {
          in_entry = true;
        } else if (!frozen && sets->compatible(role, id, u.nal)) {
          sets->put(role, id, u.nal);
          in_entry = true;
        }
      }
      if (in_entry && !in_band) {
        changed = true;
        continue;
      }
    }
    append(u.nal);
  }
  if (out.empty()) {
    // Nothing but parameter sets: they stay, as the sample needs some content.
    for (const NalUnitRef& u : units) append(u.nal);
  }

  unit.description = static_cast<uint32_t>(t.descriptions.size());
  const SampleDependency dep = nalSampleDependency(codec, units, unit.sync);
  unit.sdtp = static_cast<uint8_t>(dep.is_leading << 6 | dep.depends_on << 4 | dep.is_depended_on << 2 | dep.has_redundancy);
  unit.payload = changed ? Payload::owning(std::move(out)) : Payload::of(packet, packet.bytes);
  return OM_SUCCESS;
}

// A protected access unit keeps every NAL unit, parameter sets included, as only the clear ranges
// can be looked into; start codes become 4-byte lengths and the subsample map follows each byte a
// prefix gains or loses.
auto BMFFMuxer::protectedNalUnit(MuxTrack& t, const Packet& packet, Unit& unit) -> OMError {
  SampleEncryption& enc = *unit.encryption;
  const std::span<const uint8_t> in = packet.bytes;
  unit.description = static_cast<uint32_t>(t.descriptions.size());
  if (enc.nal_length_size == 4) {
    unit.payload = Payload::of(packet, in);
    return OM_SUCCESS;
  }

  struct Prefix {
    size_t at;
    size_t width;
  };
  std::vector<Prefix> prefixes;
  if (enc.nal_length_size) {
    for (const NalUnitRef& u : splitNalUnits(in, enc.nal_length_size)) prefixes.push_back({u.prefix_offset, u.prefix_size});
  } else {
    // Start codes, looked for in clear ranges only: ciphertext may well hold 00 00 01.
    auto scan = [&](size_t begin, size_t end) {
      end = std::min(end, in.size());
      for (size_t i = begin; i + 3 <= end; ++i) {
        if (in[i] == 0 && in[i + 1] == 0 && in[i + 2] == 1) {
          const size_t start = (i > begin && in[i - 1] == 0) ? i - 1 : i;
          prefixes.push_back({start, i + 3 - start});
          i += 2;
        }
      }
    };
    if (enc.subsamples.empty()) {
      scan(0, in.size());
    } else {
      size_t pos = 0;
      for (const SubsampleEntry& s : enc.subsamples) {
        scan(pos, pos + s.clear_bytes);
        pos += s.clear_bytes + s.protected_bytes;
      }
    }
  }
  if (prefixes.empty()) {
    unit.payload = Payload::of(packet, in);
    return OM_SUCCESS;
  }

  std::vector<size_t> sub_start;
  size_t sub_pos = 0;
  for (const SubsampleEntry& s : enc.subsamples) {
    sub_start.push_back(sub_pos);
    sub_pos += s.clear_bytes + s.protected_bytes;
  }
  std::vector<uint8_t> out;
  out.reserve(in.size() + prefixes.size() * 2);
  out.insert(out.end(), in.begin(), in.begin() + static_cast<ptrdiff_t>(prefixes.front().at));
  for (size_t k = 0; k < prefixes.size(); ++k) {
    const size_t nal_begin = prefixes[k].at + prefixes[k].width;
    const size_t nal_end = k + 1 < prefixes.size() ? prefixes[k + 1].at : in.size();
    const size_t at = out.size();
    out.resize(at + 4);
    store_u32_be(out.data() + at, static_cast<uint32_t>(nal_end - nal_begin));
    out.insert(out.end(), in.begin() + static_cast<ptrdiff_t>(nal_begin), in.begin() + static_cast<ptrdiff_t>(nal_end));
    const int64_t grow = 4 - static_cast<int64_t>(prefixes[k].width);
    if (grow != 0 && !sub_start.empty()) {
      const auto it = std::upper_bound(sub_start.begin(), sub_start.end(), prefixes[k].at);
      const auto s = static_cast<size_t>(std::distance(sub_start.begin(), it)) - 1;
      enc.subsamples[s].clear_bytes = static_cast<uint32_t>(static_cast<int64_t>(enc.subsamples[s].clear_bytes) + grow);
    }
  }
  enc.nal_length_size = 4;
  unit.payload = Payload::owning(std::move(out));
  return OM_SUCCESS;
}

auto BMFFMuxer::deliver(MuxTrack& t, Unit unit) -> OMError {
  if (t.held && unit.dts < t.held->dts) {
    return fail(OM_FORMAT_INVALID_TIMESTAMP,
                std::format("track {}: decode timestamps go backwards ({} after {})", t.index, unit.dts, t.held->dts));
  }
  submit(t, std::move(unit));
  return OM_SUCCESS;
}

// Samples waiting for a decode time get the smallest pts not yet given out, once enough have come
// after them that nothing later can still present earlier.
auto BMFFMuxer::releaseReordered(MuxTrack& t, size_t keep) -> OMError {
  while (t.reorder.size() > keep) {
    Unit unit = std::move(t.reorder.front());
    t.reorder.pop_front();
    unit.dts = t.reorder_pts.top();
    t.reorder_pts.pop();
    if (const OMError err = deliver(t, std::move(unit)); err != OM_SUCCESS) return err;
  }
  return OM_SUCCESS;
}

// Durations come from the next sample's decode time, so each sample waits for its successor.
void BMFFMuxer::submit(MuxTrack& t, Unit unit) {
  t.received_us = std::max(t.received_us, t.ticksToUs(unit.dts));
  if (t.cue_end != NO_TIME) {
    // The previous cue went out on its own duration: an empty sample spans the gap, and a cue
    // starting before the previous one ended waits for it.
    const int64_t end = t.cue_end;
    t.cue_end = NO_TIME;
    if (unit.dts > end) {
      Unit empty;
      empty.dts = empty.pts = end;
      empty.sync = true;
      empty.payload = Payload::owning(t.entry_type == fourcc("wvtt") ? wvttSample({}) : std::vector<uint8_t>(2, 0));
      commit(t, std::move(empty), unit.dts - end);
    } else if (unit.dts < end) {
      if (unit.duration > 0) unit.duration = std::max<int64_t>(unit.duration - (end - unit.dts), 1);
      unit.pts += end - unit.dts;
      unit.dts = end;
    }
  }
  if (t.held) {
    Unit held = std::move(*t.held);
    t.held.reset();
    settle(t, held, unit.dts);
  }
  t.held = std::move(unit);
}

void BMFFMuxer::settle(MuxTrack& t, Unit& held, int64_t next_dts) {
  const int64_t duration = next_dts - held.dts;
  if (t.fill_gaps && held.duration > 0 && held.duration < duration) {
    // A cue ends before the next one begins: an empty sample covers the gap.
    const int64_t end = held.dts + held.duration;
    const int64_t gap = next_dts - end;
    commit(t, std::move(held), end - held.dts);
    Unit empty;
    empty.dts = empty.pts = end;
    empty.sync = true;
    empty.payload = Payload::owning(t.entry_type == fourcc("wvtt") ? wvttSample({}) : std::vector<uint8_t>(2, 0));
    commit(t, std::move(empty), gap);
    return;
  }
  commit(t, std::move(held), duration);
}

// A cue that says how long it lasts need not wait for the next one: a fragment can take it.
void BMFFMuxer::settleCue(MuxTrack& t, int64_t until) {
  if (!t.fill_gaps || &t == leading_ || !t.held || t.held->duration <= 0) return;
  const int64_t end = t.held->dts + t.held->duration;
  if (end > until) {
    // A cue across the cut is split, so every fragment shows what is on screen during it.
    if (t.held->dts >= until) return;
    Unit head;
    head.dts = head.pts = t.held->dts;
    head.sync = true;
    head.description = t.held->description;
    head.payload = Payload::owning({t.held->payload.view.begin(), t.held->payload.view.end()});
    commit(t, std::move(head), until - t.held->dts);
    t.held->dts = t.held->pts = until;
    t.held->duration = end - until;
    return;
  }
  Unit held = std::move(*t.held);
  t.held.reset();
  const int64_t duration = held.duration;
  commit(t, std::move(held), duration);
  t.cue_end = end;
}

void BMFFMuxer::settleLast(MuxTrack& t) {
  releaseReordered(t, 0);
  if (!t.held) return;
  Unit held = std::move(*t.held);
  t.held.reset();
  int64_t d = lastDuration(t, held);
  // An audio frame cut short by the container still decodes whole: the edit list trims the rest.
  if (const int64_t frame = frameTicks(t, held.payload.view); frame > d && held.duration > 0) {
    t.padding_ticks = std::max(t.padding_ticks, frame - d);
    d = frame;
  }
  commit(t, std::move(held), d);
}

auto BMFFMuxer::lastDuration(const MuxTrack& t, const Unit& unit) const -> int64_t {
  if (unit.duration > 0) return unit.duration;
  if (const int64_t frame = frameTicks(t, unit.payload.view)) return frame;
  if (t.last_duration) return t.last_duration;
  if (t.kind == Kind::VIDEO) {
    const Rational fr = t.info.format.video.framerate;
    if (fr.num > 0 && fr.den > 0) return std::max<int64_t>(rescale(fr.den, t.timescale, static_cast<uint64_t>(fr.num)), 1);
    return std::max<int64_t>(t.timescale / 25, 1);
  }
  return t.timescale; // a subtitle that never said how long it lasts: a second
}

// How long an audio frame plays, from its own bitstream; 0 when that does not say.
auto BMFFMuxer::frameTicks(const MuxTrack& t, std::span<const uint8_t> bytes) const -> int64_t {
  if (t.kind == Kind::AUDIO) {
    const uint32_t rate = t.codec == OM_CODEC_OPUS ? 48000 : t.info.format.audio.sample_rate;
    uint32_t samples = 0;
    switch (t.codec) {
      case OM_CODEC_AAC: samples = 1024; break;
      case OM_CODEC_MP3:
      case OM_CODEC_MP2: samples = mpegAudioFrameSamples(bytes); break;
      case OM_CODEC_AC3: samples = 1536; break;
      case OM_CODEC_EAC3: samples = eac3AccessUnitSamples(bytes); break;
      case OM_CODEC_OPUS: samples = opusPacketSamples(bytes); break;
      case OM_CODEC_FLAC: samples = flacFrameSamples(bytes); break;
      case OM_CODEC_TRUEHD: samples = truehdUnitSamples(bytes, rate); break;
      case OM_CODEC_DTS: samples = dtsFrameSamples(bytes); break;
      case OM_CODEC_ALAC: {
        const auto& e = t.info.extradata;
        const size_t at = e.size() >= 36 ? 12 : e.size() == 28 ? 4 : 0;
        if (e.size() >= at + 4) samples = load_u32_be(e.data() + at);
        break;
      }
      default:
        if (t.pcm_frame_bytes) samples = static_cast<uint32_t>(bytes.size() / t.pcm_frame_bytes);
        break;
    }
    if (samples && rate) return rescale(samples, t.timescale, rate);
  }
  return 0;
}

void BMFFMuxer::recordCrypto(MuxTrack& t, SampleRecord& rec, const Unit& unit) {
  CencKey key;
  CryptoRecord cr;
  if (unit.encryption) {
    const SampleEncryption& e = *unit.encryption;
    key.is_protected = true;
    key.iv_size = e.iv_size == 16 ? 16 : e.iv_size == 0 ? 0 : 8;
    key.crypt = e.crypt_byte_block;
    key.skip = e.skip_byte_block;
    std::memcpy(key.kid, e.key_id, 16);
    if (key.iv_size == 0) std::memcpy(key.constant_iv, e.iv, 16);
    else std::memcpy(cr.iv, e.iv, 16);
    cr.iv_size = key.iv_size;
    if (t.scheme == OM_ENCRYPTION_NONE) t.scheme = e.scheme;
    cr.sub_first = static_cast<uint32_t>(t.subsamples.size());
    for (const SubsampleEntry& s : e.subsamples) {
      // Clear counts are 16-bit: larger ones are split over entries with nothing protected.
      uint32_t clear = s.clear_bytes;
      while (clear > UINT16_MAX) {
        t.subsamples.push_back({UINT16_MAX, 0});
        clear -= UINT16_MAX;
      }
      t.subsamples.push_back({clear, s.protected_bytes});
    }
    cr.sub_count = static_cast<uint32_t>(t.subsamples.size() - cr.sub_first);
    if (cr.sub_count) t.any_subsamples = true;
    if (t.key_seeded && !init_frozen_) {
      // The metadata only foretold the key; the packets say how it is used.
      t.keys.front() = key;
      t.scheme = e.scheme;
    }
    t.key_seeded = false;
  } else if (t.keys.empty()) {
    return; // a clear track, or the clear lead of one not yet known to be protected
  }
  auto it = std::ranges::find(t.keys, key);
  if (it == t.keys.end()) {
    t.keys.push_back(key);
    it = t.keys.end() - 1;
  }
  cr.key = static_cast<uint32_t>(it - t.keys.begin());
  rec.crypto = static_cast<int32_t>(t.crypto.size());
  t.crypto.push_back(cr);
}

void BMFFMuxer::commit(MuxTrack& t, Unit unit, int64_t duration) {
  duration = std::clamp<int64_t>(duration, 0, UINT32_MAX);
  SampleRecord rec;
  rec.dts = unit.dts;
  rec.cto = unit.pts - unit.dts;
  rec.duration = static_cast<uint32_t>(duration);
  rec.size = static_cast<uint32_t>(unit.payload.size());
  rec.description = unit.description;
  rec.sync = unit.sync;
  rec.sdtp = unit.sdtp;
  recordCrypto(t, rec, unit);

  if (!t.have_samples) {
    t.have_samples = true;
    t.first_dts = rec.dts;
    t.min_pts = unit.pts;
    t.max_pts_end = unit.pts + duration;
    t.min_cto = rec.cto;
  }
  t.min_cto = std::min(t.min_cto, rec.cto);
  t.min_pts = std::min(t.min_pts, unit.pts);
  t.max_pts_end = std::max(t.max_pts_end, unit.pts + duration);
  t.last_dts = rec.dts;
  t.media_duration += duration;
  if (duration) t.last_duration = static_cast<uint32_t>(duration);
  t.total_bytes += rec.size;
  t.max_sample_size = std::max(t.max_sample_size, rec.size);
  ++t.sample_count;

  if (options_.fragmented) {
    if (&t == leading_ && fragment_open_) {
      const int64_t elapsed = t.ticksToUs(rec.dts - fragment_start_ticks_);
      int64_t target = options_.fragment_duration_us;
      if (target == 0 && (t.kind != Kind::VIDEO || !options_.fragment_sync_only)) target = MICROS;
      const bool due = options_.fragment_sync_only ? rec.sync && elapsed >= target : elapsed >= target;
      if (due && readyToCut()) cutFragment(t.ticksToUs(rec.dts), false);
    }
    if (&t == leading_ && !fragment_open_) {
      fragment_open_ = true;
      fragment_start_ticks_ = rec.dts;
    }
    t.fragment.push_back({rec, std::move(unit.payload)});
    fragment_bytes_ += rec.size;
    const uint64_t cap = options_.fragment_max_bytes ? options_.fragment_max_bytes : options_.max_interleave_bytes;
    if (fragment_bytes_ >= cap && readyToCut()) cutFragment(0, true);
    return;
  }

  // Progressive
  if (!t.open_chunk.empty()) {
    const bool full = t.ticksToUs(rec.dts) - t.open_chunk_start >= options_.chunk_duration_us ||
                      t.open_chunk_bytes + rec.size > options_.max_chunk_bytes ||
                      rec.description != t.chunks.back().description;
    if (full) closeChunk(t);
  }
  if (t.open_chunk.empty()) {
    ChunkRecord chunk;
    chunk.first_sample = static_cast<uint32_t>(t.samples.size());
    chunk.description = rec.description;
    t.chunks.push_back(chunk);
    t.open_chunk_start = t.ticksToUs(rec.dts);
  }
  t.samples.push_back(rec);
  ++t.chunks.back().samples;
  t.open_chunk_bytes += rec.size;
  t.open_chunk.push_back(std::move(unit.payload));
  pump(false);
}

// ==== Progressive layout =======================================================================

void BMFFMuxer::closeChunk(MuxTrack& t) {
  if (t.open_chunk.empty()) return;
  ReadyChunk ready;
  ready.track = &t;
  ready.chunk = t.chunks.size() - 1;
  ready.start_us = t.open_chunk_start;
  ready.sequence = chunk_sequence_++;
  ready.payloads = std::move(t.open_chunk);
  ready.bytes = t.open_chunk_bytes;
  ready_bytes_ += ready.bytes;
  t.open_chunk.clear();
  t.open_chunk_bytes = 0;
  // In start time order; equal times keep the order they closed in.
  const auto pos = std::upper_bound(ready_.begin(), ready_.end(), ready, [](const ReadyChunk& a, const ReadyChunk& b) {
    return a.start_us != b.start_us ? a.start_us < b.start_us : a.sequence < b.sequence;
  });
  ready_.insert(pos, std::move(ready));
}

auto BMFFMuxer::writeMedia(std::span<const uint8_t> bytes) -> bool {
  media_bytes_ += bytes.size();
  return staging_ ? staging_->append(bytes) : sink_.write(bytes);
}

// Writes closed chunks in time order, each once no other track can still close an earlier one;
// a track lagging too far behind stops holding the others back.
void BMFFMuxer::pump(bool drain) {
  while (!ready_.empty()) {
    ReadyChunk& head = ready_.front();
    bool go = drain || ready_bytes_ > options_.max_interleave_bytes;
    if (!go) {
      go = std::ranges::all_of(tracks_, [&](const std::unique_ptr<MuxTrack>& t) {
        if (t.get() == head.track) return true;
        // The earliest a chunk of this track could still start at.
        int64_t bound = t->received_us == NO_TIME ? first_packet_us_ : t->received_us;
        if (t->held) bound = std::min(bound, t->ticksToUs(t->held->dts));
        if (!t->open_chunk.empty()) bound = std::min(bound, t->open_chunk_start);
        return bound >= head.start_us || head.start_us - bound > options_.max_interleave_delta_us;
      });
    }
    if (!go) break;
    head.track->chunks[head.chunk].offset = media_bytes_;
    for (const Payload& p : head.payloads) writeMedia(p.view);
    ready_bytes_ -= head.bytes;
    ready_.erase(ready_.begin());
  }
}

// The earliest presentation across the tracks moves to zero, unless priming already sits before it.
void BMFFMuxer::fixGlobalOffset() {
  if (global_fixed_) return;
  global_fixed_ = true;
  bool any = false;
  int64_t best_us = 0;
  for (auto& t : tracks_) {
    if (t->kind == Kind::CHAPTERS || t->kind == Kind::TIMECODE) continue;
    int64_t min_pts = 0;
    if (options_.fragmented) {
      if (t->fragment.empty()) continue;
      min_pts = std::numeric_limits<int64_t>::max();
      for (const auto& s : t->fragment) min_pts = std::min(min_pts, s.record.dts + s.record.cto);
    } else {
      if (!t->have_samples) continue;
      min_pts = t->min_pts;
    }
    const int64_t us = t->ticksToUs(min_pts);
    if (!any || us < best_us) {
      best_us = us;
      global_ticks_ = min_pts;
      global_timescale_ = t->timescale;
      any = true;
    }
  }
  if (!any || !options_.normalize_start || best_us <= 0) {
    global_ticks_ = 0;
    global_timescale_ = 1;
  }
}

auto BMFFMuxer::editPlan(const MuxTrack& t) const -> EditPlan {
  EditPlan plan;
  if (!t.have_samples) return plan;
  const bool synthetic = t.kind == Kind::CHAPTERS || t.kind == Kind::TIMECODE;
  if (!options_.edit_lists || synthetic) {
    plan.duration_movie = rescale(t.media_duration, movie_timescale_, t.timescale);
    if (!options_.negative_cts && t.min_cto < 0) plan.cts_shift = t.min_cto;
    return plan;
  }
  const int64_t global = rescale(global_ticks_, t.timescale, global_timescale_);
  const int64_t visible = std::max(t.min_pts, global);
  int64_t end = t.max_pts_end - t.padding_ticks;
  if (end <= visible) end = t.max_pts_end;
  plan.empty_movie = rescale(visible - global, movie_timescale_, t.timescale);
  plan.duration_movie = rescale(end - visible, movie_timescale_, t.timescale);
  // Composition offsets are written less cts_shift: media composition time = pts - first_dts - cts_shift.
  if (options_.negative_cts && t.kind == Kind::VIDEO && visible > t.first_dts && t.min_pts >= global) {
    // The reordering delay goes into the composition offsets rather than the edit.
    plan.cts_shift = visible - t.first_dts;
  } else if (t.min_cto < 0) {
    // Frames presented before they decode (derived decode times): offsets move up to zero.
    plan.cts_shift = t.min_cto;
  }
  plan.media_time = visible - t.first_dts - plan.cts_shift;
  plan.write = plan.empty_movie > 0 || plan.media_time != 0 || end < t.max_pts_end;
  return plan;
}

auto BMFFMuxer::movieDuration() const -> int64_t {
  int64_t d = 0;
  for (auto& t : tracks_) {
    if (t->kind == Kind::CHAPTERS || t->kind == Kind::TIMECODE) continue;
    if (options_.fragmented) {
      d = std::max(d, fragmentEditDuration(*t));
    } else {
      const EditPlan plan = editPlan(*t);
      d = std::max(d, plan.empty_movie + plan.duration_movie);
    }
  }
  return d;
}

// The QuickTime chapter track: a text track the audio and video point at through `chap`.
void BMFFMuxer::addChapterTrack() {
  if (chapters_.empty()) return;
  const int64_t movie_end_us = rescale(movieDuration(), MICROS, movie_timescale_);
  auto owned = std::make_unique<MuxTrack>();
  MuxTrack& ct = *owned;
  ct.kind = Kind::CHAPTERS;
  ct.handler = fourcc("text");
  ct.entry_type = fourcc("text");
  ct.timescale = 1000;
  ct.enabled = false;
  ct.id = static_cast<uint32_t>(tracks_.size() + 1);
  tracks_.push_back(std::move(owned));

  int64_t cursor = 0;
  for (size_t i = 0; i < chapters_.size(); ++i) {
    const Chapter& c = chapters_[i];
    const int64_t start_ms = std::max(rescale(c.start_us, 1000, MICROS), cursor);
    int64_t end_us = i + 1 < chapters_.size() ? chapters_[i + 1].start_us
                     : movie_end_us > c.start_us ? movie_end_us
                                                 : c.start_us + MICROS;
    if (c.end_us > c.start_us) end_us = std::min(end_us, c.end_us);
    const int64_t end_ms = std::max(rescale(end_us, 1000, MICROS), start_ms + 1);
    if (start_ms > cursor) {
      // Time before this chapter that none covers: an untitled stretch.
      Unit gap;
      gap.dts = gap.pts = cursor;
      gap.sync = true;
      gap.payload = Payload::owning(std::vector<uint8_t>(2, 0));
      commit(ct, std::move(gap), start_ms - cursor);
    }
    BoxWriter w;
    const std::string_view title = std::string_view(c.title).substr(0, UINT16_MAX);
    w.u16(static_cast<uint16_t>(title.size()));
    w.str(title);
    w.u32(12).u32(fourcc("encd")).u32(0x00000100); // the text is UTF-8
    Unit u;
    u.dts = u.pts = start_ms;
    u.sync = true;
    u.payload = Payload::owning(w.take());
    commit(ct, std::move(u), end_ms - start_ms);
    cursor = end_ms;
  }
  closeChunk(ct);
  for (auto& other : tracks_) {
    if (other->kind == Kind::AUDIO || other->kind == Kind::VIDEO) other->chapter_ref = ct.id;
  }
}

void BMFFMuxer::addTimecodeTrack() {
  MuxTrack* video = nullptr;
  for (auto& t : tracks_) {
    if (!video && t->kind == Kind::VIDEO && t->have_samples) video = t.get();
  }
  if (!video) return;
  std::string tc = video->info.metadata.getString(TIMECODE);
  if (tc.empty()) tc = metadata_.getString(TIMECODE);
  if (tc.empty()) return;

  Rational fr = video->info.format.video.framerate;
  if (fr.num <= 0 || fr.den <= 0) {
    if (video->sample_count < 2 || video->media_duration <= 0) return;
    const double fps = static_cast<double>(video->sample_count) * video->timescale / static_cast<double>(video->media_duration);
    fr = std::abs(std::round(fps) - fps) < 0.01 ? Rational {static_cast<int32_t>(std::lround(fps)), 1}
                                                : Rational {static_cast<int32_t>(std::lround(fps * 1.001) * 1000), 1001};
  }
  const auto nominal = static_cast<uint32_t>(std::lround(fr.toDouble()));
  const auto code = parseTimecode(tc, nominal);
  if (!code || nominal == 0 || nominal > 255) {
    log(OM_CATEGORY_MUXER, OM_LEVEL_WARNING, "MP4 muxer: timecode '{}' is not HH:MM:SS:FF at {} fps", tc, nominal);
    return;
  }

  auto owned = std::make_unique<MuxTrack>();
  MuxTrack& tt = *owned;
  tt.kind = Kind::TIMECODE;
  tt.handler = fourcc("tmcd");
  tt.entry_type = fourcc("tmcd");
  tt.timescale = static_cast<uint32_t>(fr.num);
  tt.tmcd_frame_duration = static_cast<uint32_t>(fr.den);
  tt.tmcd_fps = static_cast<uint8_t>(nominal);
  tt.tmcd_flags = (code->drop ? 0x1u : 0u) | 0x2u; // drop frame, wraps at 24 hours
  tt.id = static_cast<uint32_t>(tracks_.size() + 1);
  tracks_.push_back(std::move(owned));
  BoxWriter w;
  w.u32(code->frame);
  Unit u;
  u.sync = true;
  u.payload = Payload::owning(w.take());
  const int64_t duration = rescale(video->media_duration, tt.timescale, video->timescale);
  commit(tt, std::move(u), std::max<int64_t>(duration, fr.den));
  closeChunk(tt);
  video->timecode_ref = tt.id;
}

auto BMFFMuxer::finalizeProgressive() -> OMError {
  for (auto& t : tracks_) settleLast(*t);
  for (auto& t : tracks_) closeChunk(*t);
  pump(true);
  fixGlobalOffset();
  addChapterTrack();
  addTimecodeTrack();
  pump(true);

  // Attachments go into the media data, addressed from the item list.
  for (const Track& att : attachments_) {
    attachment_offsets_.push_back(media_bytes_);
    writeMedia(att.extradata);
  }
  if (sink_.failed() || (staging_ && staging_->failed())) return fail(OM_IO_WRITE_FAILED, "writing the media data failed");

  if (!options_.faststart) {
    // Size the mdat; past 4 GiB it takes over the `free` ahead of it for a 64-bit size.
    BoxWriter head;
    bool patched = false;
    if (media_bytes_ + 8 <= UINT32_MAX) {
      head.u32(static_cast<uint32_t>(media_bytes_ + 8)).u32(fourcc("mdat"));
      patched = sink_.patch(mdat_header_at_ + 8, head.view());
    } else {
      head.u32(1).u32(fourcc("mdat")).u64(media_bytes_ + 16);
      patched = sink_.patch(mdat_header_at_, head.view());
    }
    if (!patched) return fail(OM_IO_WRITE_FAILED, "cannot finish the mdat header");
    MoovContext ctx;
    ctx.payload_base = mdat_header_at_ + 16;
    ctx.moov_offset = sink_.pos();
    ctx.co64 = static_cast<uint64_t>(ctx.payload_base) + media_bytes_ > UINT32_MAX;
    sink_.write(buildMoov(ctx));
    if (options_.moov_padding) {
      BoxWriter pad;
      pad.u32(options_.moov_padding + 8).u32(fourcc("free")).zeros(options_.moov_padding);
      sink_.write(pad.view());
    }
  } else if (!staging_) {
    // ftyp, the free + mdat headers and the media are out. The moov goes in after the ftyp and
    // the media moves up behind it.
    const int64_t media_at = mdat_header_at_ + 16;
    const bool large = media_bytes_ + 8 > UINT32_MAX;
    const int64_t mdat_header = large ? 16 : 8;
    const int64_t pad = options_.moov_padding ? options_.moov_padding + 8 : 0;
    MoovContext ctx;
    ctx.moov_offset = mdat_header_at_;
    std::vector<uint8_t> moov;
    int64_t base = mdat_header_at_ + mdat_header + pad;
    for (int round = 0; round < 4; ++round) {
      ctx.payload_base = base;
      ctx.co64 = static_cast<uint64_t>(base) + media_bytes_ > UINT32_MAX;
      moov = buildMoov(ctx);
      const int64_t next = mdat_header_at_ + static_cast<int64_t>(moov.size()) + mdat_header + pad;
      if (next == base) break;
      base = next;
    }
    BoxWriter head;
    head.bytes(moov);
    if (pad) head.u32(static_cast<uint32_t>(pad)).u32(fourcc("free")).zeros(static_cast<size_t>(pad - 8));
    if (large) head.u32(1).u32(fourcc("mdat")).u64(media_bytes_ + 16);
    else head.u32(static_cast<uint32_t>(media_bytes_ + 8)).u32(fourcc("mdat"));
    if (!sink_.shift(media_at, base - media_at) || !sink_.patch(mdat_header_at_, head.view())) {
      return fail(OM_IO_WRITE_FAILED, "moving the media data behind the moov failed");
    }
  } else {
    const auto head = ftyp();
    const bool large = media_bytes_ + 8 > UINT32_MAX;
    const int64_t mdat_header = large ? 16 : 8;
    const int64_t pad = options_.moov_padding ? options_.moov_padding + 8 : 0;
    MoovContext ctx;
    ctx.moov_offset = static_cast<int64_t>(head.size());
    std::vector<uint8_t> moov;
    // moov's size places the media, and where the media lands picks stco or co64: settle both.
    int64_t base = static_cast<int64_t>(head.size()) + mdat_header + pad;
    for (int round = 0; round < 4; ++round) {
      ctx.payload_base = base;
      ctx.co64 = static_cast<uint64_t>(base) + media_bytes_ > UINT32_MAX;
      moov = buildMoov(ctx);
      const int64_t next = static_cast<int64_t>(head.size() + moov.size()) + mdat_header + pad;
      if (next == base) break;
      base = next;
    }
    sink_.write(head);
    sink_.write(moov);
    if (pad) {
      BoxWriter free_box;
      free_box.u32(static_cast<uint32_t>(pad)).u32(fourcc("free")).zeros(static_cast<size_t>(pad - 8));
      sink_.write(free_box.view());
    }
    BoxWriter mdat;
    if (large) mdat.u32(1).u32(fourcc("mdat")).u64(media_bytes_ + 16);
    else mdat.u32(static_cast<uint32_t>(media_bytes_ + 8)).u32(fourcc("mdat"));
    sink_.write(mdat.view());
    if (!staging_->copyTo(sink_)) return fail(OM_IO_WRITE_FAILED, "copying the staged media data failed");
  }
  sink_.flush();
  return sink_.failed() ? fail(OM_IO_WRITE_FAILED, "writing failed") : OM_SUCCESS;
}

// ==== Fragmented layout ========================================================================

auto BMFFMuxer::readyToCut() const -> bool {
  // Sample entries are decided at the first cut, so every audio and video track should have had
  // its say by then, unless one stays silent for too long.
  if (init_frozen_) return true;
  for (auto& t : tracks_) {
    if ((t->kind == Kind::AUDIO || t->kind == Kind::VIDEO) && !t->have_samples) {
      return fragment_bytes_ > options_.max_interleave_bytes;
    }
  }
  return true;
}

void BMFFMuxer::fixFragmentTiming() {
  fixGlobalOffset();
  for (auto& tp : tracks_) {
    MuxTrack& t = *tp;
    if (t.timing_fixed) continue;
    t.timing_fixed = true;
    const int64_t global = rescale(global_ticks_, t.timescale, global_timescale_);
    if (t.fragment.empty()) {
      t.origin_ticks = global;
      continue;
    }
    const int64_t first_dts = t.fragment.front().record.dts;
    int64_t min_pts = std::numeric_limits<int64_t>::max();
    int64_t min_cto = 0;
    for (const auto& s : t.fragment) {
      min_pts = std::min(min_pts, s.record.dts + s.record.cto);
      min_cto = std::min(min_cto, s.record.cto);
    }
    // Decode times may not go below zero. What has to move them up moves composition with them,
    // and an edit list or negative composition offsets take it back.
    const int64_t shift = std::max<int64_t>(0, global - first_dts);
    t.origin_ticks = global - shift;
    if (options_.negative_cts && t.kind == Kind::VIDEO && min_pts >= global) {
      t.cts_shift = shift;
    } else {
      if (!options_.negative_cts) t.cts_shift = min_cto;
      if (options_.edit_lists) t.edit_media_time = shift - t.cts_shift;
    }
  }
}

auto BMFFMuxer::emitFragmentBytes(std::span<const uint8_t> bytes) -> bool {
  fragment_stream_bytes_ += bytes.size();
  return staging_ ? staging_->append(bytes) : sink_.write(bytes);
}

auto BMFFMuxer::sampleFlags(const SampleRecord& r) const -> uint32_t {
  uint32_t depends = (r.sdtp >> 4) & 3;
  if (depends == 0) depends = r.sync ? 2 : 1;
  const uint32_t leading = (r.sdtp >> 6) & 3;
  const uint32_t depended = (r.sdtp >> 2) & 3;
  return leading << 26 | depends << 24 | depended << 22 | (r.sync ? 0u : 1u) << 16;
}

// What a fragmented track shows, in the movie timescale: priming skipped, padding trimmed.
auto BMFFMuxer::fragmentEditDuration(const MuxTrack& t) const -> int64_t {
  const int64_t shown = t.fragmented_duration - t.edit_media_time - t.padding_ticks;
  return std::max<int64_t>(rescale(shown, movie_timescale_, t.timescale), 0);
}

auto BMFFMuxer::buildInit(int64_t duration, size_t* mehd_pos) -> std::vector<uint8_t> {
  auto out = ftyp();
  MoovContext ctx;
  ctx.fragmented = true;
  ctx.moov_offset = static_cast<int64_t>(out.size());
  ctx.mehd = duration > 0 || mehd_pos;
  ctx.fragment_duration = duration;
  ctx.patchable_edits = mehd_pos != nullptr;
  size_t pos = 0;
  ctx.mehd_pos = &pos;
  for (auto& t : tracks_) t->elst_pos = SIZE_MAX;
  const auto moov = buildMoov(ctx);
  if (mehd_pos) *mehd_pos = ctx.mehd ? out.size() + pos : 0;
  for (auto& t : tracks_) {
    if (t->elst_pos != SIZE_MAX) t->elst_pos += out.size();
  }
  out.insert(out.end(), moov.begin(), moov.end());
  return out;
}

void BMFFMuxer::cutFragment(int64_t cut_us, bool everything) {
  for (auto& t : tracks_) {
    settleCue(*t, everything ? std::numeric_limits<int64_t>::max() : rescale(cut_us, t->timescale, MICROS));
  }
  if (std::ranges::all_of(tracks_, [](auto& t) { return t->fragment.empty(); })) return;
  fixFragmentTiming();
  if (!init_frozen_) {
    init_frozen_ = true;
    if (options_.segment_index != SegmentIndex::GLOBAL) {
      size_t mehd_pos = 0;
      const bool patchable = sink_.canSeek();
      const int64_t at = sink_.pos();
      sink_.write(buildInit(0, patchable ? &mehd_pos : nullptr));
      if (patchable && mehd_pos) mehd_at_ = at + static_cast<int64_t>(mehd_pos);
      for (auto& t : tracks_) {
        if (patchable && t->elst_pos != SIZE_MAX) t->elst_at = at + static_cast<int64_t>(t->elst_pos);
      }
    }
    fragments_base_ = sink_.pos();
  }

  struct Part {
    MuxTrack* t = nullptr;
    std::vector<FragmentSample> samples;
    uint64_t data_offset = 0; // within the mdat payload
  };
  std::vector<Part> parts;
  for (auto& tp : tracks_) {
    MuxTrack& t = *tp;
    size_t take = t.fragment.size();
    if (!everything && &t != leading_) {
      take = 0;
      while (take < t.fragment.size() && t.ticksToUs(t.fragment[take].record.dts) < cut_us) ++take;
    }
    if (take == 0) continue;
    Part part;
    part.t = &t;
    part.samples.reserve(take);
    for (size_t i = 0; i < take; ++i) {
      FragmentSample& s = t.fragment[i];
      if (s.record.dts - t.origin_ticks < 0) {
        if (!t.warned_negative) {
          log(OM_CATEGORY_MUXER, OM_LEVEL_WARNING, "MP4 muxer: track {} has samples from before the first fragment; they are left out", t.index);
          t.warned_negative = true;
        }
        continue;
      }
      part.samples.push_back(std::move(s));
    }
    t.fragment.erase(t.fragment.begin(), t.fragment.begin() + static_cast<ptrdiff_t>(take));
    if (!part.samples.empty()) parts.push_back(std::move(part));
  }
  fragment_bytes_ = 0;
  for (auto& t : tracks_) {
    for (const auto& s : t->fragment) fragment_bytes_ += s.record.size;
  }
  fragment_open_ = leading_ && !leading_->fragment.empty();
  if (fragment_open_) fragment_start_ticks_ = leading_->fragment.front().record.dts;
  if (parts.empty()) return;

  ++sequence_;
  uint64_t mdat_payload = 0;
  for (Part& p : parts) {
    p.data_offset = mdat_payload;
    for (const auto& s : p.samples) mdat_payload += s.record.size;
  }
  const bool large_mdat = mdat_payload + 8 > UINT32_MAX;
  const uint64_t mdat_header = large_mdat ? 16 : 8;

  BoxWriter w;
  w.begin(fourcc("moof"));
  w.beginFull(fourcc("mfhd"), 0);
  w.u32(sequence_);
  w.end();
  std::vector<std::pair<size_t, uint64_t>> data_offset_fields; // position in moof, payload offset
  std::vector<size_t> tfra_before;
  for (auto& list : tfra_) tfra_before.push_back(list.size());

  SegmentRef seg;
  bool seg_described = false;
  uint32_t traf_number = 0;
  for (Part& p : parts) {
    MuxTrack& t = *p.t;
    ++traf_number;
    std::vector<SampleRecord> records;
    records.reserve(p.samples.size());
    for (const auto& s : p.samples) records.push_back(s.record);
    const SampleRecord& first = records.front();

    const bool same_duration = std::ranges::all_of(records, [&](const SampleRecord& r) { return r.duration == first.duration; });
    const bool same_size = std::ranges::all_of(records, [&](const SampleRecord& r) { return r.size == first.size; });
    const uint32_t first_flags = sampleFlags(first);
    const uint32_t rest_flags = records.size() > 1 ? sampleFlags(records[1]) : first_flags;
    const bool same_rest_flags = std::all_of(records.begin() + 1, records.end(), [&](const SampleRecord& r) { return sampleFlags(r) == rest_flags; });
    const bool any_cto = std::ranges::any_of(records, [&](const SampleRecord& r) { return r.cto - t.cts_shift != 0; });
    const bool negative_cto = std::ranges::any_of(records, [&](const SampleRecord& r) { return r.cto - t.cts_shift < 0; });

    w.begin(fourcc("traf"));
    uint32_t tfhd_flags = 0x020000; // default-base-is-moof
    if (first.description != 1) tfhd_flags |= 0x02;
    if (same_duration) tfhd_flags |= 0x08;
    if (same_size) tfhd_flags |= 0x10;
    if (same_rest_flags) tfhd_flags |= 0x20;
    w.beginFull(fourcc("tfhd"), 0, tfhd_flags);
    w.u32(t.id);
    if (tfhd_flags & 0x02) w.u32(first.description);
    if (tfhd_flags & 0x08) w.u32(first.duration);
    if (tfhd_flags & 0x10) w.u32(first.size);
    if (tfhd_flags & 0x20) w.u32(rest_flags);
    w.end();

    w.beginFull(fourcc("tfdt"), 1);
    w.u64(static_cast<uint64_t>(first.dts - t.origin_ticks));
    w.end();

    uint32_t trun_flags = 0x01; // data-offset
    const bool first_flags_field = same_rest_flags && first_flags != rest_flags;
    if (first_flags_field) trun_flags |= 0x04;
    if (!same_duration) trun_flags |= 0x100;
    if (!same_size) trun_flags |= 0x200;
    if (!same_rest_flags) trun_flags |= 0x400;
    if (any_cto) trun_flags |= 0x800;
    w.beginFull(fourcc("trun"), negative_cto ? 1 : 0, trun_flags);
    w.u32(static_cast<uint32_t>(records.size()));
    data_offset_fields.emplace_back(w.size(), p.data_offset);
    w.u32(0);
    if (first_flags_field) w.u32(first_flags);
    for (const SampleRecord& r : records) {
      if (trun_flags & 0x100) w.u32(r.duration);
      if (trun_flags & 0x200) w.u32(r.size);
      if (trun_flags & 0x400) w.u32(sampleFlags(r));
      if (trun_flags & 0x800) w.u32(static_cast<uint32_t>(static_cast<int32_t>(r.cto - t.cts_shift)));
    }
    w.end();

    if (t.isProtected()) writeSampleEncryption(w, t, records, 0, true);
    if (rollDistance(t) != 0) writeRollGroup(w, t, static_cast<uint32_t>(records.size()), true);
    w.end(); // traf

    int64_t duration = 0;
    int64_t earliest = std::numeric_limits<int64_t>::max();
    for (const SampleRecord& r : records) {
      duration += r.duration;
      earliest = std::min(earliest, r.dts - t.origin_ticks + r.cto - t.cts_shift);
    }
    t.fragmented_duration += duration;

    const size_t ti = t.id - 1;
    for (size_t i = 0; i < records.size() && ti < tfra_.size(); ++i) {
      if (!records[i].sync) continue;
      tfra_[ti].push_back({records[i].dts - t.origin_ticks + records[i].cto - t.cts_shift, 0, traf_number, static_cast<uint32_t>(i + 1)});
      break;
    }
    if (&t == leading_ || !seg_described) {
      seg.earliest = earliest;
      seg.duration = duration;
      seg.sap = first.sync;
      seg_described = &t == leading_;
    }
  }
  w.end(); // moof
  const uint64_t moof_size = w.size();
  for (const auto& [pos, offset] : data_offset_fields) w.patch32(pos, static_cast<uint32_t>(moof_size + mdat_header + offset));

  std::vector<uint8_t> prefix;
  if (options_.write_styp) prefix = styp();
  if (options_.segment_index == SegmentIndex::SEGMENT && leading_) {
    // One sidx ahead of every segment, referencing the moof and mdat that follow it.
    BoxWriter s;
    s.beginFull(fourcc("sidx"), 1);
    s.u32(leading_->id).u32(leading_->timescale);
    s.u64(static_cast<uint64_t>(std::max<int64_t>(seg.earliest, 0))).u64(0);
    s.u16(0).u16(1);
    s.u32(static_cast<uint32_t>(std::min<uint64_t>(moof_size + mdat_header + mdat_payload, 0x7FFFFFFF)));
    s.u32(static_cast<uint32_t>(std::clamp<int64_t>(seg.duration, 0, UINT32_MAX)));
    s.u32(seg.sap ? 0x90000000u : 0u);
    s.end();
    const auto sidx = s.take();
    prefix.insert(prefix.end(), sidx.begin(), sidx.end());
  }
  const uint64_t moof_offset = fragment_stream_bytes_ + prefix.size();
  for (size_t i = 0; i < tfra_.size(); ++i) {
    for (size_t k = tfra_before[i]; k < tfra_[i].size(); ++k) tfra_[i][k].moof_offset = moof_offset;
  }

  BoxWriter mdat;
  if (large_mdat) mdat.u32(1).u32(fourcc("mdat")).u64(mdat_payload + 16);
  else mdat.u32(static_cast<uint32_t>(mdat_payload + 8)).u32(fourcc("mdat"));

  const uint64_t before = fragment_stream_bytes_;
  emitFragmentBytes(prefix);
  emitFragmentBytes(w.view());
  emitFragmentBytes(mdat.view());
  for (const Part& p : parts) {
    for (const auto& s : p.samples) emitFragmentBytes(s.payload.view);
  }
  seg.size = fragment_stream_bytes_ - before;
  segments_.push_back(seg);
}

auto BMFFMuxer::finalizeFragmented() -> OMError {
  for (auto& t : tracks_) settleLast(*t);
  cutFragment(0, true);
  if (!init_frozen_) {
    // Not a single sample: the init segment alone.
    fixFragmentTiming();
    init_frozen_ = true;
    if (options_.segment_index != SegmentIndex::GLOBAL) sink_.write(buildInit(0, nullptr));
    fragments_base_ = sink_.pos();
  }
  if (!attachments_.empty()) {
    log(OM_CATEGORY_MUXER, OM_LEVEL_WARNING, "MP4 muxer: a fragmented file carries no attachments; {} left out", attachments_.size());
  }

  const int64_t duration = movieDuration();
  auto base = static_cast<uint64_t>(fragments_base_);
  if (options_.segment_index == SegmentIndex::GLOBAL) {
    // The init segment, one sidx over every segment, then the segments.
    BoxWriter head;
    head.bytes(buildInit(duration, nullptr));
    if (leading_) {
      BoxWriter s;
      s.beginFull(fourcc("sidx"), 1);
      s.u32(leading_->id).u32(leading_->timescale);
      s.u64(segments_.empty() ? 0 : static_cast<uint64_t>(std::max<int64_t>(segments_.front().earliest, 0))).u64(0);
      const size_t count = std::min<size_t>(segments_.size(), UINT16_MAX);
      s.u16(0).u16(static_cast<uint16_t>(count));
      for (size_t i = 0; i < count; ++i) {
        const SegmentRef& seg = segments_[i];
        s.u32(static_cast<uint32_t>(std::min<uint64_t>(seg.size, 0x7FFFFFFF)));
        s.u32(static_cast<uint32_t>(std::clamp<int64_t>(seg.duration, 0, UINT32_MAX)));
        s.u32(seg.sap ? 0x90000000u : 0u);
      }
      s.end();
      head.bytes(s.view());
    }
    if (staging_) {
      sink_.write(head.view());
      base = static_cast<uint64_t>(sink_.pos());
      if (!staging_->copyTo(sink_)) return fail(OM_IO_WRITE_FAILED, "copying the staged fragments failed");
    } else {
      // The segments went out from fragments_base_: they move up behind the header.
      const auto head_size = static_cast<int64_t>(head.size());
      if (!sink_.shift(fragments_base_, head_size) || !sink_.patch(fragments_base_, head.view())) {
        return fail(OM_IO_WRITE_FAILED, "moving the segments behind the sidx failed");
      }
      base = static_cast<uint64_t>(fragments_base_ + head_size);
    }
  } else if (mehd_at_ >= 0) {
    uint8_t value[8];
    store_u64_be(value, static_cast<uint64_t>(std::max<int64_t>(duration, 0)));
    sink_.patch(mehd_at_, value);
    for (auto& t : tracks_) {
      if (t->elst_at < 0) continue;
      store_u64_be(value, static_cast<uint64_t>(fragmentEditDuration(*t)));
      sink_.patch(t->elst_at, value);
    }
  }

  if (options_.write_mfra && std::ranges::any_of(tfra_, [](auto& l) { return !l.empty(); })) {
    BoxWriter w;
    w.begin(fourcc("mfra"));
    for (size_t i = 0; i < tfra_.size(); ++i) {
      if (tfra_[i].empty()) continue;
      w.beginFull(fourcc("tfra"), 1);
      w.u32(tracks_[i]->id);
      w.u32(0); // traf, trun and sample numbers in a byte each
      w.u32(static_cast<uint32_t>(tfra_[i].size()));
      for (const TfraEntry& e : tfra_[i]) {
        w.u64(static_cast<uint64_t>(std::max<int64_t>(e.time, 0)));
        w.u64(base + e.moof_offset);
        w.u8(static_cast<uint8_t>(std::min<uint32_t>(e.traf, 255)));
        w.u8(1);
        w.u8(static_cast<uint8_t>(std::min<uint32_t>(e.sample, 255)));
      }
      w.end();
    }
    w.beginFull(fourcc("mfro"), 0);
    w.u32(static_cast<uint32_t>(w.size() + 4));
    w.end();
    w.end();
    sink_.write(w.view());
  }
  sink_.flush();
  if (sink_.failed() || (staging_ && staging_->failed())) return fail(OM_IO_WRITE_FAILED, "writing failed");
  return OM_SUCCESS;
}

auto BMFFMuxer::flush() -> OMError {
  if (!opened_ || finalized_ || !started_) return OM_SUCCESS;
  if (fatal_ != OM_SUCCESS) return fatal_;
  if (options_.fragmented) {
    if (readyToCut()) cutFragment(0, true);
  } else {
    for (auto& t : tracks_) closeChunk(*t);
    pump(true);
  }
  sink_.flush();
  return sink_.failed() ? fail(OM_IO_WRITE_FAILED, "writing failed") : OM_SUCCESS;
}

auto BMFFMuxer::finalize() -> OMError {
  if (!opened_) return OM_FORMAT_MUXING_FAILED;
  if (finalized_) return fatal_;
  if (sink_.failed()) {
    finalized_ = true;
    return fatal_ != OM_SUCCESS ? fatal_ : OM_IO_WRITE_FAILED;
  }
  start();
  finalized_ = true;
  const OMError err = options_.fragmented ? finalizeFragmented() : finalizeProgressive();
  return fatal_ != OM_SUCCESS ? fatal_ : err;
}

// ==== Boxes ====================================================================================

auto BMFFMuxer::ftyp() const -> std::vector<uint8_t> {
  std::vector<uint32_t> compatible;
  uint32_t major = fourcc("isom");
  uint32_t minor = 0x200;
  auto add = [&](uint32_t b) {
    if (std::ranges::find(compatible, b) == compatible.end()) compatible.push_back(b);
  };
  bool avc = false, av1 = false;
  for (auto& t : tracks_) {
    avc = avc || t->codec == OM_CODEC_H264;
    av1 = av1 || t->codec == OM_CODEC_AV1;
  }

  switch (brand_) {
    case Brand::MOV:
      major = fourcc("qt  ");
      add(fourcc("qt  "));
      break;
    case Brand::M4A:
      major = fourcc("M4A ");
      add(fourcc("M4A "));
      add(fourcc("isom"));
      add(fourcc("iso2"));
      add(fourcc("mp42"));
      break;
    case Brand::THREEGP:
      major = fourcc("3gp6");
      minor = 0x100;
      add(fourcc("3gp6"));
      add(fourcc("isom"));
      add(fourcc("iso2"));
      break;
    case Brand::CMAF:
      major = fourcc("cmfc");
      minor = 0;
      add(fourcc("cmfc"));
      if (options_.negative_cts) add(fourcc("cmf2"));
      add(fourcc("iso6"));
      add(fourcc("isom"));
      break;
    default:
      add(fourcc("isom"));
      add(fourcc("iso2"));
      if (options_.negative_cts) add(fourcc("iso4"));
      add(fourcc("mp41"));
      break;
  }
  if (options_.fragmented && brand_ != Brand::MOV) {
    add(fourcc("iso5"));
    add(fourcc("iso6"));
    if (brand_ != Brand::CMAF) add(fourcc("dash"));
  }
  if (avc && brand_ != Brand::MOV) add(fourcc("avc1"));
  if (av1 && brand_ != Brand::MOV) add(fourcc("av01"));

  BoxWriter w;
  w.begin(fourcc("ftyp"));
  w.u32(major).u32(minor);
  for (const uint32_t b : compatible) w.u32(b);
  w.end();
  return w.take();
}

auto BMFFMuxer::styp() const -> std::vector<uint8_t> {
  BoxWriter w;
  w.begin(fourcc("styp"));
  if (brand_ == Brand::CMAF) {
    w.u32(fourcc("cmfs")).u32(0);
    w.u32(fourcc("cmfs")).u32(fourcc("cmff")).u32(fourcc("cmfc")).u32(fourcc("iso6"));
  } else {
    w.u32(fourcc("msdh")).u32(0);
    w.u32(fourcc("msdh"));
    if (options_.segment_index != SegmentIndex::NONE) w.u32(fourcc("msix"));
    w.u32(fourcc("iso6"));
  }
  w.end();
  return w.take();
}

auto BMFFMuxer::buildMoov(const MoovContext& ctx) -> std::vector<uint8_t> {
  const int64_t duration = ctx.fragmented ? 0 : movieDuration();
  BoxWriter w;
  w.begin(fourcc("moov"));

  const bool v1 = !fitsU32(duration) || creation_ > UINT32_MAX;
  w.beginFull(fourcc("mvhd"), v1 ? 1 : 0);
  if (v1) w.u64(creation_).u64(creation_).u32(movie_timescale_).u64(static_cast<uint64_t>(duration));
  else w.u32(static_cast<uint32_t>(creation_)).u32(static_cast<uint32_t>(creation_)).u32(movie_timescale_).u32(static_cast<uint32_t>(duration));
  w.u32(0x00010000).u16(0x0100).zeros(10);
  for (const uint32_t m : {0x00010000u, 0u, 0u, 0u, 0x00010000u, 0u, 0u, 0u, 0x40000000u}) w.u32(m);
  w.zeros(24);
  w.u32(static_cast<uint32_t>(tracks_.size() + 1));
  w.end();

  for (auto& t : tracks_) writeTrak(w, *t, ctx);

  if (ctx.fragmented) {
    w.begin(fourcc("mvex"));
    if (ctx.mehd) {
      w.beginFull(fourcc("mehd"), 1);
      if (ctx.mehd_pos) *ctx.mehd_pos = w.size();
      w.u64(static_cast<uint64_t>(std::max<int64_t>(ctx.fragment_duration, 0)));
      w.end();
    }
    for (auto& t : tracks_) {
      w.beginFull(fourcc("trex"), 0);
      w.u32(t->id).u32(1).u32(0).u32(0).u32(0);
      w.end();
    }
    w.end();
  }

  writeUdta(w);
  if (!attachments_.empty() && !ctx.fragmented) writeAttachmentItems(w, ctx);

  // Protection system headers: the file's, else the first a track carries.
  std::optional<std::span<const uint8_t>> pssh = metadata_.getBinary(ENCRYPTION_INIT_DATA);
  for (auto& t : tracks_) {
    if (!pssh) pssh = t->info.metadata.getBinary(ENCRYPTION_INIT_DATA);
  }
  if (pssh) {
    std::span<const uint8_t> rest = *pssh;
    while (looksLikeBoxes(rest, {fourcc("pssh")})) {
      const uint32_t size = load_u32_be(rest.data());
      w.bytes(rest.first(size));
      rest = rest.subspan(size);
    }
  }

  // XMP: QuickTime keeps it in udta, MP4 in a uuid box.
  if (!mov()) {
    if (const Value* xmp = metadata_.get(XMP)) {
      static constexpr uint8_t XMP_UUID[16] = {0xBE, 0x7A, 0xCF, 0xCB, 0x97, 0xA9, 0x42, 0xE8,
                                               0x9C, 0x71, 0x99, 0x94, 0x91, 0xE3, 0xAF, 0xAC};
      w.begin(fourcc("uuid"));
      w.bytes(XMP_UUID);
      if (const auto bin = xmp->getBinary()) w.bytes(*bin);
      else w.str(xmp->toString());
      w.end();
    }
  }
  w.end();
  return w.take();
}

void BMFFMuxer::writeTrak(BoxWriter& w, MuxTrack& t, const MoovContext& ctx) {
  EditPlan plan;
  if (!ctx.fragmented) {
    plan = editPlan(t);
    t.cts_shift = plan.cts_shift;
  }
  const int64_t track_duration = ctx.fragmented ? 0 : plan.empty_movie + plan.duration_movie;
  const int64_t media_duration = ctx.fragmented ? 0 : t.media_duration;

  w.begin(fourcc("trak"));

  // ---- tkhd
  uint32_t width = 0, height = 0;
  if (t.kind == Kind::VIDEO) {
    width = t.info.format.video.width;
    height = t.info.format.video.height;
    const Rational sar = t.info.format.video.sample_aspect_ratio;
    if (sar.num > 0 && sar.den > 0 && sar.num != sar.den) {
      width = static_cast<uint32_t>(rescale(width, static_cast<uint64_t>(sar.num), static_cast<uint64_t>(sar.den)));
    }
  } else if (t.kind == Kind::SUBTITLE) {
    for (auto& v : tracks_) {
      if (v->kind == Kind::VIDEO) {
        width = v->info.format.video.width;
        height = v->info.format.video.height;
        break;
      }
    }
  }
  const bool tkhd_v1 = !fitsU32(track_duration) || creation_ > UINT32_MAX;
  uint32_t flags = 0x2 | 0x4; // in movie, in preview
  if (t.enabled) flags |= 0x1;
  if (t.kind == Kind::CHAPTERS) flags = 0;
  w.beginFull(fourcc("tkhd"), tkhd_v1 ? 1 : 0, flags);
  if (tkhd_v1) w.u64(creation_).u64(creation_).u32(t.id).u32(0).u64(static_cast<uint64_t>(track_duration));
  else w.u32(static_cast<uint32_t>(creation_)).u32(static_cast<uint32_t>(creation_)).u32(t.id).u32(0).u32(static_cast<uint32_t>(track_duration));
  w.u64(0);
  w.i16(t.kind == Kind::SUBTITLE ? -1 : 0);
  w.u16(t.alternate_group);
  w.u16(t.kind == Kind::AUDIO ? 0x0100 : 0);
  w.u16(0);
  // Display matrix: clockwise rotation about the picture, translated back into view.
  int32_t rotation = ((t.info.metadata.getInt32(ROTATION, 0) % 360) + 360) % 360;
  if (t.kind != Kind::VIDEO) rotation = 0;
  constexpr int32_t ONE = 0x10000;
  const auto w16 = static_cast<int32_t>(width << 16);
  const auto h16 = static_cast<int32_t>(height << 16);
  int32_t m[9] = {ONE, 0, 0, 0, ONE, 0, 0, 0, 0x40000000};
  if (rotation == 90) {
    m[0] = 0, m[1] = ONE, m[3] = -ONE, m[4] = 0, m[6] = h16;
  } else if (rotation == 180) {
    m[0] = -ONE, m[4] = -ONE, m[6] = w16, m[7] = h16;
  } else if (rotation == 270) {
    m[0] = 0, m[1] = -ONE, m[3] = ONE, m[4] = 0, m[7] = w16;
  }
  for (const int32_t v : m) w.i32(v);
  w.u32(width << 16).u32(height << 16);
  w.end();

  // ---- tref
  if (t.chapter_ref || t.timecode_ref) {
    w.begin(fourcc("tref"));
    if (t.chapter_ref) {
      w.begin(fourcc("chap"));
      w.u32(t.chapter_ref);
      w.end();
    }
    if (t.timecode_ref) {
      w.begin(fourcc("tmcd"));
      w.u32(t.timecode_ref);
      w.end();
    }
    w.end();
  }

  // ---- edts
  if (ctx.fragmented) {
    // Audio gets an edit even with nothing to skip, so its padding can be trimmed at the end.
    const bool known_end = ctx.fragment_duration > 0;
    if (t.edit_media_time != 0 || ((known_end || ctx.patchable_edits) && t.kind == Kind::AUDIO)) {
      // Duration 0 until the end is known: the edit runs over whatever fragments follow.
      w.begin(fourcc("edts"));
      w.beginFull(fourcc("elst"), 1);
      w.u32(1);
      t.elst_pos = w.size();
      w.u64(known_end ? static_cast<uint64_t>(fragmentEditDuration(t)) : 0).i64(t.edit_media_time).u32(0x00010000);
      w.end();
      w.end();
    }
  } else if (plan.write) {
    const bool v1e = !fitsU32(plan.empty_movie) || !fitsU32(plan.duration_movie) || !fitsI32(plan.media_time);
    w.begin(fourcc("edts"));
    w.beginFull(fourcc("elst"), v1e ? 1 : 0);
    w.u32(plan.empty_movie > 0 ? 2 : 1);
    auto entry = [&](int64_t dur, int64_t media_time) {
      if (v1e) w.u64(static_cast<uint64_t>(dur)).i64(media_time);
      else w.u32(static_cast<uint32_t>(dur)).i32(static_cast<int32_t>(media_time));
      w.u32(0x00010000);
    };
    if (plan.empty_movie > 0) entry(plan.empty_movie, -1);
    entry(plan.duration_movie, plan.media_time);
    w.end();
    w.end();
  }

  // ---- mdia
  w.begin(fourcc("mdia"));
  const std::string language = t.info.metadata.getString(LANGUAGE);
  const auto packed = iso639(language);
  const bool mdhd_v1 = !fitsU32(media_duration) || creation_ > UINT32_MAX;
  w.beginFull(fourcc("mdhd"), mdhd_v1 ? 1 : 0);
  if (mdhd_v1) w.u64(creation_).u64(creation_).u32(t.timescale).u64(static_cast<uint64_t>(media_duration));
  else w.u32(static_cast<uint32_t>(creation_)).u32(static_cast<uint32_t>(creation_)).u32(t.timescale).u32(static_cast<uint32_t>(media_duration));
  w.u16(packed.value_or(LANGUAGE_UND)).u16(0);
  w.end();
  if (!language.empty() && !mov() && (!packed || language.find_first_of("-_") != std::string::npos)) {
    w.beginFull(fourcc("elng"), 0);
    w.cstr(language);
    w.end();
  }

  std::string_view handler_name = "DataHandler";
  switch (t.kind) {
    case Kind::VIDEO: handler_name = "VideoHandler"; break;
    case Kind::AUDIO: handler_name = "SoundHandler"; break;
    case Kind::SUBTITLE: handler_name = "SubtitleHandler"; break;
    case Kind::CHAPTERS: handler_name = "Chapters"; break;
    case Kind::TIMECODE: handler_name = "TimeCodeHandler"; break;
  }
  w.beginFull(fourcc("hdlr"), 0);
  w.u32(mov() ? fourcc("mhlr") : 0).u32(t.handler).zeros(12);
  if (mov()) {
    w.u8(static_cast<uint8_t>(handler_name.size()));
    w.str(handler_name);
  } else {
    w.cstr(handler_name);
  }
  w.end();

  w.begin(fourcc("minf"));
  if (t.kind == Kind::VIDEO) {
    w.beginFull(fourcc("vmhd"), 0, 1);
    w.u16(0).u16(0).u16(0).u16(0);
    w.end();
  } else if (t.kind == Kind::AUDIO) {
    w.beginFull(fourcc("smhd"), 0);
    w.u16(0).u16(0);
    w.end();
  } else if (mov() && (t.kind == Kind::CHAPTERS || t.kind == Kind::TIMECODE || t.entry_type == fourcc("tx3g"))) {
    w.begin(fourcc("gmhd"));
    w.beginFull(fourcc("gmin"), 0);
    w.u16(0x40).u16(0x8000).u16(0x8000).u16(0x8000).u16(0).u16(0);
    w.end();
    if (t.kind == Kind::TIMECODE) {
      w.begin(fourcc("tmcd"));
      w.beginFull(fourcc("tcmi"), 0);
      w.u16(0).u16(0).u16(12).u16(0);
      w.u16(0xFFFF).u16(0xFFFF).u16(0xFFFF); // text color
      w.u16(0).u16(0).u16(0);                // background
      w.u8(0);                               // font name, a Pascal string
      w.end();
      w.end();
    } else {
      w.begin(fourcc("text"));
      for (const uint32_t v : {0x00010000u, 0u, 0u, 0u, 0x00010000u, 0u, 0u, 0u, 0x40000000u}) w.u32(v);
      w.end();
    }
    w.end();
  } else if (t.handler == fourcc("subt")) {
    w.beginFull(fourcc("sthd"), 0);
    w.end();
  } else {
    w.beginFull(fourcc("nmhd"), 0);
    w.end();
  }
  w.begin(fourcc("dinf"));
  w.beginFull(fourcc("dref"), 0);
  w.u32(1);
  w.beginFull(fourcc("url "), 0, 1);
  w.end();
  w.end();
  w.end();
  writeStbl(w, t, ctx);
  w.end(); // minf
  w.end(); // mdia

  writeTrackUdta(w, t);
  w.end(); // trak
}

auto BMFFMuxer::rollDistance(const MuxTrack& t) const -> int16_t {
  if (t.codec == OM_CODEC_AAC) return -1;
  if (t.codec == OM_CODEC_OPUS) {
    // Opus needs 80 ms of pre-roll to converge.
    const uint32_t frame = t.last_duration;
    if (!frame) return -4;
    return static_cast<int16_t>(-static_cast<int32_t>((3840 + frame - 1) / frame));
  }
  return 0;
}

void BMFFMuxer::writeRollGroup(BoxWriter& w, const MuxTrack& t, uint32_t count, bool fragment) {
  if (!fragment) {
    w.beginFull(fourcc("sgpd"), 1);
    w.u32(fourcc("roll")).u32(2).u32(1);
    w.i16(rollDistance(t));
    w.end();
  }
  w.beginFull(fourcc("sbgp"), 0);
  w.u32(fourcc("roll")).u32(1);
  w.u32(count).u32(1);
  w.end();
}

void BMFFMuxer::writeStbl(BoxWriter& w, MuxTrack& t, const MoovContext& ctx) {
  w.begin(fourcc("stbl"));

  const size_t descriptions = t.nal ? t.descriptions.size() : 1;
  w.beginFull(fourcc("stsd"), 0);
  w.u32(static_cast<uint32_t>(descriptions));
  for (size_t d = 0; d < descriptions; ++d) writeSampleEntry(w, t, d);
  w.end();

  static const std::vector<SampleRecord> NO_SAMPLES;
  static const std::vector<ChunkRecord> NO_CHUNKS;
  const std::vector<SampleRecord>& s = ctx.fragmented ? NO_SAMPLES : t.samples;
  const std::vector<ChunkRecord>& chunks = ctx.fragmented ? NO_CHUNKS : t.chunks;
  const bool expand = t.qt_pcm && t.pcm_frame_bytes;
  auto frames = [&](const SampleRecord& r) -> uint32_t { return expand ? r.size / t.pcm_frame_bytes : 1; };

  // stts
  {
    std::vector<std::pair<uint32_t, uint32_t>> runs;
    auto add = [&](uint32_t count, uint32_t dur) {
      if (count == 0) return;
      if (!runs.empty() && runs.back().second == dur) runs.back().first += count;
      else runs.emplace_back(count, dur);
    };
    for (const SampleRecord& r : s) {
      const uint32_t count = frames(r);
      if (!expand) {
        add(1, r.duration);
      } else if (count) {
        // Every PCM frame its own sample; the last of a packet takes whatever does not split evenly.
        const uint32_t dur = r.duration / count;
        add(count - 1, dur);
        add(1, r.duration - dur * (count - 1));
      }
    }
    w.beginFull(fourcc("stts"), 0);
    w.u32(static_cast<uint32_t>(runs.size()));
    for (const auto& [count, dur] : runs) w.u32(count).u32(dur);
    w.end();
  }

  // ctts and cslg
  if (!expand && !s.empty()) {
    int64_t min_cto = std::numeric_limits<int64_t>::max(), max_cto = std::numeric_limits<int64_t>::min();
    for (const SampleRecord& r : s) {
      min_cto = std::min(min_cto, r.cto - t.cts_shift);
      max_cto = std::max(max_cto, r.cto - t.cts_shift);
    }
    if (min_cto != 0 || max_cto != 0) {
      const bool negative = min_cto < 0;
      std::vector<std::pair<uint32_t, int64_t>> runs;
      for (const SampleRecord& r : s) {
        const int64_t c = r.cto - t.cts_shift;
        if (!runs.empty() && runs.back().second == c) ++runs.back().first;
        else runs.emplace_back(1, c);
      }
      w.beginFull(fourcc("ctts"), negative ? 1 : 0);
      w.u32(static_cast<uint32_t>(runs.size()));
      for (const auto& [count, c] : runs) w.u32(count).u32(static_cast<uint32_t>(static_cast<int32_t>(c)));
      w.end();
      if (negative) {
        int64_t start = std::numeric_limits<int64_t>::max(), end = std::numeric_limits<int64_t>::min();
        for (const SampleRecord& r : s) {
          const int64_t composition = r.dts - t.first_dts + r.cto - t.cts_shift;
          start = std::min(start, composition);
          end = std::max(end, composition + r.duration);
        }
        const bool wide = !fitsI32(start) || !fitsI32(end) || !fitsI32(min_cto) || !fitsI32(max_cto);
        w.beginFull(fourcc("cslg"), wide ? 1 : 0);
        for (const int64_t v : {std::max<int64_t>(0, -min_cto), min_cto, max_cto, start, end}) {
          if (wide) w.i64(v);
          else w.i32(static_cast<int32_t>(v));
        }
        w.end();
      }
    }
  }

  // stss
  if (!expand && !std::ranges::all_of(s, &SampleRecord::sync)) {
    w.beginFull(fourcc("stss"), 0);
    w.u32(static_cast<uint32_t>(std::ranges::count_if(s, &SampleRecord::sync)));
    for (size_t i = 0; i < s.size(); ++i) {
      if (s[i].sync) w.u32(static_cast<uint32_t>(i + 1));
    }
    w.end();
  }

  // sdtp
  if (!expand && std::ranges::any_of(s, [](const SampleRecord& r) { return r.sdtp != 0; })) {
    w.beginFull(fourcc("sdtp"), 0);
    for (const SampleRecord& r : s) w.u8(r.sdtp);
    w.end();
  }

  // stsc
  {
    struct Run {
      uint32_t first_chunk, samples, description;
    };
    std::vector<Run> runs;
    for (size_t i = 0; i < chunks.size(); ++i) {
      const ChunkRecord& c = chunks[i];
      uint32_t count = c.samples;
      if (expand) {
        count = 0;
        for (uint32_t k = 0; k < c.samples; ++k) count += frames(s[c.first_sample + k]);
      }
      if (!runs.empty() && runs.back().samples == count && runs.back().description == c.description) continue;
      runs.push_back({static_cast<uint32_t>(i + 1), count, c.description});
    }
    w.beginFull(fourcc("stsc"), 0);
    w.u32(static_cast<uint32_t>(runs.size()));
    for (const Run& r : runs) w.u32(r.first_chunk).u32(r.samples).u32(r.description);
    w.end();
  }

  // stsz
  w.beginFull(fourcc("stsz"), 0);
  if (expand) {
    uint64_t total = 0;
    for (const SampleRecord& r : s) total += frames(r);
    w.u32(t.pcm_frame_bytes).u32(static_cast<uint32_t>(total));
  } else if (!s.empty() && std::ranges::all_of(s, [&](const SampleRecord& r) { return r.size == s.front().size; })) {
    w.u32(s.front().size).u32(static_cast<uint32_t>(s.size()));
  } else {
    w.u32(0).u32(static_cast<uint32_t>(s.size()));
    for (const SampleRecord& r : s) w.u32(r.size);
  }
  w.end();

  // stco / co64
  w.beginFull(ctx.co64 ? fourcc("co64") : fourcc("stco"), 0);
  w.u32(static_cast<uint32_t>(chunks.size()));
  for (const ChunkRecord& c : chunks) {
    const uint64_t at = static_cast<uint64_t>(ctx.payload_base) + c.offset;
    if (ctx.co64) w.u64(at);
    else w.u32(static_cast<uint32_t>(at));
  }
  w.end();

  if (rollDistance(t) != 0) {
    if (ctx.fragmented) {
      // The description lives here; fragments point their samples at it.
      w.beginFull(fourcc("sgpd"), 1);
      w.u32(fourcc("roll")).u32(2).u32(1);
      w.i16(rollDistance(t));
      w.end();
    } else if (!s.empty()) {
      writeRollGroup(w, t, static_cast<uint32_t>(s.size()), false);
    }
  }

  if (t.isProtected() && !s.empty()) writeSampleEncryption(w, t, s, ctx.moov_offset, false);
  w.end();
}

// senc, saiz and saio for the given samples, and the seig groups for those whose key is not the
// track's default. saio counts from the moof (fragments) or the start of the file (moov); the
// writer holds that box from its first byte, so positions in it are offsets from there.
void BMFFMuxer::writeSampleEncryption(BoxWriter& w, const MuxTrack& t, std::span<const SampleRecord> records,
                                      int64_t saio_base, bool fragment) {
  const bool subs = t.any_subsamples;
  std::vector<uint8_t> sizes;
  sizes.reserve(records.size());

  const size_t senc_at = w.size();
  w.beginFull(fourcc("senc"), 0, subs ? 0x2 : 0);
  w.u32(static_cast<uint32_t>(records.size()));
  for (const SampleRecord& r : records) {
    size_t n = 0;
    if (r.crypto >= 0) {
      const CryptoRecord& c = t.crypto[static_cast<size_t>(r.crypto)];
      w.bytes(std::span<const uint8_t>(c.iv, c.iv_size));
      n += c.iv_size;
      if (subs) {
        w.u16(static_cast<uint16_t>(c.sub_count));
        for (uint32_t k = 0; k < c.sub_count; ++k) {
          const SubsampleEntry& e = t.subsamples[c.sub_first + k];
          w.u16(static_cast<uint16_t>(e.clear_bytes)).u32(e.protected_bytes);
        }
        n += 2 + 6u * c.sub_count;
      }
    } else if (subs) {
      w.u16(0);
      n += 2;
    }
    sizes.push_back(static_cast<uint8_t>(std::min<size_t>(n, 255)));
  }
  w.end();
  const int64_t aux_at = saio_base + static_cast<int64_t>(senc_at) + 16; // past senc's header and count

  const bool same = std::ranges::all_of(sizes, [&](uint8_t v) { return v == sizes.front(); });
  w.beginFull(fourcc("saiz"), 0);
  w.u8(same && !sizes.empty() ? sizes.front() : 0);
  w.u32(static_cast<uint32_t>(sizes.size()));
  if (!same) w.bytes(sizes);
  w.end();

  const bool wide = !fitsU32(aux_at);
  w.beginFull(fourcc("saio"), wide ? 1 : 0);
  w.u32(1);
  if (wide) w.u64(static_cast<uint64_t>(aux_at));
  else w.u32(static_cast<uint32_t>(aux_at));
  w.end();

  // Keys other than the default (keys[0]) and samples left in the clear are told by seig groups.
  std::vector<CencKey> groups(t.keys.begin() + 1, t.keys.end());
  const bool clear_samples = std::ranges::any_of(records, [](const SampleRecord& r) { return r.crypto < 0; });
  size_t clear_group = 0;
  if (clear_samples) {
    const auto it = std::ranges::find(groups, CencKey {});
    if (it == groups.end()) {
      groups.push_back(CencKey {});
      clear_group = groups.size();
    } else {
      clear_group = static_cast<size_t>(it - groups.begin()) + 1;
    }
  }
  if (groups.empty()) return;

  auto seig = [](const CencKey& k) {
    std::vector<uint8_t> e;
    e.push_back(0);
    e.push_back(static_cast<uint8_t>(k.crypt << 4 | k.skip));
    e.push_back(k.is_protected ? 1 : 0);
    e.push_back(k.iv_size);
    e.insert(e.end(), k.kid, k.kid + 16);
    if (k.is_protected && k.iv_size == 0) {
      e.push_back(16);
      e.insert(e.end(), k.constant_iv, k.constant_iv + 16);
    }
    return e;
  };
  std::vector<std::vector<uint8_t>> entries;
  for (const CencKey& k : groups) entries.push_back(seig(k));
  const bool same_length = std::ranges::all_of(entries, [&](auto& e) { return e.size() == entries.front().size(); });
  w.beginFull(fourcc("sgpd"), 1);
  w.u32(fourcc("seig")).u32(same_length ? static_cast<uint32_t>(entries.front().size()) : 0);
  w.u32(static_cast<uint32_t>(entries.size()));
  for (const auto& e : entries) {
    if (!same_length) w.u32(static_cast<uint32_t>(e.size()));
    w.bytes(e);
  }
  w.end();

  std::vector<std::pair<uint32_t, uint32_t>> runs;
  for (const SampleRecord& r : records) {
    const size_t group = r.crypto >= 0 ? t.crypto[static_cast<size_t>(r.crypto)].key : clear_group;
    const uint32_t index = group == 0 ? 0 : (fragment ? 0x10000u : 0u) + static_cast<uint32_t>(group);
    if (!runs.empty() && runs.back().second == index) ++runs.back().first;
    else runs.emplace_back(1, index);
  }
  w.beginFull(fourcc("sbgp"), 0);
  w.u32(fourcc("seig")).u32(static_cast<uint32_t>(runs.size()));
  for (const auto& [count, index] : runs) w.u32(count).u32(index);
  w.end();
}

void BMFFMuxer::writeProtection(BoxWriter& w, const MuxTrack& t) {
  const CencKey& key = t.keys.front();
  uint32_t scheme = fourcc("cenc");
  switch (t.scheme) {
    case OM_ENCRYPTION_CBC1: scheme = fourcc("cbc1"); break;
    case OM_ENCRYPTION_CENS: scheme = fourcc("cens"); break;
    case OM_ENCRYPTION_CBCS: scheme = fourcc("cbcs"); break;
    default: break;
  }
  w.begin(fourcc("sinf"));
  w.begin(fourcc("frma"));
  w.u32(t.entry_type);
  w.end();
  w.beginFull(fourcc("schm"), 0);
  w.u32(scheme).u32(0x00010000);
  w.end();
  w.begin(fourcc("schi"));
  const bool pattern = key.crypt || key.skip;
  w.beginFull(fourcc("tenc"), pattern ? 1 : 0);
  w.u8(0);
  w.u8(pattern ? static_cast<uint8_t>(key.crypt << 4 | key.skip) : 0);
  w.u8(1);
  w.u8(key.iv_size);
  w.bytes(key.kid);
  if (key.iv_size == 0) {
    w.u8(16);
    w.bytes(key.constant_iv);
  }
  w.end();
  w.end();
  w.end();
}

void BMFFMuxer::writeSampleEntry(BoxWriter& w, MuxTrack& t, size_t description) {
  const bool protect = t.isProtected();
  uint32_t type = t.entry_type;
  if (protect) type = t.kind == Kind::VIDEO ? fourcc("encv") : t.kind == Kind::AUDIO ? fourcc("enca") : fourcc("enct");
  w.begin(type);
  w.zeros(6).u16(1); // reserved, data_reference_index

  switch (t.kind) {
    case Kind::VIDEO: writeVisualEntry(w, t, description); break;
    case Kind::AUDIO: writeAudioEntry(w, t); break;
    case Kind::TIMECODE:
      w.u32(0).u32(t.tmcd_flags).u32(t.timescale).u32(t.tmcd_frame_duration).u8(t.tmcd_fps).u8(0);
      break;
    case Kind::CHAPTERS:
      // QuickTime text sample description: flags, justification, colors, box, font.
      w.u32(0).u32(0);
      w.u16(0).u16(0).u16(0);
      w.u64(0).u64(0);
      w.u16(0).u16(0).u8(0).u16(0);
      w.u16(0).u16(0).u16(0);
      w.u8(0);
      break;
    case Kind::SUBTITLE:
      if (t.entry_type == fourcc("tx3g")) {
        if (t.codec == OM_CODEC_MOV_TEXT && t.info.extradata.size() >= 30) {
          w.bytes(t.info.extradata);
        } else {
          w.u32(0);                                             // display flags
          w.u8(1).u8(0xFF);                                     // centered, at the bottom
          w.u32(0);                                             // background
          w.u16(0).u16(0).u16(0).u16(0);                        // text box
          w.u16(0).u16(0).u16(1).u8(0).u8(18).u32(0xFFFFFFFF); // default style
          w.begin(fourcc("ftab"));
          w.u16(1).u16(1);
          constexpr std::string_view FONT = "Sans-Serif";
          w.u8(static_cast<uint8_t>(FONT.size()));
          w.str(FONT);
          w.end();
        }
      } else if (t.entry_type == fourcc("wvtt")) {
        w.begin(fourcc("vttC"));
        if (!t.info.extradata.empty()) w.bytes(t.info.extradata);
        else w.str("WEBVTT");
        w.end();
      } else if (t.entry_type == fourcc("stpp")) {
        w.cstr("http://www.w3.org/ns/ttml").cstr("").cstr("");
      }
      break;
  }
  if (protect) writeProtection(w, t);
  w.end();
}

void BMFFMuxer::writeVisualEntry(BoxWriter& w, MuxTrack& t, size_t description) {
  auto& v = t.info.format.video;

  // The configuration records first: building them fills in what the header carries.
  std::optional<std::vector<uint8_t>> config;
  uint32_t config_type = 0;
  if (t.nal) {
    const ParameterSets& sets = t.descriptions[description];
    if (const auto geometry = describeSps(*t.nal, sets)) {
      if (!v.width || !v.height) {
        v.width = geometry->width;
        v.height = geometry->height;
      }
      if (t.info.format.profile == OM_PROFILE_NONE) t.info.format.profile = geometry->profile;
      if (!t.info.format.level) t.info.format.level = geometry->level;
    }
    const bool complete = !options_.in_band_parameter_sets;
    switch (*t.nal) {
      case NalCodec::AVC: config = buildAvcC(sets); config_type = fourcc("avcC"); break;
      case NalCodec::HEVC: config = buildHvcC(sets, complete); config_type = fourcc("hvcC"); break;
      case NalCodec::VVC: config = buildVvcC(sets, complete); config_type = fourcc("vvcC"); break;
    }
  } else {
    switch (t.codec) {
      case OM_CODEC_AV1:
        config = buildAv1C(t.info.extradata, t.first_sync_sample, &t.info);
        config_type = fourcc("av1C");
        break;
      case OM_CODEC_VP8:
      case OM_CODEC_VP9:
        config = buildVpcC(t.info, t.info.extradata, t.first_sync_sample);
        config_type = fourcc("vpcC");
        break;
      case OM_CODEC_EVC:
        config = t.info.extradata;
        config_type = fourcc("evcC");
        break;
      case OM_CODEC_H263: {
        BoxWriter d;
        d.u32(0).u8(0).u8(static_cast<uint8_t>(t.info.format.level ? t.info.format.level : 10)).u8(0);
        config = d.take();
        config_type = fourcc("d263");
        break;
      }
      default:
        if (t.entry_type == fourcc("mp4v")) {
          uint8_t oti = OTI_MPEG4_VISUAL;
          if (t.codec == OM_CODEC_H262) oti = OTI_MPEG2_VISUAL_MAIN;
          else if (t.codec == OM_CODEC_JPEG) oti = OTI_JPEG;
          else if (t.codec == OM_CODEC_PNG) oti = OTI_PNG;
          std::vector<uint8_t> dsi = t.info.extradata;
          if (dsi.empty() && (t.codec == OM_CODEC_MPEG4 || t.codec == OM_CODEC_H262)) dsi = mpegVideoConfig(t.codec, t.first_sync_sample);
          const uint32_t avg = t.media_duration > 0
                                   ? static_cast<uint32_t>(std::min<uint64_t>(t.total_bytes * 8 * t.timescale / static_cast<uint64_t>(t.media_duration), UINT32_MAX))
                                   : t.info.bitrate;
          config = buildEsds(static_cast<uint16_t>(t.id), oti, STREAM_TYPE_VISUAL, dsi, t.max_sample_size, avg, avg);
          config_type = fourcc("esds");
        }
        break;
    }
  }
  if (config_type && !config) {
    log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "MP4 muxer: track {}: nothing to build its decoder configuration from", t.index);
  }

  const bool qt_quality = mov() && (t.codec == OM_CODEC_PRORES || t.codec == OM_CODEC_VC3 || t.codec == OM_CODEC_JPEG);
  w.u16(0).u16(0);
  w.u32(mov() ? fourcc("appl") : 0);
  w.u32(qt_quality ? 0x200 : 0).u32(qt_quality ? 0x200 : 0); // temporal, spatial quality
  w.u16(static_cast<uint16_t>(v.width)).u16(static_cast<uint16_t>(v.height));
  w.u32(0x00480000).u32(0x00480000).u32(0).u16(1);
  std::string_view name;
  switch (t.codec) {
    case OM_CODEC_H264: name = "AVC Coding"; break;
    case OM_CODEC_HEVC: name = "HEVC Coding"; break;
    case OM_CODEC_AV1: name = "AOM Coding"; break;
    case OM_CODEC_PRORES: name = "Apple ProRes"; break;
    default: break;
  }
  uint8_t compressor[32] = {};
  compressor[0] = static_cast<uint8_t>(std::min<size_t>(name.size(), 31));
  std::memcpy(compressor + 1, name.data(), compressor[0]);
  w.bytes(compressor);
  const bool alpha = t.entry_type == fourcc("ap4h") || t.entry_type == fourcc("ap4x") || t.codec == OM_CODEC_PNG;
  w.u16(alpha ? 0x20 : 0x18).i16(-1);

  if (config) w.box(config_type, *config);

  // Dolby Vision's configuration follows the base layer's.
  if (const auto dv = t.info.metadata.getBinary(DOLBY_VISION_CONFIG); dv && dv->size() >= 4) {
    const int32_t profile = (*dv)[2] >> 1;
    const uint32_t box = profile <= 7 ? fourcc("dvcC") : profile <= 10 ? fourcc("dvvC") : fourcc("dvwC");
    w.box(box, *dv);
  }
  writeVisualExtras(w, t);
}

void BMFFMuxer::writeVisualExtras(BoxWriter& w, MuxTrack& t) {
  const auto& v = t.info.format.video;

  if (v.field_order != OM_FIELD_UNKNOWN && (mov() || v.field_order != OM_FIELD_PROGRESSIVE)) {
    w.begin(fourcc("fiel"));
    switch (v.field_order) {
      case OM_FIELD_TT: w.u8(2).u8(1); break;
      case OM_FIELD_BB: w.u8(2).u8(6); break;
      case OM_FIELD_BT: w.u8(2).u8(9); break;
      case OM_FIELD_TB: w.u8(2).u8(14); break;
      default: w.u8(1).u8(0); break;
    }
    w.end();
  }

  const uint32_t primaries = color_codes::codeFromPrimaries(v.color_primaries);
  const uint32_t transfer = color_codes::codeFromTransfer(v.transfer_char);
  const uint32_t matrix = color_codes::matrixFromColorSpace(v.color_space);
  const bool full = v.color_range == OM_COLOR_RANGE_FULL;
  const auto known = [](uint32_t code) { return code != 2 && code != 0; };
  if ((known(primaries) || known(transfer) || known(matrix) || full) && t.codec != OM_CODEC_PNG) {
    const bool nclc = mov() && !full;
    w.begin(fourcc("colr"));
    w.u32(nclc ? fourcc("nclc") : fourcc("nclx"));
    w.u16(static_cast<uint16_t>(primaries ? primaries : 2)).u16(static_cast<uint16_t>(transfer ? transfer : 2));
    w.u16(static_cast<uint16_t>(matrix));
    if (!nclc) w.u8(full ? 0x80 : 0);
    w.end();
  }
  if (const auto icc = t.info.metadata.getBinary(ICC_PROFILE); icc && !icc->empty()) {
    w.begin(fourcc("colr"));
    w.u32(fourcc("prof"));
    w.bytes(*icc);
    w.end();
  }

  const Rational sar = v.sample_aspect_ratio;
  if (sar.num > 0 && sar.den > 0 && (sar.num != sar.den || mov())) {
    w.begin(fourcc("pasp"));
    w.u32(static_cast<uint32_t>(sar.num)).u32(static_cast<uint32_t>(sar.den));
    w.end();
  }

  if (!v.crop.empty() && v.crop.left + v.crop.right < v.width && v.crop.top + v.crop.bottom < v.height) {
    w.begin(fourcc("clap"));
    w.u32(v.width - v.crop.left - v.crop.right).u32(1);
    w.u32(v.height - v.crop.top - v.crop.bottom).u32(1);
    w.i32(static_cast<int32_t>(v.crop.left) - static_cast<int32_t>(v.crop.right)).u32(2);
    w.i32(static_cast<int32_t>(v.crop.top) - static_cast<int32_t>(v.crop.bottom)).u32(2);
    w.end();
  }

  if (v.mastering_display.has_value) {
    const auto& md = v.mastering_display;
    w.begin(fourcc("mdcv"));
    for (int i = 0; i < 3; ++i) w.u16(md.display_primaries[i][0]).u16(md.display_primaries[i][1]);
    w.u16(md.white_point[0]).u16(md.white_point[1]);
    w.u32(md.max_display_mastering_luminance).u32(md.min_display_mastering_luminance);
    w.end();
  }
  if (v.content_light_level.has_value) {
    w.begin(fourcc("clli"));
    w.u16(v.content_light_level.max_content_light_level).u16(v.content_light_level.max_pic_average_light_level);
    w.end();
  }

  // Bit rates: the largest over any one second, and the average.
  if (!t.samples.empty() && t.media_duration > 0 && !mov()) {
    uint64_t max_rate = 0, window = 0;
    size_t head = 0;
    for (size_t i = 0; i < t.samples.size(); ++i) {
      window += t.samples[i].size;
      while (t.samples[i].dts - t.samples[head].dts >= static_cast<int64_t>(t.timescale)) window -= t.samples[head++].size;
      max_rate = std::max(max_rate, window * 8);
    }
    const uint64_t avg = t.total_bytes * 8 * t.timescale / static_cast<uint64_t>(t.media_duration);
    w.begin(fourcc("btrt"));
    w.u32(t.max_sample_size).u32(static_cast<uint32_t>(std::min<uint64_t>(std::max(max_rate, avg), UINT32_MAX)));
    w.u32(static_cast<uint32_t>(std::min<uint64_t>(avg, UINT32_MAX)));
    w.end();
  }
}

void BMFFMuxer::writeAudioEntry(BoxWriter& w, MuxTrack& t) {
  auto& a = t.info.format.audio;

  // The configuration first: building it may fill in what the header carries.
  std::optional<std::vector<uint8_t>> config;
  uint32_t config_type = 0;
  const uint32_t avg_bitrate = t.media_duration > 0
                                   ? static_cast<uint32_t>(std::min<uint64_t>(t.total_bytes * 8 * t.timescale / static_cast<uint64_t>(t.media_duration), UINT32_MAX))
                                   : t.info.bitrate;
  switch (t.codec) {
    case OM_CODEC_AAC: {
      std::vector<uint8_t> asc = !t.info.extradata.empty() ? t.info.extradata : t.derived_config;
      if (asc.empty()) asc = synthesizeAudioSpecificConfig(t.info);
      config = buildEsds(static_cast<uint16_t>(t.id), OTI_AAC, STREAM_TYPE_AUDIO, asc, t.max_sample_size, avg_bitrate, avg_bitrate);
      config_type = fourcc("esds");
      break;
    }
    case OM_CODEC_MP3:
    case OM_CODEC_MP2: {
      const uint8_t oti = a.sample_rate && a.sample_rate < 32000 ? OTI_MPEG2_AUDIO : OTI_MPEG1_AUDIO;
      config = buildEsds(static_cast<uint16_t>(t.id), oti, STREAM_TYPE_AUDIO, {}, t.max_sample_size, avg_bitrate, avg_bitrate);
      config_type = fourcc("esds");
      break;
    }
    case OM_CODEC_VORBIS:
      config = buildEsds(static_cast<uint16_t>(t.id), OTI_VORBIS, STREAM_TYPE_AUDIO, t.info.extradata, t.max_sample_size, avg_bitrate, avg_bitrate);
      config_type = fourcc("esds");
      break;
    case OM_CODEC_OPUS:
      config = buildDops(t.info.extradata, a.channels, t.info.metadata.getInt32(ENCODER_DELAY, 0));
      config_type = fourcc("dOps");
      break;
    case OM_CODEC_FLAC:
      config = buildDfla(t.info.extradata, t.first_sync_sample, &t.info);
      config_type = fourcc("dfLa");
      break;
    case OM_CODEC_ALAC:
      config = buildAlacConfig(t.info.extradata, &t.info);
      config_type = fourcc("alac");
      break;
    case OM_CODEC_AC3:
      config = buildDac3(t.first_sync_sample, &t.info);
      config_type = fourcc("dac3");
      break;
    case OM_CODEC_EAC3:
      config = buildDec3(t.first_sync_sample, &t.info);
      config_type = fourcc("dec3");
      break;
    case OM_CODEC_AC4:
      config = t.info.extradata;
      config_type = fourcc("dac4");
      break;
    case OM_CODEC_TRUEHD:
      config = buildDmlp(t.first_sync_sample, &t.info);
      config_type = fourcc("dmlp");
      break;
    case OM_CODEC_DTS:
      config = buildDdts(t.first_sync_sample, t.info, &t.info);
      config_type = fourcc("ddts");
      break;
    default:
      if (!t.qt_pcm && t.pcm_frame_bytes) {
        BoxWriter p;
        const bool little = t.codec == OM_CODEC_PCM_S16LE || t.codec == OM_CODEC_PCM_S24LE || t.codec == OM_CODEC_PCM_S32LE ||
                            t.codec == OM_CODEC_PCM_F32LE || t.codec == OM_CODEC_PCM_F64LE;
        p.u32(0).u8(little ? 1 : 0).u8(static_cast<uint8_t>(a.bit_depth));
        config = p.take();
        config_type = fourcc("pcmC");
      }
      break;
  }
  if (config_type && !config) {
    log(OM_CATEGORY_MUXER, OM_LEVEL_ERROR, "MP4 muxer: track {}: nothing to build its decoder configuration from", t.index);
  }

  const uint32_t channels = std::max<uint32_t>(a.channels, 1);
  const uint32_t rate = t.codec == OM_CODEC_OPUS ? 48000 : a.sample_rate;
  uint32_t bits = 16;
  if (t.pcm_frame_bytes || t.codec == OM_CODEC_ALAC || t.codec == OM_CODEC_FLAC) bits = a.bit_depth ? a.bit_depth : 16;

  if (t.qt_pcm) {
    const uint32_t bytes = bits / 8;
    if (rate > 65535 || channels > 2) {
      // Version 2 sound description: any rate, any channel count.
      const bool is_float = t.codec == OM_CODEC_PCM_F32LE || t.codec == OM_CODEC_PCM_F64LE;
      const bool big = t.codec == OM_CODEC_PCM_S16BE || t.codec == OM_CODEC_PCM_S24BE || t.codec == OM_CODEC_PCM_S32BE;
      uint32_t flags = 0x8; // packed
      if (is_float) flags |= 0x1;
      if (big) flags |= 0x2;
      if (!is_float && t.codec != OM_CODEC_PCM_U8) flags |= 0x4;
      w.u16(2).u16(0).u32(0);
      w.u16(3).u16(16).u16(0xFFFE).u16(0).u32(0x00010000);
      w.u32(72);
      w.u64(std::bit_cast<uint64_t>(static_cast<double>(rate)));
      w.u32(channels).u32(0x7F000000).u32(bits);
      w.u32(flags).u32(t.pcm_frame_bytes).u32(1);
    } else {
      w.u16(1).u16(0).u32(0);
      w.u16(static_cast<uint16_t>(channels)).u16(static_cast<uint16_t>(bits)).u16(0).u16(0).u32(rate << 16);
      w.u32(1).u32(bytes).u32(t.pcm_frame_bytes).u32(bytes);
    }
    // Little-endian samples under a big-endian fourcc are told by `enda`.
    if (t.codec == OM_CODEC_PCM_S24LE || t.codec == OM_CODEC_PCM_S32LE || t.codec == OM_CODEC_PCM_F32LE ||
        t.codec == OM_CODEC_PCM_F64LE) {
      w.begin(fourcc("wave"));
      w.begin(fourcc("frma"));
      w.u32(t.entry_type);
      w.end();
      w.begin(fourcc("enda"));
      w.u16(1);
      w.end();
      w.u32(8).u32(0);
      w.end();
    }
    return;
  }

  // ISO audio sample entry, version 0. A rate past 16 bits reads 0 and goes in `srat`.
  w.u16(0).u16(0).u32(0);
  w.u16(static_cast<uint16_t>(std::min<uint32_t>(channels, UINT16_MAX)));
  w.u16(t.codec == OM_CODEC_OPUS ? 16 : static_cast<uint16_t>(bits));
  w.u16(0).u16(0);
  w.u32(rate <= 65535 ? rate << 16 : 0);
  if (config) w.box(config_type, *config);
  if (rate > 65535 && t.codec != OM_CODEC_FLAC && t.codec != OM_CODEC_ALAC) {
    w.beginFull(fourcc("srat"), 0);
    w.u32(rate);
    w.end();
  }
  if (!t.samples.empty() && t.media_duration > 0 && !mov()) {
    w.begin(fourcc("btrt"));
    w.u32(t.max_sample_size).u32(avg_bitrate).u32(avg_bitrate);
    w.end();
  }
}

// ---- Metadata --------------------------------------------------------------------------------

void BMFFMuxer::writeIlst(BoxWriter& w) {
  auto data = [&](uint32_t type, auto&& body) {
    w.begin(fourcc("data"));
    w.u32(type).u32(0);
    body();
    w.end();
  };
  auto text = [&](uint32_t atom, std::string_view value) {
    if (value.empty()) return;
    w.begin(atom);
    data(1, [&] { w.str(value); });
    w.end();
  };
  auto freeform = [&](std::string_view name, std::string_view value) {
    w.begin(fourcc("----"));
    w.beginFull(fourcc("mean"), 0);
    w.str("com.apple.iTunes");
    w.end();
    w.beginFull(fourcc("name"), 0);
    w.str(name);
    w.end();
    data(1, [&] { w.str(value); });
    w.end();
  };

  static constexpr std::pair<Key, uint32_t> TEXT[] = {
      {TITLE, fourcc("\xA9nam")},          {ARTIST, fourcc("\xA9" "ART")},     {ALBUM_ARTIST, fourcc("aART")},
      {ALBUM, fourcc("\xA9" "alb")},       {DATE, fourcc("\xA9" "day")},       {GENRE, fourcc("\xA9gen")},
      {COMMENT, fourcc("\xA9" "cmt")},     {COMPOSER, fourcc("\xA9wrt")},      {COPYRIGHT, fourcc("cprt")},
      {LYRICS, fourcc("\xA9lyr")},         {DESCRIPTION, fourcc("desc")},      {GROUPING, fourcc("\xA9grp")},
      {PUBLISHER, fourcc("\xA9pub")},      {SORT_TITLE, fourcc("sonm")},       {SORT_ARTIST, fourcc("soar")},
      {SORT_ALBUM, fourcc("soal")},        {SORT_ALBUM_ARTIST, fourcc("soaa")},
  };
  for (const auto& [key, atom] : TEXT) text(atom, metadata_.getString(key));
  {
    const std::string encoder = metadata_.getString(ENCODER);
    text(fourcc("\xA9too"), encoder.empty() ? std::string_view("OpenMedia") : std::string_view(encoder));
  }

  const int32_t track = metadata_.getInt32(TRACK_NUMBER, 0), track_total = metadata_.getInt32(TRACK_TOTAL, 0);
  if (track > 0 || track_total > 0) {
    w.begin(fourcc("trkn"));
    data(0, [&] { w.u16(0).u16(static_cast<uint16_t>(track)).u16(static_cast<uint16_t>(track_total)).u16(0); });
    w.end();
  }
  const int32_t disc = metadata_.getInt32(DISC_NUMBER, 0), disc_total = metadata_.getInt32(DISC_TOTAL, 0);
  if (disc > 0 || disc_total > 0) {
    w.begin(fourcc("disk"));
    data(0, [&] { w.u16(0).u16(static_cast<uint16_t>(disc)).u16(static_cast<uint16_t>(disc_total)); });
    w.end();
  }
  if (const int32_t bpm = metadata_.getInt32(BPM, 0); bpm > 0) {
    w.begin(fourcc("tmpo"));
    data(21, [&] { w.u16(static_cast<uint16_t>(std::min(bpm, 65535))); });
    w.end();
  }
  if (metadata_.contains(COMPILATION)) {
    w.begin(fourcc("cpil"));
    data(21, [&] { w.u8(metadata_.getBool(COMPILATION) ? 1 : 0); });
    w.end();
  }

  // Cover art: the metadata's, then the cover tracks'.
  std::vector<std::span<const uint8_t>> covers;
  if (const auto art = metadata_.getBinary(COVER_ART); art && !art->empty()) covers.push_back(*art);
  for (size_t i = 0; i < covers_.size(); ++i) {
    if (!cover_images_[i].empty()) covers.push_back(cover_images_[i]);
    else if (const auto art = covers_[i].metadata.getBinary(COVER_ART); art && !art->empty()) covers.push_back(*art);
    else if (!covers_[i].extradata.empty()) covers.push_back(covers_[i].extradata);
  }
  if (!covers.empty()) {
    w.begin(fourcc("covr"));
    for (const auto& image : covers) data(coverType(image), [&] { w.bytes(image); });
    w.end();
  }

  // Loudness and gapless, under the names iTunes and foobar2000 use.
  static constexpr std::pair<Key, std::string_view> FREEFORM[] = {
      {REPLAYGAIN_TRACK_GAIN, "replaygain_track_gain"},
      {REPLAYGAIN_TRACK_PEAK, "replaygain_track_peak"},
      {REPLAYGAIN_ALBUM_GAIN, "replaygain_album_gain"},
      {REPLAYGAIN_ALBUM_PEAK, "replaygain_album_peak"},
      {R128_TRACK_GAIN, "R128_TRACK_GAIN"},
      {R128_ALBUM_GAIN, "R128_ALBUM_GAIN"},
  };
  for (const auto& [key, name] : FREEFORM) {
    if (const Value* v = metadata_.get(key)) freeform(name, v->toString());
  }
  if (const std::string smpb = metadata_.getString(ITUNSMPB); !smpb.empty()) {
    freeform("iTunSMPB", smpb);
  } else if (!options_.fragmented) {
    // iTunes reads gapless AAC from iTunSMPB rather than from the edit list.
    for (auto& t : tracks_) {
      if (t->kind != Kind::AUDIO) continue;
      const uint32_t rate = t->info.format.audio.sample_rate;
      // What the edit list skips and trims, in samples: priming stated as ENCODER_DELAY or
      // stamped before zero by the demuxer alike.
      const EditPlan plan = editPlan(*t);
      const int64_t delay_ticks = std::max<int64_t>(plan.media_time, 0);
      const int64_t shown_ticks = rescale(plan.duration_movie, t->timescale, movie_timescale_);
      const int64_t padding_ticks = std::max<int64_t>(t->media_duration - delay_ticks - shown_ticks, 0);
      if (t->codec == OM_CODEC_AAC && plan.write && (delay_ticks > 0 || padding_ticks > 0) && rate) {
        const int64_t delay = rescale(delay_ticks, rate, t->timescale);
        const int64_t padding = rescale(padding_ticks, rate, t->timescale);
        const int64_t total = rescale(t->media_duration, rate, t->timescale) - delay - padding;
        std::string value = std::format(" 00000000 {:08X} {:08X} {:016X}", static_cast<uint32_t>(delay),
                                        static_cast<uint32_t>(padding), static_cast<uint64_t>(std::max<int64_t>(total, 0)));
        for (int i = 0; i < 8; ++i) value += " 00000000";
        freeform("iTunSMPB", value);
      }
      break;
    }
  }

  // Any other text the caller set goes in under its own name.
  static constexpr Key HANDLED[] = {
      TITLE, ARTIST, ALBUM_ARTIST, ALBUM, DATE, GENRE, COMMENT, COMPOSER, ENCODER, COPYRIGHT, LYRICS,
      DESCRIPTION, GROUPING, PUBLISHER, LANGUAGE, CREATION_TIME, TRACK_NUMBER, TRACK_TOTAL, DISC_NUMBER,
      DISC_TOTAL, BPM, COMPILATION, SORT_TITLE, SORT_ARTIST, SORT_ALBUM, SORT_ALBUM_ARTIST,
      REPLAYGAIN_TRACK_GAIN, REPLAYGAIN_TRACK_PEAK, REPLAYGAIN_ALBUM_GAIN, REPLAYGAIN_ALBUM_PEAK,
      R128_TRACK_GAIN, R128_ALBUM_GAIN, ITUNSMPB, ENCODER_DELAY, ENCODER_PADDING, ROTATION, TIMECODE,
      COVER_ART, COVER_ART_MIME, ICC_PROFILE, EXIF, XMP, FILENAME, MIMETYPE, FONT_NAME,
  };
  for (auto it = metadata_.begin(); it != metadata_.end(); ++it) {
    const Key& key = it.key();
    const Value& value = it.value();
    if (!value.isString() || value.getStringRef().empty()) continue;
    if (key.view().find('.') != std::string_view::npos) continue;
    if (std::ranges::find(HANDLED, key) != std::end(HANDLED)) continue;
    freeform(key.view(), value.getStringRef());
  }
}

void BMFFMuxer::writeUdta(BoxWriter& w) {
  w.begin(fourcc("udta"));

  if (!chapters_.empty() && brand_ != Brand::THREEGP) {
    // Nero chapters, for the players that do not read the chapter track.
    w.beginFull(fourcc("chpl"), 1);
    w.u32(0);
    const size_t count = std::min<size_t>(chapters_.size(), 255);
    w.u8(static_cast<uint8_t>(count));
    for (size_t i = 0; i < count; ++i) {
      w.u64(static_cast<uint64_t>(std::max<int64_t>(chapters_[i].start_us, 0) * 10));
      std::string_view title = std::string_view(chapters_[i].title).substr(0, 255);
      // Never cut a UTF-8 sequence in two.
      if (chapters_[i].title.size() > 255) {
        while (!title.empty() && (static_cast<uint8_t>(chapters_[i].title[title.size()]) & 0xC0) == 0x80) title.remove_suffix(1);
      }
      w.u8(static_cast<uint8_t>(title.size()));
      w.str(title);
    }
    w.end();
  }

  if (brand_ == Brand::THREEGP) {
    // 3GPP asset information.
    const uint16_t lang = iso639(metadata_.getString(LANGUAGE)).value_or(LANGUAGE_UND);
    auto asset = [&](uint32_t type, const Key& key) {
      const std::string v = metadata_.getString(key);
      if (v.empty()) return;
      w.beginFull(type, 0);
      w.u16(lang).cstr(v);
      w.end();
    };
    asset(fourcc("titl"), TITLE);
    asset(fourcc("perf"), ARTIST);
    asset(fourcc("auth"), COMPOSER);
    asset(fourcc("gnre"), GENRE);
    asset(fourcc("dscp"), DESCRIPTION);
    asset(fourcc("cprt"), COPYRIGHT);
    if (const std::string album = metadata_.getString(ALBUM); !album.empty()) {
      w.beginFull(fourcc("albm"), 0);
      w.u16(lang).cstr(album);
      if (const int32_t n = metadata_.getInt32(TRACK_NUMBER, 0); n > 0 && n < 256) w.u8(static_cast<uint8_t>(n));
      w.end();
    }
    if (const std::string date = metadata_.getString(DATE); date.size() >= 4) {
      w.beginFull(fourcc("yrrc"), 0);
      w.u16(static_cast<uint16_t>(std::atoi(date.substr(0, 4).c_str())));
      w.end();
    }
  } else {
    w.beginFull(fourcc("meta"), 0);
    w.beginFull(fourcc("hdlr"), 0);
    w.u32(0).u32(fourcc("mdir")).u32(fourcc("appl")).u32(0).u32(0).u8(0);
    w.end();
    w.begin(fourcc("ilst"));
    writeIlst(w);
    w.end();
    w.end();
  }

  if (mov()) {
    if (const Value* xmp = metadata_.get(XMP)) {
      w.begin(fourcc("XMP_"));
      if (const auto bin = xmp->getBinary()) w.bytes(*bin);
      else w.str(xmp->toString());
      w.end();
    }
  }
  w.end();
}

void BMFFMuxer::writeTrackUdta(BoxWriter& w, const MuxTrack& t) {
  const std::string title = t.info.metadata.getString(TITLE);
  struct Role {
    OMDisposition flag;
    std::string_view value;
  };
  static constexpr Role ROLES[] = {
      {OM_DISPOSITION_COMMENT, "commentary"},       {OM_DISPOSITION_CAPTIONS, "caption"},
      {OM_DISPOSITION_DESCRIPTIONS, "description"}, {OM_DISPOSITION_DUB, "dub"},
      {OM_DISPOSITION_FORCED, "forced-subtitle"},   {OM_DISPOSITION_ORIGINAL, "main"},
  };
  const bool any_role = std::ranges::any_of(ROLES, [&](const Role& r) { return (t.info.disposition & r.flag) != 0; });
  if (title.empty() && !any_role) return;
  w.begin(fourcc("udta"));
  if (!title.empty()) {
    w.begin(fourcc("name"));
    w.str(title);
    w.end();
  }
  for (const Role& r : ROLES) {
    if ((t.info.disposition & r.flag) == 0) continue;
    w.beginFull(fourcc("kind"), 0);
    w.cstr("urn:mpeg:dash:role:2011").cstr(r.value);
    w.end();
  }
  w.end();
}

// Attachments, as items of a moov-level `meta` whose locations point into the mdat.
void BMFFMuxer::writeAttachmentItems(BoxWriter& w, const MoovContext& ctx) {
  const size_t n = std::min<size_t>({attachments_.size(), attachment_offsets_.size(), UINT16_MAX - 1});
  if (n == 0) return;
  bool wide = false;
  for (size_t i = 0; i < n; ++i) {
    wide = wide || static_cast<uint64_t>(ctx.payload_base) + attachment_offsets_[i] + attachments_[i].extradata.size() > UINT32_MAX;
  }
  w.beginFull(fourcc("meta"), 0);
  w.beginFull(fourcc("hdlr"), 0);
  w.u32(0).u32(fourcc("null")).zeros(12).cstr("");
  w.end();
  w.beginFull(fourcc("iinf"), 0);
  w.u16(static_cast<uint16_t>(n));
  for (size_t i = 0; i < n; ++i) {
    const Track& att = attachments_[i];
    std::string mime = att.metadata.getString(MIMETYPE);
    if (mime.empty()) mime = "application/octet-stream";
    w.beginFull(fourcc("infe"), 2);
    w.u16(static_cast<uint16_t>(i + 1)).u16(0).u32(fourcc("mime"));
    w.cstr(att.metadata.getString(FILENAME)).cstr(mime);
    w.end();
  }
  w.end();
  w.beginFull(fourcc("iloc"), 0);
  w.u8(wide ? 0x88 : 0x44).u8(0); // offset and length sizes; no base offset
  w.u16(static_cast<uint16_t>(n));
  for (size_t i = 0; i < n; ++i) {
    w.u16(static_cast<uint16_t>(i + 1)).u16(0).u16(1);
    const uint64_t at = static_cast<uint64_t>(ctx.payload_base) + attachment_offsets_[i];
    const uint64_t len = attachments_[i].extradata.size();
    if (wide) w.u64(at).u64(len);
    else w.u32(static_cast<uint32_t>(at)).u32(static_cast<uint32_t>(len));
  }
  w.end();
  w.end();
}

} // namespace

auto createBMFFMuxer(std::string_view default_brand) -> std::unique_ptr<Muxer> {
  return std::make_unique<BMFFMuxer>(default_brand);
}

} // namespace openmedia
