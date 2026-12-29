#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <annexb.hpp>
#include <bmff/atoms.hpp>
#include <bmff/codec_config.hpp>
#include <bmff/encryption.hpp>
#include <bmff/metadata.hpp>
#include <bmff/muxer.hpp>
#include <bmff/sample_entry.hpp>
#include <bmff/sample_table.hpp>
#include <bmff/track.hpp>
#include <bmff/track_boxes.hpp>
#include <bmff_fragment.hpp>
#include <openmedia/encryption.hpp>
#include <openmedia/format_api.hpp>
#include <openmedia/io.hpp>
#include <openmedia/metadata_keys.hpp>
#include <openmedia/packet.hpp>
#include <openmedia/track.hpp>
#include <util/byte_reader.hpp>
#include <util/demuxer_base.hpp>
#include <util/io_util.hpp>
#include <util/read_ahead.hpp>

namespace openmedia {
namespace {

using namespace bmff;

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

// Those whose bodies SampleTableBoxes points into.
static auto isSampleTableBox(uint32_t type) -> bool {
  static constexpr uint32_t TABLE[] = {
      ATOM('s', 't', 's', 'z'),
      ATOM('s', 't', 'z', '2'),
      ATOM('s', 't', 'c', 'o'),
      ATOM('c', 'o', '6', '4'),
      ATOM('s', 't', 's', 'c'),
      ATOM('s', 't', 't', 's'),
      ATOM('c', 't', 't', 's'),
  };
  return containsAtom(TABLE, type);
}

// Up to a NUL, which is taken too, or to the end.
static auto readCString(ByteReader& r) -> std::string {
  std::string text;
  while (r.remaining() > 0) {
    const auto c = static_cast<char>(r.u8());
    if (c == '\0') break;
    text.push_back(c);
  }
  return text;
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

// Sets a variable for as long as this lives, and puts the old value back.
template<typename T>
class ScopedValue {
  T& target_;
  T saved_;

public:
  ScopedValue(T& target, T value) : target_(target), saved_(std::exchange(target, std::move(value))) {}
  ~ScopedValue() { target_ = std::move(saved_); }
  ScopedValue(const ScopedValue&) = delete;
  auto operator=(const ScopedValue&) -> ScopedValue& = delete;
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
    uint32_t sample_count = 0;
    // The samples until then: commitFragment() hands them to the track.
    std::vector<Sample> samples;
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
  SampleList samples_;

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

  // Positions in `samples_` by public track, of video tracks only: a keyframe there can be
  // thousands of samples away. Elsewhere nearly every sample is one, so the nearest is found by
  // looking around instead of listing them all.
  std::vector<std::vector<size_t>> keyframes_;

  size_t current_sample_index_ = 0;
  uint64_t current_moof_offset_ = 0;
  std::optional<FragmentContext> current_fragment_;
  // The last `traf`'s list, for the next to fill: a long file has thousands of them.
  std::vector<Sample> spare_samples_;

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

  // Whether `samples_` runs in decode time from end to end, which makes the next sample to hand
  // out simply the first there is. Fragments could overlap in time, so it is checked.
  bool samples_in_order_ = true;

  RandomRead random_;
  // Sample payloads of a stream, whose tracks are each read forwards. Unused over memory.
  ReadAhead payloads_;

  auto readPayload(int64_t offset, uint8_t* dst, size_t n) -> bool {
    const auto at = static_cast<size_t>(offset);
    return input_ ? payloads_.read(at, dst, n) : random_.read(at, dst, n);
  }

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
    payloads_ = ReadAhead();
    segment_.reset();
    samples_in_order_ = true;
    parsing_state_ = ParsingState::READING_HEADER;
  }

  auto open(std::unique_ptr<InputStream> input) -> OMError override {
    close();

    input_ = std::move(input);
    if (!input_ || !input_->isValid()) return OM_IO_INVALID_STREAM;
    if (!input_->canSeek()) return OM_IO_SEEK_REQUIRED;

    random_ = RandomRead(input_.get());
    const size_t stream_size = random_.size();
    payloads_ = ReadAhead(input_.get(), stream_size);

    parseBoxes(0, stream_size);

    for (auto& t : bmff_tracks_) {
      applyEditList(t, movie_timescale_);
      if (t.samples.empty() && t.hasCrypto()) listProtectedSamples(t);
    }

    for (auto& t : bmff_tracks_) detectVc3Profile(t);

    extractMetaItemAttachments(stream_size);
    extractChapters();
    numberTracks(/*require_samples=*/true);
    // `fatal_` alone is no verdict: a truncated file still yields every track it described.
    if (public_to_slot_.empty() && attachment_tracks_.empty()) {
      return fatal_ ? OM_FORMAT_CORRUPTED : OM_FORMAT_NO_STREAMS;
    }

    mergeSamplesByDecodeTime();
    publishTracks();
    spare_samples_ = {};

    current_sample_index_ = 0;
    parsing_state_ = ParsingState::READY;
    return OM_SUCCESS;
  }

  // `saio` addresses the file and samples must exist to match, so this waits for the whole of it;
  // a fragmented file resolved each `traf` as it was read.
  void listProtectedSamples(BMFFTrack& t) {
    std::vector<Sample> samples;
    SampleTableReader reader(t, random_.size());
    for (Sample sample; reader.next(sample);) samples.push_back(sample);
    applyCryptoScope(t, t.stbl_crypto, samples, /*entry_protected=*/true, /*fragment_scope=*/false);
    for (const Sample& sample : samples) t.samples.push_back(sample);
    t.table = {};
  }

  auto selectTracks(std::span<const int32_t> indices) -> OMError override {
    selected_tracks_.assign(indices.begin(), indices.end());
    return OM_SUCCESS;
  }

  auto readPacket() -> Result<Packet, OMError> override {
    if (parsing_state_ != ParsingState::READY)
      return Err(OM_COMMON_NOT_INITIALIZED);
    size_t index = nextSampleIndex();
    while (index < samples_.size() && !isSelected(samples_[index].streamIndex())) {
      markRead(index);
      index = nextSampleIndex();
    }
    if (index >= samples_.size()) return Err(OM_FORMAT_END_OF_FILE);

    const Sample sample = samples_[index];
    BMFFTrack* bmff_track = trackForPublicIndex(sample.streamIndex());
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
    if (!bsf && segment_ && !segment_open_) {
      const size_t at = static_cast<size_t>(sample.offset());
      if (!random_.view(at, sample.size).empty()) {
        pkt.buffer = segment_;
        pkt.bytes = segment_->bytes().subspan(at, sample.size);
      }
    }

    // Read straight into the packet behind room for the keyframe prefix, and converted there.
    if (!pkt.buffer) {
      pkt.allocate(prefix.size() + sample.size);
      if (!readPayload(sample.offset(), pkt.bytes.data() + prefix.size(), sample.size))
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

    describePacket(pkt, sample);

    markRead(index);
    return Ok(std::move(pkt));
  }

  static void describePacket(Packet& pkt, const Sample& sample) {
    pkt.stream_index = sample.streamIndex();
    pkt.pts = sample.pts();
    pkt.dts = sample.dts;
    pkt.pos = sample.offset();
    pkt.duration = sample.duration;
    pkt.is_keyframe = sample.is_keyframe != 0;
  }

  // The subsample map addresses the bytes as stored, so reframing must carry into it; where it
  // cannot, the payload goes out as stored. A map not describing its bytes is worse than no
  // reframing.
  auto readProtectedPacket(const Sample& sample, const BMFFTrack& track)
      -> Result<Packet, OMError> {
    const auto record_index = static_cast<size_t>(sample.crypto);
    if (record_index >= track.crypto.samples.size()) return Err(OM_FORMAT_INVALID_PACKET);

    const auto at = static_cast<size_t>(sample.offset());
    const std::span<const uint8_t> in_memory = random_.view(at, sample.size);

    std::vector<uint8_t> scratch;
    std::span<const uint8_t> stored = in_memory;
    if (stored.empty() && sample.size != 0) {
      scratch.resize(sample.size);
      if (!readPayload(sample.offset(), scratch.data(), scratch.size())) return Err(OM_FORMAT_END_OF_FILE);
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
    describePacket(pkt, sample);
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
      target_ns = toNanoseconds(timestamp, publicTimescale(stream_idx));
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
      t.table = {}; // its samples would be elsewhere, and it points into `init`
    }
    numberTracks(/*require_samples=*/false);
    publishTracks();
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
    mergeFragments();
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
    const auto keeps = [&](size_t i) {
      if (taken_[i]) return true;
      const Sample sample = samples_[i];
      return sampleFitsInStream(sample.offset(), sample.size, random_.size());
    };
    size_t kept_count = 0;
    while (kept_count < samples_.size() && keeps(kept_count)) ++kept_count;
    if (kept_count != samples_.size()) {
      SampleList kept;
      std::vector<bool> kept_taken;
      for (size_t i = 0; i < samples_.size(); ++i) {
        if (i >= kept_count && !keeps(i)) continue;
        kept.push_back(samples_[i]);
        kept_taken.push_back(taken_[i]);
      }
      samples_ = std::move(kept);
      taken_ = std::move(kept_taken);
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
    return sampleNs(samples_[index]);
  }

  auto remainingDurationNs() const -> int64_t {
    const size_t index = nextSampleIndex();
    if (index >= samples_.size()) return 0;
    const Sample next = samples_[index];
    // A figure the caller throttles downloading on must not count media still being downloaded.
    size_t last_index = samples_.size() - 1;
    while (last_index > index && !sampleAvailable(samples_[last_index])) --last_index;
    const Sample last = samples_[last_index];
    // `samples_` is in decode order, so the last entry ends last.
    const int64_t end = toNanoseconds(last.dtsEnd(), publicTimescale(last.streamIndex()));
    const int64_t start = sampleNs(next);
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
    samples_in_order_ = true;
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

  void mergeFragments() {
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
    return !segment_open_ || sampleFitsInStream(sample.offset(), sample.size, random_.size());
  }

  auto nextSampleIndex() const -> size_t {
    if (taken_.empty()) return current_sample_index_;

    size_t best = samples_.size();
    int64_t best_ns = INT64_MAX;
    for (size_t i = current_sample_index_; i < samples_.size(); ++i) {
      if (taken_[i] || !sampleAvailable(samples_[i])) continue;
      if (samples_in_order_) return i;
      const int64_t ns = sampleNs(samples_[i]);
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
      BoxHeader box;
      switch (readBoxHeader(scan_pos_, have, box)) {
        case HeaderStatus::Ok: break;
        case HeaderStatus::Incomplete: return;
        case HeaderStatus::Malformed: fatal_ = true; return;
      }
      // To the end of the segment, which is a thing only the end of the segment can say.
      if (box.to_end && !final) return;
      const size_t box_end =
          box.body + static_cast<size_t>(std::min<uint64_t>(box.body_size, SIZE_MAX - box.body));

      // This box's header is what tells the `moof` in front of it where its samples
      // lie, which is all that was being waited for.
      if (pending_moof_) {
        declared_end_ = std::max(declared_end_, box_end);
        parsePendingMoof();
        if (fatal_) return;
      }

      if (box.type == ATOM('m', 'o', 'o', 'f')) {
        if (box_end > have) return;
        pending_moof_ = std::pair<size_t, size_t> {scan_pos_, box_end};
        scan_pos_ = box_end;
        continue;
      }
      if (box.type == ATOM('m', 'd', 'a', 't')) {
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

    parseBoxes(from, to);
    // A `traf` left open by a truncated box would otherwise take the next
    // fragment's boxes for its own.
    current_fragment_.reset();
    // Appended behind what is already there, so the position being read stays where it was.
    mergeFragments();
  }

  auto sampleNs(const Sample& sample) const -> int64_t {
    return toNanoseconds(sample.dts, publicTimescale(sample.streamIndex()));
  }

  // `after` keeps a sample exactly on the target counting as the preceding one.
  struct Pivots {
    size_t at_or_after = 0;
    size_t after = 0;
  };

  auto pivotsFor(int64_t target_ns) -> Pivots {
    const size_t at_or_after =
        samples_.partitionPoint([&](const Sample& sample) { return sampleNs(sample) < target_ns; });
    // Seldom is a sample right on the target, and then the two are one.
    if (at_or_after >= samples_.size() || sampleNs(samples_[at_or_after]) > target_ns) {
      return {at_or_after, at_or_after};
    }
    return {at_or_after,
            samples_.partitionPoint([&](const Sample& sample) { return sampleNs(sample) <= target_ns; })};
  }

  // A bounded walk, because the merged list interleaves the tracks.
  auto findSample(int64_t target_ns, int32_t stream_idx) -> size_t {
    const Pivots pivots = pivotsFor(target_ns);
    const auto belongs = [&](size_t i) {
      return stream_idx < 0 || samples_[i].streamIndex() == stream_idx;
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

  auto hasConstrainedTrack() const -> bool {
    return std::any_of(keyframes_.begin(), keyframes_.end(),
                       [](const auto& positions) { return !positions.empty(); });
  }

  auto isKeyframeOf(size_t position, size_t track) const -> bool {
    const Sample sample = samples_[position];
    return sample.is_keyframe && sample.stream_bits == track;
  }

  // The last keyframe of `track` before position `end`, or samples_.size().
  auto keyframeBefore(size_t track, size_t end) -> size_t {
    if (constrainsSeek(track)) {
      const auto& positions = keyframes_[track];
      const auto it = std::lower_bound(positions.begin(), positions.end(), end);
      return it != positions.begin() ? *(it - 1) : samples_.size();
    }
    while (end-- > 0) {
      if (isKeyframeOf(end, track)) return end;
    }
    return samples_.size();
  }

  // The first keyframe of `track` at position `begin` or later, or samples_.size().
  auto keyframeFrom(size_t track, size_t begin) -> size_t {
    if (constrainsSeek(track)) {
      const auto& positions = keyframes_[track];
      const auto it = std::lower_bound(positions.begin(), positions.end(), begin);
      return it != positions.end() ? *it : samples_.size();
    }
    while (begin < samples_.size() && !isKeyframeOf(begin, track)) ++begin;
    return begin;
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

      if (const size_t candidate = keyframeBefore(track, pivots.after); candidate < samples_.size()) {
        const bool better = whole_file ? candidate < prev : candidate > prev;
        if (prev == samples_.size() || better) prev = candidate;
      }
      if (const size_t candidate = keyframeFrom(track, pivots.at_or_after); candidate < samples_.size()) {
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
  void numberTracks(bool require_samples) {
    public_to_slot_.clear();

    for (size_t slot = 0; slot < bmff_tracks_.size(); ++slot) {
      auto& t = bmff_tracks_[slot];
      Sample first;
      if (t.track.format.type == OM_MEDIA_NONE || public_to_slot_.size() >= Sample::MAX_STREAMS ||
          (require_samples && !SampleSource(t, random_.size()).next(first))) {
        t.index = -1;
        t.samples = {};
        t.table = {};
        continue;
      }
      t.index = static_cast<int32_t>(public_to_slot_.size());
      t.track.index = t.index;
      public_to_slot_.push_back(slot);
    }
  }

  // After the samples were merged, which measures each track, if there are any yet.
  void publishTracks() {
    for (const size_t slot : public_to_slot_) {
      auto& t = bmff_tracks_[slot];
      const TrackExtent& extent = t.extent;
      t.track.duration = t.track_duration;
      if (extent.sample_count > 0) {
        t.track.start_time = extent.first_pts;
        if (extent.pts_end > extent.first_pts) t.track.duration = extent.pts_end - extent.first_pts;
        t.track.nb_frames = static_cast<int64_t>(extent.sample_count);
        setEditListPadding(t, extent.pts_end);
      }
      bmff::describeCodedVideo(t.track);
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
    struct Run {
      BMFFTrack* track;
      SampleSource source;
      std::vector<size_t>* keyframes; // where to list them; null when nobody asks
      uint32_t timescale;
      Sample sample; // the next one of this track, and when it is decoded
      int64_t dts_ns = 0;

      auto advance() -> bool {
        if (!source.next(sample)) return false;
        dts_ns = toNanoseconds(sample.dts, timescale);
        return true;
      }
    };

    std::vector<Run> runs;
    runs.reserve(public_to_slot_.size());
    keyframes_.resize(public_to_slot_.size());

    for (const size_t slot : public_to_slot_) {
      auto& t = bmff_tracks_[slot];
      Run run {.track = &t,
               .source = SampleSource(t, random_.size()),
               .keyframes = t.track.format.type == OM_MEDIA_VIDEO ? &keyframes_[static_cast<size_t>(t.index)] : nullptr,
               .timescale = t.timescale ? t.timescale : movie_timescale_,
               .sample = {}};
      // None is normal in one DASH segment, whose other tracks live in other segments.
      if (run.advance()) runs.push_back(std::move(run));
    }

    int64_t last_ns = INT64_MIN;
    if (!samples_.empty()) last_ns = sampleNs(samples_.back());

    while (!runs.empty()) {
      auto best = runs.begin();
      for (auto it = runs.begin() + 1; it != runs.end(); ++it) {
        // Equal timestamps keep the file's own order, so a sample is never
        // read further ahead of its neighbours than it has to be.
        if (it->dts_ns < best->dts_ns ||
            (it->dts_ns == best->dts_ns && it->sample.offset_bits < best->sample.offset_bits)) {
          best = it;
        }
      }
      samples_in_order_ = samples_in_order_ && best->dts_ns >= last_ns;
      last_ns = best->dts_ns;

      Sample& sample = best->sample;
      sample.setStreamIndex(best->track->index);
      best->track->extent.add(sample);
      if (best->keyframes && sample.is_keyframe) best->keyframes->push_back(samples_.size());
      samples_.push_back(sample);
      if (!best->advance()) {
        // Before the others are through, so that the two are never held in full together.
        best->track->samples.clear();
        best->track->table = {};
        runs.erase(best);
      }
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
      const auto track = static_cast<size_t>(samples_[i].streamIndex());
      if (samples_[i].is_keyframe && constrainsSeek(track)) keyframes_[track].push_back(i);
    }
  }

  enum class ParsingState { READING_HEADER,
                            READY };
  ParsingState parsing_state_ = ParsingState::READING_HEADER;

  // A box body read out of a stream. Not a vector, which would zero the bytes first.
  using BodyStorage = std::unique_ptr<uint8_t[]>;

  // `storage` belongs to the caller so no two bodies share a scratch buffer. A short read is
  // fatal for parsing, but the caller keeps what it already decoded.
  auto readBoxBody(size_t pos, size_t n, BodyStorage& storage) -> std::span<const uint8_t> {
    if (n > random_.size() || pos > random_.size() - n) {
      fatal_ = true;
      return {};
    }
    if (n == 0) return {};
    if (const std::span<const uint8_t> inside = random_.view(pos, n); !inside.empty()) {
      return inside;
    }
    storage = std::make_unique_for_overwrite<uint8_t[]>(n);
    if (!random_.read(pos, storage.get(), n)) {
      fatal_ = true;
      return {};
    }
    return {storage.get(), n};
  }

  struct BoxHeader {
    uint32_t type = 0;
    size_t start = 0;
    size_t body = 0;
    uint64_t body_size = 0; // as declared, so possibly past the end of what holds the box
    bool to_end = false;    // declares no size: runs to the end of what holds it
  };

  enum class HeaderStatus { Ok,
                            Incomplete, // `end` cuts it short
                            Malformed };

  // The header of the box at `pos`, all of it before `end`.
  auto readBoxHeader(size_t pos, size_t end, BoxHeader& out) -> HeaderStatus {
    uint8_t raw[8];
    if (end < 8 || pos > end - 8) return HeaderStatus::Incomplete;
    if (!random_.read(pos, raw, 8)) return HeaderStatus::Malformed;

    const uint32_t size = load_u32_be(raw);
    out = {.type = load_u32(raw + 4), .start = pos, .body = pos + 8};
    if (size == 1) {
      // A 64-bit size follows the type.
      if (pos + 16 > end) return HeaderStatus::Incomplete;
      if (!random_.read(pos + 8, raw, 8)) return HeaderStatus::Malformed;
      const uint64_t full_size = load_u64_be(raw);
      out.body = pos + 16;
      out.body_size = (full_size >= 16) ? full_size - 16u : 0u;
    } else if (size == 0) {
      out.body_size = end - out.body;
      out.to_end = true;
    } else if (size < 8) {
      return HeaderStatus::Malformed;
    } else {
      out.body_size = size - 8u;
    }
    return HeaderStatus::Ok;
  }

  // Deeper than any real file nests. Without a bound, a few megabytes of box headers inside one
  // another overflow the stack.
  static constexpr int MAX_BOX_DEPTH = 32;
  int box_depth_ = 0;

  void parseBoxes(size_t start, size_t end) {
    if (box_depth_ >= MAX_BOX_DEPTH) {
      fatal_ = true;
      return;
    }
    const ScopedValue depth(box_depth_, box_depth_ + 1);

    size_t pos = start;
    while (!fatal_ && pos + 8 <= end) {
      BoxHeader box;
      if (readBoxHeader(pos, end, box) != HeaderStatus::Ok) {
        fatal_ = true;
        return;
      }
      // A box may not reach past its container, whatever its header claims.
      box.body_size = std::min<uint64_t>(box.body_size, end - box.body);
      handleBox(box);
      // At least a header further on, so the walk always advances.
      pos = box.body + static_cast<size_t>(box.body_size);
    }
  }

  // The plain boxes from `pos` to `end`, for places whose boxes handleBox() has no part in. Calls
  // `fn(type, body_pos, body_size)` until it returns false or a box does not fit.
  template<typename Fn>
  void walkBoxes(size_t pos, size_t end, Fn fn) {
    while (pos + 8 <= end) {
      uint8_t raw[8];
      if (!random_.read(pos, raw, 8)) return;
      const uint32_t size = load_u32_be(raw);
      if (size < 8 || size > end - pos) return;
      if (!fn(load_u32(raw + 4), pos + 8, size_t {size} - 8)) return;
      pos += size;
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
    const uint32_t flags = r.u24be();

    auto& fragment = *current_fragment_;
    // One `tfhd` to a `traf`, but should another come, what is there belongs to the first.
    commitFragment();
    fragment.samples.clear();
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
    r.skip(1); // version: whether composition offsets are signed, and they are read so anyway
    const uint32_t flags = r.u24be();
    const uint32_t sample_count = r.u32be();

    int32_t data_offset = 0;
    if (flags & 0x000001u) {
      data_offset = r.i32be();
    }

    uint32_t first_sample_flags = current_fragment_->default_sample_flags;
    if (flags & 0x000004u) {
      first_sample_flags = r.u32be();
    }

    std::vector<Sample>& samples = current_fragment_->samples;
    int64_t sample_offset = static_cast<int64_t>(current_fragment_->base_data_offset) +
                            static_cast<int64_t>(data_offset);
    // Read a segment at a time, the previous fragment's samples are gone, so the track carries it.
    const int64_t continued_dts =
        !samples.empty()          ? samples.back().dtsEnd()
        : !track->samples.empty() ? track->samples.back().dtsEnd()
        : fragment_mode_          ? track->next_fragment_dts
                                  : 0;
    int64_t current_dts = current_fragment_->has_decode_time
                              ? (current_fragment_->decode_time - getEditListStartDts(*track, movie_timescale_))
                              : continued_dts;

    const bool crypto = track->hasCrypto();
    // PCM frames join the entry before them, as SampleTableReader packs a whole file's. Only
    // within this `trun`: what came before may have been handed out already.
    const bool pack = !crypto && isLinearPcm(track->track.format.codec_id);
    const size_t run_begin = samples.size();
    uint32_t packed = 0; // frames in the last entry

    const bool has_duration = (flags & 0x000100u) != 0;
    const bool has_size = (flags & 0x000200u) != 0;
    const bool has_flags = (flags & 0x000400u) != 0;
    const bool has_cts = (flags & 0x000800u) != 0;
    const size_t record_size = 4u * (size_t {has_duration} + has_size + has_flags + has_cts);
    const uint32_t default_duration = current_fragment_->default_sample_duration;
    const uint32_t default_size = current_fragment_->default_sample_size;
    const bool video = track->track.format.type == OM_MEDIA_VIDEO;
    const size_t stream_size = sampleBound();

    if (!r.ok()) return;
    // Bounded by the box body, or without records by the stream, so a corrupt count cannot push
    // samples by the billion. Samples of no bytes are bounded by neither.
    constexpr uint64_t MAX_EMPTY_SAMPLES = 1024;
    uint32_t count = sample_count;
    if (record_size != 0) {
      count = clampEntryCount(r, sample_count, record_size);
    } else if (default_size == 0) {
      count = static_cast<uint32_t>(std::min<uint64_t>(count, MAX_EMPTY_SAMPLES));
    } else {
      count = static_cast<uint32_t>(std::min<uint64_t>(count, stream_size / default_size + 1));
    }

    const uint8_t* p = r.cur();
    const auto next = [&p] {
      const uint32_t value = load_u32_be(p);
      p += 4;
      return value;
    };
    for (uint32_t i = 0; i < count; ++i) {
      const uint32_t duration = has_duration ? next() : default_duration;
      const uint32_t size = has_size ? next() : default_size;
      const uint32_t sample_flags = has_flags ? next()
                                    : i == 0  ? first_sample_flags
                                              : current_fragment_->default_sample_flags;
      const int32_t cts_offset = has_cts ? static_cast<int32_t>(next()) : 0;
      const bool is_keyframe = !video || (sample_flags & 0x00010000u) == 0;

      const bool fits = sampleFitsInStream(sample_offset, size, stream_size);
      Sample* last = pack && samples.size() > run_begin ? &samples.back() : nullptr;
      if (fits && last != nullptr && packed < PCM_FRAMES_PER_PACKET && cts_offset == 0 && last->cts_offset == 0 &&
          last->offset() + static_cast<int64_t>(last->size) == sample_offset &&
          last->dtsEnd() == current_dts &&
          size <= UINT32_MAX - last->size && duration <= UINT32_MAX - last->duration) {
        last->size += size;
        last->duration += duration;
        ++packed;
      } else if (fits) {
        packed = 1;
        // Numbered whether or not the ones before were kept: the auxiliary records count what
        // the `trun`s describe, not what fits in the stream.
        const auto number = static_cast<int32_t>(current_fragment_->sample_count + i);
        samples.emplace_back(sample_offset, size, current_dts, cts_offset, duration, is_keyframe,
                             crypto ? number : -1);
      }

      sample_offset += static_cast<int64_t>(size);
      current_dts += duration;
    }
    current_fragment_->sample_count += count;
    if (record_size == 0) {
      // Past the bound, nothing there to read, but the time it took still passed.
      current_fragment_->sample_count += sample_count - count;
      current_dts += static_cast<int64_t>(sample_count - count) * default_duration;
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

    BodyStorage storage;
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

  // Gives the track what the `traf` just read holds, matched to the protection boxes it carried.
  void commitFragment() {
    FragmentContext& fragment = *current_fragment_;
    if (fragment.samples.empty()) return;
    BMFFTrack* track = findTrackById(fragment.track_id);
    if (!track) return;

    applyCryptoScope(*track, fragment.crypto, fragment.samples,
                     track->entryIsProtected(fragment.sample_description_index),
                     /*fragment_scope=*/true);
    for (const Sample& sample : fragment.samples) track->samples.push_back(sample);
  }

  // On entry Sample::crypto holds a number within the scope; on exit a record index or -1.
  // Deferred because the boxes arrive in any order, in a `traf` after the `trun`s.
  void applyCryptoScope(BMFFTrack& track, const CryptoScope& scope,
                        std::span<Sample> samples, bool entry_protected,
                        bool fragment_scope) {
    const auto clearAll = [&] {
      for (Sample& sample : samples) sample.crypto = -1;
    };

    if (!track.hasCrypto()) return; // its samples were built unmarked
    if (!entry_protected) {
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

    BodyStorage storage;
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

  void handleBox(const BoxHeader& box) {
    const size_t pos = box.body;
    const auto size = static_cast<size_t>(box.body_size);

    // Inside `ilst` a box type names a tag rather than a structure, so none of
    // the dispatch below applies.
    if (in_ilst_) {
      parseMetadataItem(box.type, pos, size);
      return;
    }

    // QuickTime writes the same tags straight into `udta`, without the `meta`
    // and `ilst` wrapping, and with a different payload shape.
    if (in_udta_) {
      if (const Key* key = textMetadataKey(box.type)) {
        parseQuickTimeUdtaText(*key, pos, size);
        return;
      }
    }

    if (enterContainer(box) || isIgnoredBox(box.type)) return;

    switch (box.type) {
      // Media data is addressed by absolute offset out of the sample tables;
      // there is nothing to parse and nothing to remember about the box itself.
      case ATOM('m', 'd', 'a', 't'): return;
      // Handed to a DRM system whole, box header and all, so it is taken as it stands
      // rather than by its body.
      case ATOM('p', 's', 's', 'h'): collectPssh(box.start, pos + size); return;
      case ATOM('s', 't', 's', 'd'): parseStsd(pos, size); return;
      default: break;
    }

    // Outside a track only a few boxes mean anything, and the rest can be large.
    if (!isFileLevelLeaf(box.type) && !currentTrack()) return;

    BodyStorage body_storage;
    const std::span<const uint8_t> body = readBoxBody(pos, size, body_storage);
    if (fatal_ || handleFileLevelLeaf(box.type, body)) return;

    if (BMFFTrack* track = currentTrack()) {
      if (in_udta_ && !in_meta_ && parseTrackUserData(box.type, body, track->track)) return;
      handleTrackLeaf(box.type, body, *track);
      if (body_storage && isSampleTableBox(box.type)) track->table.bodies.push_back(std::move(body_storage));
    }
  }

  // Parses the children of a box that is nothing but its children; false for any other.
  auto enterContainer(const BoxHeader& box) -> bool {
    const size_t pos = box.body;
    const size_t end = pos + static_cast<size_t>(box.body_size);

    switch (box.type) {
      case ATOM('m', 'v', 'e', 'x'):
      case ATOM('t', 'r', 'e', 'f'):
        parseBoxes(pos, end);
        return true;
      case ATOM('m', 'o', 'o', 'f'): {
        const ScopedValue moof(current_moof_offset_, uint64_t {box.start});
        parseBoxes(pos, end);
        return true;
      }
      case ATOM('t', 'r', 'a', 'f'): {
        FragmentContext fragment;
        fragment.base_data_offset = current_moof_offset_;
        fragment.samples = std::move(spare_samples_);
        fragment.samples.clear();
        const ScopedValue scope(current_fragment_, std::optional(std::move(fragment)));
        parseBoxes(pos, end);
        if (current_fragment_) {
          commitFragment();
          spare_samples_ = std::move(current_fragment_->samples);
        }
        return true;
      }
      case ATOM('t', 'r', 'a', 'k'): {
        const ScopedValue slot(current_track_slot_, bmff_tracks_.size());
        bmff_tracks_.emplace_back();
        parseBoxes(pos, end);
        return true;
      }
      case ATOM('u', 'd', 't', 'a'): {
        const ScopedValue inside(in_udta_, true);
        parseBoxes(pos, end);
        return true;
      }
      case ATOM('i', 'l', 's', 't'): {
        const ScopedValue inside(in_ilst_, true);
        parseBoxes(pos, end);
        return true;
      }
      case ATOM('m', 'e', 't', 'a'): {
        // ISO's `meta` is a FullBox, QuickTime's is not: a plausible box type right at the start
        // means there was no FullBox header to skip.
        size_t children = pos + 4;
        uint8_t head[8];
        if (box.body_size >= 8 && random_.read(pos, head, 8) &&
            load_u32(head + 4) == ATOM('h', 'd', 'l', 'r')) {
          children = pos;
        }
        const ScopedValue inside(in_meta_, true);
        parseBoxes(children, end);
        return true;
      }
      default:
        if (!isContainerBox(box.type)) return false;
        parseBoxes(pos, end);
        return true;
    }
  }

  // The boxes that mean something with no `trak` open.
  static auto isFileLevelLeaf(uint32_t type) -> bool {
    static constexpr uint32_t TABLE[] = {
        ATOM('m', 'v', 'h', 'd'),
        ATOM('t', 'r', 'e', 'x'),
        ATOM('t', 'f', 'h', 'd'),
        ATOM('t', 'f', 'd', 't'),
        ATOM('t', 'r', 'u', 'n'),
        ATOM('s', 'e', 'n', 'c'),
        ATOM('s', 'a', 'i', 'z'),
        ATOM('s', 'a', 'i', 'o'),
        ATOM('s', 'g', 'p', 'd'),
        ATOM('s', 'b', 'g', 'p'),
        ATOM('i', 'i', 'n', 'f'),
        ATOM('i', 'l', 'o', 'c'),
        ATOM('c', 'h', 'p', 'l'),
    };
    return containsAtom(TABLE, type);
  }

  // As listed in isFileLevelLeaf(). False when the box is left for the open track.
  auto handleFileLevelLeaf(uint32_t type, std::span<const uint8_t> body) -> bool {
    switch (type) {
      case ATOM('m', 'v', 'h', 'd'): parseMvhd(body, movie_timescale_, metadata_); return true;
      case ATOM('t', 'r', 'e', 'x'): parseTrex(body, trex_entries_); return true;
      case ATOM('t', 'f', 'h', 'd'): parseTfhd(body); return true;
      case ATOM('t', 'f', 'd', 't'): parseTfdt(body); return true;
      case ATOM('t', 'r', 'u', 'n'): parseTrun(body); return true;
      // Read later, against the keys this same scope may still redefine.
      case ATOM('s', 'e', 'n', 'c'):
        if (CryptoScope* scope = cryptoScope()) scope->senc.assign(body.begin(), body.end());
        return true;
      case ATOM('s', 'a', 'i', 'z'):
        if (CryptoScope* scope = cryptoScope()) parseSaiz(body, *scope, random_.size());
        return true;
      case ATOM('s', 'a', 'i', 'o'):
        if (CryptoScope* scope = cryptoScope()) parseSaio(body, *scope);
        return true;
      case ATOM('s', 'g', 'p', 'd'):
        if (CryptoScope* scope = cryptoScope()) parseSgpd(body, *scope);
        return true;
      case ATOM('s', 'b', 'g', 'p'): parseSampleToGroup(body); return true;
      case ATOM('i', 'i', 'n', 'f'): parseIinf(body); return true;
      case ATOM('i', 'l', 'o', 'c'): parseIloc(body); return true;
      case ATOM('c', 'h', 'p', 'l'):
        if (!in_udta_ || currentTrack()) return false;
        parseChpl(body);
        return true;
      default: return false;
    }
  }

  void handleTrackLeaf(uint32_t type, std::span<const uint8_t> body, BMFFTrack& track) {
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

      case ATOM('p', 'c', 'm', 'C'): parsePcmC(body, current_entry_fmt_, track.track); break;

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
    walkBoxes(entry_pos + 16, entry_end, [&](uint32_t type, size_t body, size_t size) {
      if (type != ATOM('v', 't', 't', 'C') || size == 0) return true;
      st.extradata.resize(size);
      return !random_.read(body, st.extradata.data(), size);
    });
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
    walkBoxes(pos, entry_end, [&](uint32_t type, size_t body, size_t size) {
      if (type != ATOM('f', 't', 'a', 'b')) return true;
      BodyStorage storage;
      ByteReader r(readBoxBody(body, size, storage));
      const uint16_t entry_count = r.u16be();
      std::string font_names;
      for (uint16_t i = 0; i < entry_count && r.ok() && r.remaining() >= 3; ++i) {
        r.skip(2);
        const std::string_view name = r.str(r.u8());
        if (name.empty()) continue;
        if (!font_names.empty()) font_names += ", ";
        font_names += name;
      }
      if (!font_names.empty()) st.metadata.setString(FONT_NAME, font_names);
      return true;
    });
  }

  auto metaItem(uint32_t id) -> MetaItem& {
    const auto it = std::find_if(meta_items_.begin(), meta_items_.end(),
                                 [&](const MetaItem& item) { return item.id == id; });
    if (it != meta_items_.end()) return *it;
    return meta_items_.emplace_back(MetaItem {id, {}, {}, 0, 0});
  }

  void parseIinf(std::span<const uint8_t> body) {
    if (body.size() < 4) return;
    ByteReader r(body);
    const uint8_t version = r.u8();
    r.skip(3);
    const uint32_t count = (version == 0) ? r.u16be() : r.u32be();
    uint32_t type = 0;
    std::span<const uint8_t> infe;
    for (uint32_t i = 0; i < count && nextBox(r, type, infe); ++i) {
      if (type != ATOM('i', 'n', 'f', 'e')) continue;

      ByteReader ir(infe);
      const uint8_t infe_version = ir.u8();
      ir.skip(3);
      const uint32_t item_id = infe_version >= 3 ? ir.u32be() : ir.u16be();
      ir.skip(2); // item_protection_index
      bool has_mime = true;
      if (infe_version >= 2) {
        const auto item_type = ir.bytes(4);
        has_mime = item_type.size() == 4 && load_u32(item_type.data()) == ATOM('m', 'i', 'm', 'e');
      }
      std::string name = readCString(ir);
      std::string mime = has_mime ? readCString(ir) : std::string {};
      if (item_id == 0) continue;
      MetaItem& item = metaItem(item_id);
      item.name = std::move(name);
      item.mime = std::move(mime);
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
        MetaItem& item = metaItem(item_id);
        item.offset = first_offset;
        item.length = first_len;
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
      SampleSource source(*ct, random_.size());
      for (Sample sample; source.next(sample);) {
        if (sample.size < 2 || sample.size > 64 * 1024) continue;
        std::vector<uint8_t> data(sample.size);
        if (!random_.read(static_cast<size_t>(sample.offset()), data.data(), data.size())) continue;
        const size_t length = std::min<size_t>(load_u16_be(data.data()), data.size() - 2);
        const auto text = std::span<const uint8_t>(data).subspan(2, length);
        std::string title;
        if (text.size() >= 2 && text[0] == 0xFE && text[1] == 0xFF)
          title = utf16BeToUtf8(text.subspan(2));
        else
          title.assign(reinterpret_cast<const char*>(text.data()), text.size());
        if (title.empty()) continue; // an untitled stretch between chapters
        const int64_t start = toNanoseconds(sample.pts(), ct->timescale) / 1000;
        const int64_t end = toNanoseconds(sample.ptsEnd(), ct->timescale) / 1000;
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

    BodyStorage body_storage;
    const std::span<const uint8_t> body = readBoxBody(pos, static_cast<size_t>(size), body_storage);
    if (fatal_ || body.empty()) return;

    // A freeform `----` item names itself: `mean` (whose namespace -- com.apple.iTunes for
    // everything read here), `name`, then `data`.
    std::string_view freeform_name;
    ByteReader r(body);
    uint32_t box_type = 0;
    std::span<const uint8_t> payload;
    while (nextBox(r, box_type, payload)) {
      if (atom == ATOM('-', '-', '-', '-')) {
        // `name` is a full box: version and flags, then the name in UTF-8.
        if (box_type == ATOM('n', 'a', 'm', 'e') && payload.size() > 4) {
          freeform_name = std::string_view(reinterpret_cast<const char*>(payload.data() + 4), payload.size() - 4);
        } else if (box_type == ATOM('d', 'a', 't', 'a')) {
          applyFreeformItem(freeform_name, payload, targetMetadata());
        }
      } else if (box_type == ATOM('d', 'a', 't', 'a')) {
        applyMetadataItem(atom, payload, targetMetadata());
      }
    }
  }

  // QuickTime's own form, directly under `udta`: a 16-bit byte count and a
  // 16-bit language code, then the text itself.
  void parseQuickTimeUdtaText(const Key& key, size_t pos, uint64_t size) {
    constexpr uint64_t MAX_ITEM_SIZE = 64u * 1024;
    if (size < 4 || size > MAX_ITEM_SIZE) return;

    BodyStorage body_storage;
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
    uint32_t found = 0;
    const auto takeFormat = [&](uint32_t type, size_t body, size_t size) {
      if (type != ATOM('f', 'r', 'm', 'a')) return true;
      uint8_t format[4];
      if (size >= 4 && random_.read(body, format, 4)) found = load_u32(format);
      return false;
    };
    walkBoxes(start, end, [&](uint32_t type, size_t body, size_t size) {
      if (type != ATOM('s', 'i', 'n', 'f')) return takeFormat(type, body, size);
      walkBoxes(body, body + size, takeFormat);
      return found == 0;
    });
    return found;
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

  void detectVc3Profile(BMFFTrack& t) {
    MediaFormat& format = t.track.format;
    if (format.codec_id != OM_CODEC_VC3 || format.profile != OM_PROFILE_NONE) return;
    Sample first;
    if (!SampleSource(t, random_.size()).next(first) || first.crypto >= 0) return;
    std::array<uint8_t, 0x2C> header {};
    if (first.size < header.size() ||
        !random_.read(static_cast<size_t>(first.offset()), header)) {
      return;
    }
    if (header[0] != 0x00 || header[1] != 0x00 || header[2] != 0x02 || header[3] != 0x80) return;
    const uint32_t cid = (uint32_t(header[0x28]) << 24) | (uint32_t(header[0x29]) << 16) |
                         (uint32_t(header[0x2A]) << 8) | uint32_t(header[0x2B]);
    format.profile = vc3Profile(cid);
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
