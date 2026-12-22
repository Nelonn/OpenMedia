#include <streaming/segment_demuxer.hpp>

#include <algorithm>
#include <array>
#include <adts.hpp>
#include <bmff_fragment.hpp>
#include <cctype>
#include <cstddef>
#include <map>
#include <mpegts.hpp>
#include <openmedia/io.hpp>
#include <openmedia/metadata_keys.hpp>
#include <optional>
#include <utility>
#include <util/io_util.hpp>
#include <util/timescale.hpp>
#include <vector>

namespace openmedia {
namespace {

// Naming a segment builds its URL, so this is what an append matching nothing costs.
constexpr uint64_t RECOGNITION_WINDOW = 64;

// A run of segments without samples means the addressing is wrong, not one segment.
constexpr int MAX_EMPTY_SEGMENTS = 8;

// Gaps and undecryptable segments cost no read, so they are not empty ones; but an index
// announcing only gaps would otherwise be walked for ever.
constexpr uint64_t MAX_SKIPPED_SEGMENTS = 4096;

// Small enough that a 4K segment's first picture does not wait on megabytes, large enough
// not to be a syscall per transport packet.
constexpr size_t PULL_CHUNK = 64u << 10;

// What a seek may hold while it looks for its sync sample: well over a GOP of 4K video,
// and only reached when a stream never names one.
constexpr size_t MAX_LANDING_BYTES = 128u << 20;

auto percentDecode(std::string_view text) -> std::string {
  auto hex = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '%' && i + 2 < text.size()) {
      const int hi = hex(text[i + 1]);
      const int lo = hex(text[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(text[i]);
  }
  return out;
}

// Whether `bytes` can be the first of a segment or an initialization section: a transport
// stream packet, packed audio, or an ISO BMFF box. Too little to tell counts as yes.
auto looksLikeSegmentStart(std::span<const uint8_t> bytes) -> bool {
  constexpr size_t TS_PACKET = 188;
  if (bytes.size() < 8) return true;
  if (bytes[0] == 0x47) return bytes.size() < TS_PACKET || looksLikeMpegTs(bytes);
  if (bytes[0] == 'I' && bytes[1] == 'D' && bytes[2] == '3') return true; // HLS packed audio
  if (looksLikeAdts(bytes)) return true;

  const uint32_t size = (static_cast<uint32_t>(bytes[0]) << 24) |
                        (static_cast<uint32_t>(bytes[1]) << 16) |
                        (static_cast<uint32_t>(bytes[2]) << 8) | bytes[3];
  if (size > 1 && size < 8) return false; // 1 announces a 64-bit size; 0 runs to the end
  static constexpr std::array<std::string_view, 12> FIRST_BOXES = {
      "ftyp", "styp", "moov", "moof", "sidx", "ssix", "emsg", "prft", "free", "skip", "uuid", "mdat"};
  const std::string_view type(reinterpret_cast<const char*>(bytes.data() + 4), 4);
  return std::ranges::find(FIRST_BOXES, type) != FIRST_BOXES.end();
}

auto urlToLocalPath(std::string_view url) -> std::string {
  std::string_view path = url;
  if (path.starts_with("file://")) {
    path.remove_prefix(7);
    // Both `file:///C:/x` and `file://C:/x` are written in the wild, and the slash
    // in front of a drive letter is not part of the path.
    if (path.size() >= 3 && path[0] == '/' && path[2] == ':') path.remove_prefix(1);
  }
  const size_t cut = path.find_first_of("?#");
  if (cut != std::string_view::npos) path = path.substr(0, cut);
  return percentDecode(path);
}

class SegmentDemuxer final : public SegmentedDemuxer {
  struct Stream {
    const SegmentTrack* track = nullptr;
    size_t alternative = 0;
    std::unique_ptr<SegmentReader> reader;

    // Reader track index to the index this demuxer publishes it under. Nothing in
    // the format says an alternative carries only one track, so it is explicit.
    std::vector<int32_t> public_tracks;

    bool needs_init = true;
    bool finished = false;
    uint64_t read_ordinal = 0; // the media segment the reader is on
    // The HLS key belonging to the segment currently held by reader.
    std::string sample_key_uri;

    // So a playlist replacing it part-way through is noticed and the reader rebuilt.
    std::optional<SegmentRequest> loaded_init;

    // Part-way through `read_ordinal` and waiting for the rest. Its bytes are not
    // held here: they went straight into the reader.
    bool streaming = false;
    // Where the streamed segment is read from, when StreamOptions named somewhere
    // rather than the caller pushing its pieces in.
    std::unique_ptr<InputStream> pulling;
    // The decode time last handed out, which is where whatever is missing must come
    // at or after.
    int64_t last_read_ns = INT64_MIN;

    std::optional<std::vector<uint8_t>> init_inbox;
    // Which initialization section `init_inbox` holds. A seek can move the stream to where
    // another one is wanted, and bytes handed over for one are no answer for the other.
    std::optional<SegmentRequest> init_inbox_request;
    bool init_complete = false;

    void dropInit() {
      init_inbox.reset();
      init_inbox_request.reset();
      init_complete = false;
    }

    // Half a segment is worth holding: the reader reads what there is while the rest arrives.
    struct Held {
      std::vector<uint8_t> bytes;
      bool complete = true;
    };
    std::map<uint64_t, Held> inbox;
    size_t buffered_bytes = 0;

    void hold(uint64_t ordinal, std::vector<uint8_t> bytes, bool complete) {
      buffered_bytes += bytes.size();
      if (const auto previous = inbox.find(ordinal); previous != inbox.end()) {
        buffered_bytes -= previous->second.bytes.size();
      }
      inbox.insert_or_assign(ordinal, Held {std::move(bytes), complete});
    }

    void appendHeld(uint64_t ordinal, std::span<const uint8_t> more, bool last) {
      Held& held = inbox[ordinal];
      held.bytes.insert(held.bytes.end(), more.begin(), more.end());
      held.complete = last;
      buffered_bytes += more.size();
    }

    auto takeHeld(uint64_t ordinal) -> std::optional<Held> {
      const auto found = inbox.find(ordinal);
      if (found == inbox.end()) return std::nullopt;
      Held held = std::move(found->second);
      buffered_bytes -= held.bytes.size();
      inbox.erase(found);
      return held;
    }

    void dropHeld() {
      inbox.clear();
      buffered_bytes = 0;
    }

    // Keeps whole segments from `ordinal` on. A partial one goes: the rest of its pieces
    // were bound for a reader that has since been flushed.
    void keepHeldFrom(uint64_t ordinal) {
      for (auto it = inbox.begin(); it != inbox.end();) {
        if (it->first >= ordinal && it->second.complete) {
          ++it;
          continue;
        }
        buffered_bytes -= it->second.bytes.size();
        it = inbox.erase(it);
      }
    }
    auto index() const -> const SegmentIndex& { return *track->alternatives[alternative]; }

    // Where the last delivery was recognised. A segment read in pieces arrives as hundreds of
    // them, and naming each candidate to compare against means building its URL.
    struct Located {
      SegmentRequest request;
      uint64_t ordinal = 0;
      bool encrypted = false;
    };
    std::optional<Located> located;
  };

  SegmentSource source_;
  StreamOptions options_;
  std::vector<Stream> streams_;
  // Per discontinuity domain, for SegmentSource::shared_clock. Kept across seeks and switches:
  // that is what keeps a segment read twice at the same timestamps. Nodes, not values, since
  // readers hold on to the one their segment belongs to.
  std::map<uint64_t, ClockAnchor> anchors_;
  std::vector<Track> tracks_;
  Dictionary metadata_;
  bool ready_ = false;

public:
  auto open(std::unique_ptr<InputStream>) -> OMError override {
    // This demuxer needs a described presentation and a way to name segments, which
    // is more than a byte stream carries; the DASH and HLS entry points take one.
    return OM_FORMAT_NOT_SUPPORTED;
  }

  auto start(SegmentSource source, const StreamOptions& options) -> OMError {
    source_ = std::move(source);
    options_ = options;

    for (const SegmentTrack* track : selectTracks()) {
      Stream stream;
      stream.track = track;
      stream.alternative = chooseAlternative(*track);

      // Without an initialization section only the bytes say MPEG-TS, ADTS or self-contained
      // fMP4. This stands in until the first segment: an unprimed reader holds no packet.
      stream.reader = track->alternatives[stream.alternative]->initSegment()
                          ? createFragmentedMP4Reader()
                          : createMpegTsReader();
      if (!stream.reader) return OM_COMMON_OUT_OF_MEMORY;

      // Joining a live playlist at its edge rather than whatever is left in the window.
      if (source_.start_offset_ns > 0) {
        const SegmentIndex& index = *track->alternatives[stream.alternative];
        stream.read_ordinal =
            index.ordinalForTime(nsToScale(source_.start_offset_ns, index.timescale()));
      }
      streams_.push_back(std::move(stream));
    }

    if (streams_.empty()) return OM_FORMAT_NO_STREAMS;

    // A fetch function means the caller is content to block, so tracks() can be
    // populated on return the way every other demuxer behaves.
    if (options_.fetch || options_.stream_fetch) {
      for (Stream& stream : streams_) {
        const OMError error = ensureInit(stream);
        if (error != OM_SUCCESS) return error;
      }
      return publishTracks();
    }
    return OM_SUCCESS;
  }

  void close() override {
    streams_.clear();
    anchors_.clear();
    tracks_.clear();
    metadata_ = Dictionary();
    source_ = SegmentSource();
    ready_ = false;
    landing_ = Landing {};
    held_.clear();
    landed_pos_ = 0;
    trim_until_ns_.clear();
    trims_pending_ = 0;
  }

  auto tracks() const -> const std::vector<Track>& override { return tracks_; }
  auto metadata() const -> const Dictionary& override { return metadata_; }
  auto isReady() const -> bool override { return ready_; }

  // --- What the caller downloads ---------------------------------------------

  auto upcomingSegments(size_t max_count) const -> std::vector<SegmentPlan> override {
    std::vector<SegmentPlan> plans;
    if (max_count == 0 || streams_.empty()) return plans;

    // Initialization segments block everything behind them, so they come first in stream order.
    for (size_t i = 0; i < streams_.size(); ++i) {
      const Stream& stream = streams_[i];
      // Read to its end: nothing further will be decoded against anything.
      if (stream.finished) continue;
      const auto request = initWantedBy(stream);
      if (!request) continue;
      // Already in hand or still arriving.
      if (stream.init_inbox && stream.init_inbox_request == request) continue;
      SegmentPlan plan;
      plan.request = *request;
      plan.track_index = firstTrackOf(i);
      plan.initialization = true;
      plans.push_back(std::move(plan));
      if (plans.size() >= max_count) return plans;
    }

    // Beyond that, the segment wanted soonest is whichever starts earliest, which
    // is also the order that keeps every track's buffer growing at the same rate.
    std::vector<SegmentPlan> candidates;
    for (size_t i = 0; i < streams_.size(); ++i) {
      const Stream& stream = streams_[i];
      if (stream.finished) continue;
      const SegmentIndex& index = stream.index();
      const auto bound = index.segmentCount();

      uint64_t ordinal = stream.read_ordinal;
      for (size_t taken = 0; taken < max_count; ++ordinal) {
        if (bound && ordinal >= *bound) break;
        if (stream.inbox.contains(ordinal)) continue; // already in hand
        // Being read as it arrives, so asking again would download it twice.
        if (stream.streaming && ordinal == stream.read_ordinal) continue;
        const auto segment = index.segmentAt(ordinal);
        if (!segment) break;
        // Announced but not published: asking for it would be asking for a download
        // that cannot succeed, over and over.
        if (segment->gap) continue;

        SegmentPlan plan;
        plan.request = segment->request;
        plan.track_index = firstTrackOf(i);
        plan.start_time_ns = scaleToNs(segment->time, index.timescale());
        plan.duration_ns = scaleToNs(static_cast<int64_t>(segment->duration), index.timescale());
        plan.program_date_time_ms = segment->program_date_time_ms;
        candidates.push_back(std::move(plan));
        ++taken;
      }
    }

    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const SegmentPlan& a, const SegmentPlan& b) {
                       return a.start_time_ns < b.start_time_ns;
                     });
    for (SegmentPlan& plan : candidates) {
      if (plans.size() >= max_count) break;
      plans.push_back(std::move(plan));
    }
    return plans;
  }

  auto appendSegment(const SegmentRequest& request, std::vector<uint8_t>&& bytes)
      -> OMError override {
    if (bytes.empty()) return OM_COMMON_INVALID_ARGUMENT;

    // Every stream wanting it: renditions often share a `moov`, and the others would wait for
    // bytes already delivered.
    bool is_init = false;
    for (Stream& stream : streams_) {
      const auto init = initWantedBy(stream);
      if (!init || !(*init == request)) continue;
      is_init = true;
      dropStaleInit(stream);
      if (stream.init_inbox && !stream.init_complete) return OM_COMMON_INVALID_ARGUMENT;
      stream.init_inbox = bytes;
      stream.init_inbox_request = request;
      stream.init_complete = true;
    }
    if (is_init) {
      settleInitsIfComplete();
      return OM_SUCCESS;
    }

    for (Stream& stream : streams_) {
      const auto found = locate(stream, request);
      if (!found) continue;
      const uint64_t ordinal = found->ordinal;
      // One request, one delivery: the pieces still coming would have nowhere to go.
      if (isPartlyDelivered(stream, ordinal)) return OM_COMMON_INVALID_ARGUMENT;
      // Full is not unwanted: dropping these silently would leave the caller
      // waiting forever for a segment it believes it delivered.
      if (!admits(stream, ordinal, bytes.size())) return OM_COMMON_OVERFLOW;
      stream.hold(ordinal, std::move(bytes), /*complete=*/true);
      // These may be the bytes a stream with no initialization section was
      // waiting on to describe itself.
      if (stream.needs_init) settleInitsIfComplete();
      return OM_SUCCESS;
    }

    // Seeked past, or switched away from. The caller cannot always know that in
    // time, so dropping the bytes is the whole of the correct response.
    return OM_SUCCESS;
  }

  auto appendSegmentChunk(const SegmentRequest& request, std::span<const uint8_t> bytes,
                          bool last) -> OMError override {
    bool is_init = false;
    bool init_done = false;
    for (Stream& stream : streams_) {
      const auto init = initWantedBy(stream);
      if (!init || !(*init == request)) continue;
      is_init = true;
      dropStaleInit(stream);
      if (stream.init_complete) return OM_COMMON_INVALID_ARGUMENT;
      if (!stream.init_inbox) {
        // What a seek cut off carries on mid-section; a fresh delivery starts with a box.
        if (!looksLikeSegmentStart(bytes)) continue;
        stream.init_inbox.emplace();
        stream.init_inbox_request = request;
      }
      stream.init_inbox->insert(stream.init_inbox->end(), bytes.begin(), bytes.end());
      // Half an initialization segment is nothing to read: it is where the track
      // list comes from, and half a track list is not one.
      if (!last) continue;
      stream.init_complete = true;
      init_done = true;
    }
    if (is_init) {
      if (init_done) settleInitsIfComplete();
      return OM_SUCCESS;
    }

    for (Stream& stream : streams_) {
      const auto found = locate(stream, request);
      if (!found) continue;
      const uint64_t ordinal = found->ordinal;

      // A cipher over the whole segment has no answer for part of one, so it accumulates here,
      // before the streaming branch. Ciphertext says nothing about where in a segment it is,
      // so an abandoned download's remainder cannot be told from a fresh one here.
      if (found->encrypted) {
        if (!admits(stream, ordinal, bytes.size())) return OM_COMMON_OVERFLOW;
        stream.appendHeld(ordinal, bytes, last);
        return OM_SUCCESS;
      }

      if (stream.streaming && ordinal == stream.read_ordinal) {
        if (const OMError fed = stream.reader->feedSegment(bytes); fed != OM_SUCCESS) {
          return fed;
        }
        // These may be the bytes a stream with no initialization section was
        // waiting on to describe itself.
        if (stream.needs_init) settleInitsIfComplete();
        if (last) return closeStreamed(stream);
        return OM_SUCCESS;
      }

      const auto held = stream.inbox.find(ordinal);
      if (held != stream.inbox.end() && held->second.complete) {
        return OM_COMMON_INVALID_ARGUMENT; // delivered whole already
      }
      // Nothing of it in hand, so this piece opens a delivery -- unless it is what a download
      // abandoned by a seek or a switch carries on with, which is the middle of a segment.
      // Taken for a fresh one it would be read with its head missing, and never asked for again.
      if (held == stream.inbox.end() && !looksLikeSegmentStart(bytes)) return OM_SUCCESS;
      // Not reached yet, so the pieces accumulate; the reader picks up however
      // much has turned up once this track gets there.
      if (!admits(stream, ordinal, bytes.size())) return OM_COMMON_OVERFLOW;
      stream.appendHeld(ordinal, bytes, last);
      if (stream.needs_init) settleInitsIfComplete();
      return OM_SUCCESS;
    }
    return OM_SUCCESS;
  }

  // Which of the segments this stream is about to read `request` names, if any.
  static auto locate(Stream& stream, const SegmentRequest& request)
      -> std::optional<Stream::Located> {
    const uint64_t from = stream.read_ordinal;
    if (const auto& seen = stream.located; seen && seen->ordinal >= from &&
                                           seen->ordinal < from + RECOGNITION_WINDOW &&
                                           seen->request == request) {
      return seen;
    }
    const SegmentIndex& index = stream.index();
    const auto bound = index.segmentCount();
    for (uint64_t ordinal = from; ordinal < from + RECOGNITION_WINDOW; ++ordinal) {
      if (bound && ordinal >= *bound) break;
      auto segment = index.segmentAt(ordinal);
      if (!segment) break;
      if (!(segment->request == request)) continue;
      stream.located = Stream::Located {std::move(segment->request), ordinal,
                                        segment->encryption != nullptr};
      return stream.located;
    }
    return std::nullopt;
  }

  auto bufferedDurationNs(int32_t track_index) const -> int64_t override {
    const Stream* stream = streamOfTrack(track_index);
    if (!stream) return -1;

    // Only what can be read without anything more arriving: what the reader has, and the
    // segments held in an unbroken run from where it is. A seek keeps what was prefetched
    // beyond where it lands, and with the segment it landed on missing none of that can be
    // read -- counted, it told a downloader throttling on this figure that the track was
    // full while reading waited on a segment nobody was going to fetch.
    int64_t total = stream->reader->remainingDurationNs();
    const SegmentIndex& index = stream->index();
    // A segment being read piece by piece is the reader's already, and never in the inbox.
    uint64_t ordinal = stream->read_ordinal + (stream->streaming ? 1 : 0);
    for (auto held = stream->inbox.lower_bound(ordinal); held != stream->inbox.end();
         ++held, ++ordinal) {
      // Announced gaps are stepped over when read, so they break nothing.
      for (; ordinal < held->first; ++ordinal) {
        const auto missing = index.segmentAt(ordinal);
        if (!missing || !missing->gap) return total;
      }
      const auto span = index.spanAt(ordinal);
      if (!span) continue;
      total += scaleToNs(static_cast<int64_t>(span->duration), index.timescale());
    }
    return total;
  }

  auto representations() const -> std::vector<RepresentationInfo> override {
    std::vector<RepresentationInfo> infos;
    for (size_t i = 0; i < streams_.size(); ++i) {
      const Stream& stream = streams_[i];
      for (size_t a = 0; a < stream.track->alternatives.size(); ++a) {
        const SegmentIndex& index = *stream.track->alternatives[a];
        infos.push_back({firstTrackOf(i), std::string(index.id()), std::string(index.codecs()),
                         index.bandwidth(), index.width(), index.height(),
                         a == stream.alternative});
      }
    }
    return infos;
  }

  auto selectRepresentation(int32_t track_index, std::string_view id) -> OMError override {
    Stream* stream = streamOfTrack(track_index);
    if (!stream) return OM_FORMAT_STREAM_NOT_FOUND;

    const auto& alternatives = stream->track->alternatives;
    const auto found =
        std::find_if(alternatives.begin(), alternatives.end(),
                     [&](const std::unique_ptr<SegmentIndex>& candidate) {
                       return candidate->id() == id;
                     });
    if (found == alternatives.end()) return OM_COMMON_INVALID_ARGUMENT;

    const size_t chosen = static_cast<size_t>(found - alternatives.begin());
    if (chosen == stream->alternative) return OM_SUCCESS;

    // By start time, since alternatives number segments independently. Resuming from the time
    // being read would land inside a delivered segment and repeat its packets.
    const auto boundary = stream->index().spanAt(stream->read_ordinal);
    const int64_t resume_ns =
        boundary ? scaleToNs(boundary->time, stream->index().timescale()) : -1;

    // What is buffered decodes against the old initialization segment.
    stream->alternative = chosen;
    stream->located.reset();
    stream->dropHeld();
    stream->dropInit();
    stream->needs_init = true;
    stream->loaded_init.reset();
    stream->finished = false;
    stream->streaming = false;
    stream->pulling.reset();
    stream->last_read_ns = INT64_MIN;
    stream->sample_key_uri.clear();
    stream->reader->flushSegments();

    const SegmentIndex& index = stream->index();
    if (resume_ns >= 0) {
      stream->read_ordinal = index.ordinalForTime(nsToScale(resume_ns, index.timescale()));
    } else {
      // The old alternative was read to its end, and a switch is not a reason to
      // play anything over again.
      stream->read_ordinal = index.segmentCount().value_or(0);
    }
    ready_ = false;
    return OM_SUCCESS;
  }

  // --- Demuxing ---------------------------------------------------------------

  auto readPacket() -> Result<Packet, OMError> override {
    if (streams_.empty()) return Err(OM_COMMON_NOT_INITIALIZED);
    if (landing_.active) {
      const OMError error = land();
      // Still undecided: what is held is not to be handed out yet.
      if (landing_.active || (error != OM_SUCCESS && held_.empty())) return Err(error);
    }

    // What a seek read ahead to decide where to start, before anything new.
    while (landed_pos_ < held_.size()) {
      Packet packet = std::move(held_[landed_pos_++]);
      if (landed_pos_ == held_.size()) {
        held_.clear(); // keeps its capacity for the next seek
        landed_pos_ = 0;
      }
      if (keepAfterSeek(packet)) return Ok(std::move(packet));
    }

    for (;;) {
      auto packet = readInterleaved();
      if (packet.isErr() || trims_pending_ == 0 || keepAfterSeek(packet.unwrap())) return packet;
    }
  }

  auto seek(int32_t stream_idx, int64_t timestamp, SeekMode mode) -> OMError override {
    if (streams_.empty()) return OM_COMMON_NOT_INITIALIZED;
    if (timestamp < 0) return OM_COMMON_INVALID_ARGUMENT;
    if (stream_idx >= static_cast<int32_t>(tracks_.size())) return OM_FORMAT_STREAM_NOT_FOUND;

    // Nanoseconds of presentation time is the one thing every stream can be
    // positioned by: each has its own timescale and presentation offset.
    int64_t target_ns = 0;
    if (stream_idx < 0) {
      target_ns = timestamp * INT64_C(1'000);
    } else {
      // In the track's time base, not the unit the manifest counted segments in; for HLS they
      // never agree.
      if (tracks_[static_cast<size_t>(stream_idx)].time_base.den <= 0) {
        return OM_FORMAT_INVALID_TIMESTAMP;
      }
      target_ns = toNs(timestamp, tracks_[static_cast<size_t>(stream_idx)].time_base);
    }

    // Where the cut lands is decided by the reference track's sync samples, and can be anywhere
    // from the start of its segment on. Other tracks' segments need not line up with that one,
    // so they start from the segment holding the earliest possible cut, or their first
    // packets could come after the picture they belong with.
    const int32_t reference = tracks_.empty() ? -1 : chooseReference();
    const Stream* reference_stream = reference >= 0 ? streamOfTrack(reference) : nullptr;
    std::optional<uint64_t> reference_ordinal;
    int64_t others_ns = target_ns;
    if (reference_stream) {
      const SegmentIndex& index = reference_stream->index();
      reference_ordinal = index.ordinalForTime(nsToScale(target_ns, index.timescale()));
      if (mode != SeekMode::NEXT_SYNC && mode != SeekMode::DONT_SYNC) {
        const auto span = index.spanAt(*reference_ordinal);
        if (span) others_ns = std::min(target_ns, scaleToNs(span->time, index.timescale()));
      }
    }
    positionStreams(reference_stream, reference_ordinal, others_ns);

    // A manifest addresses only segments, and a segment is often several GOPs long: starting
    // at its first sample put playback up to a whole segment early. Where inside it to start
    // is settled by reading, on the next readPacket().
    held_.clear();
    landed_pos_ = 0;
    trims_pending_ = 0;
    landing_ = Landing {};
    landing_.active = true;
    landing_.target_ns = target_ns;
    landing_.mode = mode;
    if (reference >= 0) landing_.reference = reference;
    landing_.reference_ordinal = reference_ordinal;
    return OM_SUCCESS;
  }

private:
  // Puts the reference stream at `reference_ordinal` and every other at the segment holding
  // `others_ns`, with nothing of where they were left behind.
  void positionStreams(const Stream* reference_stream, std::optional<uint64_t> reference_ordinal,
                       int64_t others_ns) {
    for (Stream& stream : streams_) {
      const SegmentIndex& index = stream.index();
      stream.reader->flushSegments();
      stream.finished = false;
      // What was half-read belonged to where the reader was. The pieces of it still coming
      // carry on mid-segment, which appendSegmentChunk() recognises and drops.
      stream.streaming = false;
      stream.pulling.reset();
      stream.last_read_ns = INT64_MIN;
      stream.sample_key_uri.clear();
      stream.read_ordinal = &stream == reference_stream && reference_ordinal
                                ? *reference_ordinal
                                : index.ordinalForTime(nsToScale(others_ns, index.timescale()));
      // A seek forward within what has been prefetched costs no download.
      stream.keepHeldFrom(stream.read_ordinal);
      // An initialization section handed over for where the stream was is not the one
      // in force where it is now.
      dropStaleInit(stream);
    }
  }

  // A seek still finding, among the packets of the segment it landed in, the one to start
  // at. The packets themselves are in `held_`, in the order they will be handed out.
  struct Landing {
    bool active = false;
    int64_t target_ns = 0;
    SeekMode mode = SeekMode::PREVIOUS_SYNC;
    // The track whose sync samples decide: video when there is any, since audio can start
    // anywhere and a picture cannot. -2 until the tracks are known.
    int32_t reference = -2;
    size_t held_bytes = 0;
    // Sync samples of `reference` within `held_`: the last at or before the target and the
    // first at or after it.
    size_t prev = SIZE_MAX;
    int64_t prev_ns = INT64_MIN;
    size_t next = SIZE_MAX;
    int64_t next_ns = 0;
    bool past = false;         // nothing still to come can be a better `prev`
    bool prev_closest = false; // nothing still to come is nearer the target than `prev`
    // The segment the reference stream started from, when known at the seek, and how many
    // times the landing has stepped back a segment to find a sync sample before the target.
    std::optional<uint64_t> reference_ordinal;
    int backoffs = 0;
  };

  // A segment need not open with a sync sample (HLS without EXT-X-INDEPENDENT-SEGMENTS, DASH
  // with startWithSAP 0), so the one before the target can be in an earlier segment. Stepping
  // back is bounded: a stream with no sync samples at all must still land somewhere.
  static constexpr int MAX_LANDING_BACKOFFS = 4;

  auto wantsEarlierSync() const -> bool {
    const Landing& l = landing_;
    if (l.prev != SIZE_MAX || l.backoffs >= MAX_LANDING_BACKOFFS) return false;
    switch (l.mode) {
      case SeekMode::PREVIOUS_SYNC: return true;
      // Unless the one after is exactly on the target, one before may well be nearer.
      case SeekMode::CLOSEST_SYNC: return l.next == SIZE_MAX || l.next_ns != l.target_ns;
      case SeekMode::NEXT_SYNC:
      case SeekMode::DONT_SYNC: return false;
    }
    return false;
  }

  // Starts the landing over from the segment before the one the reference stream began in.
  // False where there is none.
  auto stepLandingBack() -> bool {
    Landing& l = landing_;
    const Stream* reference_stream = l.reference >= 0 ? streamOfTrack(l.reference) : nullptr;
    if (!reference_stream) return false;
    const SegmentIndex& index = reference_stream->index();
    const uint64_t from = l.reference_ordinal
                              ? *l.reference_ordinal
                              : index.ordinalForTime(nsToScale(l.target_ns, index.timescale()));
    if (from == 0) return false;

    const uint64_t ordinal = from - 1;
    const auto span = index.spanAt(ordinal);
    const int64_t start_ns = span ? scaleToNs(span->time, index.timescale()) : l.target_ns;
    positionStreams(reference_stream, ordinal, std::min(start_ns, l.target_ns));

    held_.clear();
    landed_pos_ = 0;
    l.held_bytes = 0;
    l.prev = SIZE_MAX;
    l.prev_ns = INT64_MIN;
    l.next = SIZE_MAX;
    l.next_ns = 0;
    l.past = false;
    l.prev_closest = false;
    l.reference_ordinal = ordinal;
    ++l.backoffs;
    return true;
  }

  static auto toNs(int64_t value, Rational time_base) -> int64_t {
    if (time_base.den <= 0) return value;
    const int64_t num = time_base.num > 0 ? time_base.num : 1;
    return rescaleTime(value * num, time_base.den, 1'000'000'000);
  }

  auto packetNs(const Packet& packet, int64_t value) const -> int64_t {
    const size_t track = static_cast<size_t>(packet.stream_index);
    return track < tracks_.size() ? toNs(value, tracks_[track].time_base) : value;
  }

  auto packetEndNs(const Packet& packet) const -> int64_t {
    const int64_t pts = packet.pts >= 0 ? packet.pts : packet.dts;
    return packetNs(packet, pts + std::max<int64_t>(packet.duration, 0));
  }

  auto chooseReference() const -> int32_t {
    for (const OMMediaType type : {OM_MEDIA_VIDEO, OM_MEDIA_AUDIO}) {
      for (size_t i = 0; i < tracks_.size(); ++i) {
        if (tracks_[i].format.type == type) return static_cast<int32_t>(i);
      }
    }
    return tracks_.empty() ? -1 : 0;
  }

  auto landingDecided() const -> bool {
    const Landing& l = landing_;
    switch (l.mode) {
      case SeekMode::PREVIOUS_SYNC: return l.past || l.next != SIZE_MAX;
      case SeekMode::NEXT_SYNC: return l.next != SIZE_MAX;
      case SeekMode::CLOSEST_SYNC: return l.next != SIZE_MAX || l.prev_closest;
      case SeekMode::DONT_SYNC: return l.past;
    }
    return true;
  }

  // Drops, in place, what can no longer be handed out: reference packets before `keep_from`,
  // other tracks' packets over by `cut_ns`. A landing so holds about one GOP at most.
  void compactLanding(size_t keep_from, int64_t cut_ns) {
    Landing& l = landing_;
    size_t kept = 0;
    size_t kept_bytes = 0;
    size_t prev = SIZE_MAX;
    size_t next = SIZE_MAX;
    for (size_t i = 0; i < held_.size(); ++i) {
      Packet& packet = held_[i];
      const bool reference = packet.stream_index == l.reference;
      if (reference ? i < keep_from : packetEndNs(packet) <= cut_ns) continue;
      if (l.prev == i) prev = kept;
      if (l.next == i) next = kept;
      kept_bytes += packet.bytes.size();
      if (kept != i) held_[kept] = std::move(packet);
      ++kept;
    }
    held_.resize(kept);
    l.prev = prev;
    l.next = next;
    l.held_bytes = kept_bytes;
  }

  void hold(Packet&& packet) {
    landing_.held_bytes += packet.bytes.size();
    held_.push_back(std::move(packet));
  }

  void observeLanding(Packet&& packet) {
    Landing& l = landing_;
    const bool reference = packet.stream_index == l.reference;

    if (l.mode == SeekMode::DONT_SYNC) {
      // Every track is cut at the target itself, sync sample or not.
      if (reference &&
          packetNs(packet, packet.dts >= 0 ? packet.dts : packet.pts) >= l.target_ns) {
        l.past = true;
      }
      if (packetEndNs(packet) > l.target_ns) hold(std::move(packet));
      return;
    }

    if (!reference) {
      // Wherever the cut ends up, it is at `prev` or after it.
      if (packetEndNs(packet) > l.prev_ns) hold(std::move(packet));
      return;
    }

    const int64_t pts_ns = packetNs(packet, packet.pts >= 0 ? packet.pts : packet.dts);
    const int64_t dts_ns = packetNs(packet, packet.dts >= 0 ? packet.dts : packet.pts);
    const bool sync = packet.is_keyframe;
    const size_t at = held_.size();
    hold(std::move(packet));

    if (sync && pts_ns >= l.target_ns && l.next == SIZE_MAX) {
      l.next = at;
      l.next_ns = pts_ns;
    }
    if (sync && pts_ns <= l.target_ns) {
      l.prev = at;
      l.prev_ns = pts_ns;
      // Nothing before a later starting point is ever handed out.
      if (at != 0) compactLanding(at, pts_ns);
    }
    // A sync sample is presented no earlier than it is decoded, so once decoding has passed
    // the target none still to come is at or before it. For CLOSEST, one further from the
    // target than `prev` is no better either.
    if (dts_ns > l.target_ns) l.past = true;
    if (l.prev != SIZE_MAX && dts_ns - l.target_ns > l.target_ns - l.prev_ns) {
      l.prev_closest = true;
    }
  }

  // Reads until it is clear where the seek lands, then leaves `held_` starting there.
  // Waiting for data keeps what was read, so the next call carries on.
  auto land() -> OMError {
    if (!ready_) {
      if (const OMError error = settleInits(); error != OM_SUCCESS) return error;
    }
    Landing& l = landing_;
    if (l.reference == -2) l.reference = chooseReference();

    OMError stopped = OM_SUCCESS;
    for (;;) {
      while (!landingDecided() && l.held_bytes < MAX_LANDING_BYTES) {
        auto packet = readInterleaved();
        if (packet.isErr()) {
          stopped = std::move(packet).unwrapErr();
          if (stopped == OM_IO_NOT_ENOUGH_DATA) return stopped;
          break; // the end, or a failure: land on what there is
        }
        observeLanding(std::move(packet).unwrap());
      }
      if (!wantsEarlierSync() || !stepLandingBack()) break;
      stopped = OM_SUCCESS;
    }

    // The chosen sync sample for the reference track; its presentation time for the rest.
    const bool has_prev = l.prev != SIZE_MAX;
    const bool has_next = l.next != SIZE_MAX;
    bool use_prev = has_prev;
    switch (l.mode) {
      case SeekMode::PREVIOUS_SYNC: use_prev = has_prev; break;
      case SeekMode::NEXT_SYNC: use_prev = !has_next && has_prev; break;
      case SeekMode::CLOSEST_SYNC:
        use_prev = has_prev && (!has_next || l.target_ns - l.prev_ns <= l.next_ns - l.target_ns);
        break;
      case SeekMode::DONT_SYNC: break;
    }

    int64_t cut_ns = INT64_MIN;
    if (l.mode == SeekMode::DONT_SYNC) {
      cut_ns = l.target_ns;
    } else if (use_prev || has_next) {
      cut_ns = use_prev ? l.prev_ns : l.next_ns;
      compactLanding(use_prev ? l.prev : l.next, cut_ns);
    }

    // Other tracks' packets still to come can start before the cut: interleaving is by
    // decode time, and a reordered picture is decoded ahead of when it is shown.
    trims_pending_ = 0;
    if (cut_ns != INT64_MIN) {
      trim_until_ns_.assign(tracks_.size(), cut_ns);
      trims_pending_ = trim_until_ns_.size();
      if (l.mode != SeekMode::DONT_SYNC && l.reference >= 0 &&
          static_cast<size_t>(l.reference) < trim_until_ns_.size()) {
        trim_until_ns_[static_cast<size_t>(l.reference)] = INT64_MIN;
        --trims_pending_;
      }
    }

    l.active = false;
    landed_pos_ = 0;
    return stopped;
  }

  // Drops what a seek cut off, until the track has passed the cut.
  auto keepAfterSeek(const Packet& packet) -> bool {
    if (trims_pending_ == 0) return true;
    const size_t track = static_cast<size_t>(packet.stream_index);
    if (track >= trim_until_ns_.size() || trim_until_ns_[track] == INT64_MIN) return true;
    if (packetEndNs(packet) <= trim_until_ns_[track]) return false;
    trim_until_ns_[track] = INT64_MIN; // past the cut: everything after is kept
    --trims_pending_;
    return true;
  }

  Landing landing_;
  // While landing, what has been read; after, what is still to be handed out from
  // `landed_pos_` on.
  std::vector<Packet> held_;
  size_t landed_pos_ = 0;
  std::vector<int64_t> trim_until_ns_;
  size_t trims_pending_ = 0; // tracks in `trim_until_ns_` not yet past their cut

  // The streams merged by decode time, with no regard to where a seek wanted to start.
  auto readInterleaved() -> Result<Packet, OMError> {
    if (!ready_) {
      const OMError error = settleInits();
      if (error != OM_SUCCESS) return Err(error);
    }

    // Every live stream must hold a packet before picking the earliest, or a late one reads as
    // ended. Waiting and failing are kept apart: a stream that waits must not overwrite another's
    // failure, or a segment failing for ever looks like a prefetch running behind.
    OMError starved = OM_SUCCESS;
    int64_t starved_at = INT64_MAX;
    OMError failed = OM_SUCCESS;

    for (Stream& stream : streams_) {
      if (stream.finished || !stream.reader->needsSegment()) continue;
      const OMError error = advance(stream);
      if (error == OM_SUCCESS) continue;
      if (error == OM_IO_NOT_ENOUGH_DATA) {
        if (starved == OM_SUCCESS) starved = error;
        starved_at = std::min(starved_at, pendingStartNs(stream));
        continue;
      }
      // The first failure, since later ones are as likely to be its consequence.
      if (failed == OM_SUCCESS) failed = error;
    }

    Stream* earliest = nullptr;
    int64_t earliest_dts = INT64_MAX;
    for (Stream& stream : streams_) {
      const int64_t dts = stream.reader->nextDecodeTimeNs();
      if (dts < earliest_dts) {
        earliest_dts = dts;
        earliest = &stream;
      }
    }

    // Waiting only holds things up when what is missing comes before what is ready; video
    // routinely lands ahead of its audio, and stalling on that would stutter on every prefetch
    // race. A failed stream holds nothing up, but is the answer once nothing is left.
    if (starved != OM_SUCCESS && starved_at <= earliest_dts) return Err(starved);
    if (!earliest || earliest_dts == INT64_MAX) {
      if (failed != OM_SUCCESS) return Err(failed);
      if (starved != OM_SUCCESS) return Err(starved);
      return Err(OM_FORMAT_END_OF_FILE);
    }

    // What this stream is still missing comes at or after this, so a stream part-way
    // through a segment holds up only the streams behind it.
    earliest->last_read_ns = earliest_dts;

    auto packet = earliest->reader->readPacket();
    if (packet.isErr()) return packet;

    Packet value = std::move(packet).unwrap();
    const size_t reader_track = static_cast<size_t>(value.stream_index);
    value.stream_index = reader_track < earliest->public_tracks.size()
                             ? earliest->public_tracks[reader_track]
                             : -1;
    if (value.stream_index < 0) return Err(OM_FORMAT_STREAM_NOT_FOUND);
    if (value.encryption && !earliest->sample_key_uri.empty()) {
      auto encryption = std::make_shared<SampleEncryption>(*value.encryption);
      encryption->key_uri = earliest->sample_key_uri;
      value.encryption = std::move(encryption);
    }
    return Ok(std::move(value));
  }

private:
  // Primary subtag only: `en` is what `en-US` is asking for.
  static auto sameLanguage(std::string_view a, std::string_view b) -> bool {
    const auto primary = [](std::string_view tag) {
      const size_t dash = tag.find('-');
      return dash == std::string_view::npos ? tag : tag.substr(0, dash);
    };
    const std::string_view left = primary(a);
    const std::string_view right = primary(b);
    return left.size() == right.size() &&
           std::equal(left.begin(), left.end(), right.begin(), [](char x, char y) {
             return std::tolower(static_cast<unsigned char>(x)) ==
                    std::tolower(static_cast<unsigned char>(y));
           });
  }

  // Everything read is also downloaded, so eight audio languages must not cost eight streams.
  // A track of unstated type is kept: in HLS only the initialization segment knows.
  auto selectTracks() const -> std::vector<const SegmentTrack*> {
    std::vector<const SegmentTrack*> chosen;
    for (const SegmentTrack& track : source_.tracks) {
      if (track.alternatives.empty()) continue;
      if (track.type == OM_MEDIA_SUBTITLE && !options_.with_subtitles) continue;
      chosen.push_back(&track);
    }
    if (options_.language.empty()) return chosen;

    // Only when on offer: dropping every audio track because none is French leaves silence.
    for (const OMMediaType type : {OM_MEDIA_AUDIO, OM_MEDIA_SUBTITLE}) {
      const bool offered = std::any_of(chosen.begin(), chosen.end(),
                                       [&](const SegmentTrack* track) {
                                         return track->type == type &&
                                                sameLanguage(track->language, options_.language);
                                       });
      if (!offered) continue;
      chosen.erase(std::remove_if(chosen.begin(), chosen.end(),
                                  [&](const SegmentTrack* track) {
                                    return track->type == type &&
                                           !sameLanguage(track->language, options_.language);
                                  }),
                   chosen.end());
    }
    return chosen;
  }

  auto chooseAlternative(const SegmentTrack& track) const -> size_t {
    // Sorted best-first by the source's builder. When nothing fits, the smallest is least bad.
    for (size_t i = 0; i < track.alternatives.size(); ++i) {
      const SegmentIndex& index = *track.alternatives[i];
      if (options_.max_bandwidth != 0 && index.bandwidth() > options_.max_bandwidth) continue;
      if (options_.max_width != 0 && index.width() > options_.max_width) continue;
      if (options_.max_height != 0 && index.height() > options_.max_height) continue;
      return i;
    }
    return track.alternatives.size() - 1;
  }

  auto firstTrackOf(size_t stream_index) const -> int32_t {
    const Stream& stream = streams_[stream_index];
    return stream.public_tracks.empty() ? -1 : stream.public_tracks.front();
  }

  auto fitsBudget(const Stream& stream, size_t more) const -> bool {
    return options_.max_buffered_bytes == 0 ||
           stream.buffered_bytes + more <= options_.max_buffered_bytes;
  }

  // Whether `more` bytes of segment `ordinal` are taken. The budget bounds what is held ahead
  // of the read position, so it never applies to the segment that position is at: a seek back
  // keeps what was prefetched beyond where it lands, and with the budget already spent on that
  // the one segment reading waits for would be refused for ever -- nothing drains until it is
  // in. Taking it costs one segment over the budget at most, since it is read out before the
  // next one becomes the segment being waited for.
  auto admits(const Stream& stream, uint64_t ordinal, size_t more) const -> bool {
    if (fitsBudget(stream, more)) return true;
    // Announced gaps are stepped over without being read, so the segment reading waits for is
    // the first past any of those.
    const SegmentIndex& index = stream.index();
    for (uint64_t before = stream.read_ordinal; before < ordinal; ++before) {
      const auto segment = index.segmentAt(before);
      if (!segment || !segment->gap) return false;
    }
    return true;
  }

  auto streamOfTrack(int32_t track_index) const -> const Stream* {
    for (const Stream& stream : streams_) {
      if (std::ranges::find(stream.public_tracks, track_index) != stream.public_tracks.end()) {
        return &stream;
      }
    }
    return nullptr;
  }

  auto streamOfTrack(int32_t track_index) -> Stream* {
    return const_cast<Stream*>(std::as_const(*this).streamOfTrack(track_index));
  }

  auto pendingStartNs(const Stream& stream) const -> int64_t {
    if (stream.needs_init) return INT64_MIN; // nothing can be read before this
    // Not the segment's start, which would stall every other track for a whole segment.
    if (stream.streaming && stream.last_read_ns != INT64_MIN) return stream.last_read_ns;
    const auto span = stream.index().spanAt(stream.read_ordinal);
    if (!span) return INT64_MAX;
    return scaleToNs(span->time, stream.index().timescale());
  }

  // Whether this ordinal's pieces are going in one at a time, so the whole of it
  // must not also be offered.
  static auto isPartlyDelivered(const Stream& stream, uint64_t ordinal) -> bool {
    if (stream.streaming && ordinal == stream.read_ordinal) return true;
    const auto held = stream.inbox.find(ordinal);
    return held != stream.inbox.end() && !held->second.complete;
  }

  // What was handed in, or else a fetch.
  auto obtain(const SegmentRequest& request, std::optional<std::vector<uint8_t>>& held)
      -> Result<std::vector<uint8_t>, OMError> {
    if (held) {
      std::vector<uint8_t> bytes = std::move(*held);
      held.reset();
      return Ok(std::move(bytes));
    }
    if (options_.fetch) return options_.fetch(request);
    // The track list comes out of these bytes, and half a track list is not one.
    if (options_.stream_fetch) {
      auto input = options_.stream_fetch(request);
      if (input.isErr()) return Err(std::move(input).unwrapErr());
      const std::unique_ptr<InputStream> source = std::move(input).unwrap();
      if (!source || !source->isValid()) return Err(OM_IO_OPEN_FAILED);
      std::vector<uint8_t> bytes = readAll(*source);
      if (bytes.empty()) return Err(OM_IO_NOT_ENOUGH_DATA);
      return Ok(std::move(bytes));
    }
    return Err(OM_IO_NOT_ENOUGH_DATA);
  }

  // --- Reading a segment as it arrives ----------------------------------------

  // Puts the reader at the start of a segment with however much is in hand. From
  // here the reader is mid-segment, so read_ordinal does not move until it ends.
  auto openStreamed(Stream& stream, const Segment& segment, std::span<const uint8_t> arrived)
      -> OMError {
    const SegmentIndex& index = stream.index();
    stream.reader->expectSegmentStart(timingOf(segment, index));
    if (const OMError opened = stream.reader->beginSegment(); opened != OM_SUCCESS) {
      return opened;
    }
    stream.streaming = true;
    stream.sample_key_uri.clear();
    if (arrived.empty()) return OM_SUCCESS;
    const OMError fed = stream.reader->feedSegment(arrived);
    // Left mid-segment with no way on, the stream would wait for the rest of a
    // segment nothing is going to finish.
    if (fed != OM_SUCCESS) closeStreamed(stream);
    return fed;
  }

  auto closeStreamed(Stream& stream) -> OMError {
    const OMError error = stream.reader->endSegment();
    stream.streaming = false;
    stream.pulling.reset();
    ++stream.read_ordinal;
    // A segment with nothing for this track -- including a download that stopped
    // before anything readable arrived -- is skipped, not failed.
    return error == OM_FORMAT_NO_STREAMS ? OM_SUCCESS : error;
  }

  // Stops once the reader holds a packet: the first picture costs one chunk, not the segment.
  auto pumpStreamed(Stream& stream) -> OMError {
    while (stream.reader->needsSegment()) {
      const size_t read = stream.pulling->read(pull_buffer_);
      if (read == 0) {
        // A socket returns what has arrived, so only isEOF() ends the segment; treating every
        // empty read as the end truncated what had not been sent yet.
        if (stream.pulling->isEOF()) return closeStreamed(stream);
        return OM_IO_NOT_ENOUGH_DATA;
      }
      const OMError fed = stream.reader->feedSegment(std::span(pull_buffer_).first(read));
      if (fed != OM_SUCCESS) {
        closeStreamed(stream);
        return fed;
      }
    }
    return OM_SUCCESS;
  }

  // Where a segment sits, and the clock relation its discontinuity domain shares with every
  // other track's segments in the same domain.
  auto timingOf(const Segment& segment, const SegmentIndex& index) -> SegmentTiming {
    SegmentTiming timing;
    timing.start_ns = scaleToNs(segment.time, index.timescale());
    timing.discontinuity = segment.discontinuity;
    if (source_.shared_clock) timing.anchor = &anchors_[segment.discontinuity_sequence];
    return timing;
  }

  // --- Initialization sections -------------------------------------------------

  // What the next segment decodes against, which a playlist may replace part-way through.
  // Nothing once the reader holds it, or where segments carry their own headers.
  auto initWantedBy(const Stream& stream) const -> std::optional<SegmentRequest> {
    const std::optional<SegmentRequest> wanted = stream.index().initAt(stream.read_ordinal);
    if (!wanted) return std::nullopt;
    if (stream.loaded_init && *stream.loaded_init == *wanted) return std::nullopt;
    return wanted;
  }

  // Forgets an initialization section in hand that the stream no longer wants: a seek moved
  // it to where another one is in force.
  void dropStaleInit(Stream& stream) const {
    if (!stream.init_inbox) return;
    const auto wanted = initWantedBy(stream);
    if (wanted && stream.init_inbox_request == wanted) return;
    stream.dropInit();
  }

  // A new reader every time: the new section may describe nothing like the old one.
  auto openInit(Stream& stream, const SegmentRequest& request, std::vector<uint8_t> bytes)
      -> OMError {
    auto reader = createFragmentedMP4Reader();
    if (!reader) return OM_COMMON_OUT_OF_MEMORY;
    if (const OMError error = reader->openInit(bytes); error != OM_SUCCESS) return error;

    stream.reader = std::move(reader);
    stream.loaded_init = request;
    stream.dropInit();
    stream.needs_init = false;
    return OM_SUCCESS;
  }

  auto ensureInit(Stream& stream) -> OMError {
    if (!stream.needs_init) return OM_SUCCESS;

    dropStaleInit(stream);
    if (const auto request = initWantedBy(stream)) {
      // Still arriving in pieces, and part of one describes nothing.
      if (stream.init_inbox && !stream.init_complete) return OM_IO_NOT_ENOUGH_DATA;
      auto bytes = obtain(*request, stream.init_inbox);
      if (bytes.isErr()) return std::move(bytes).unwrapErr();
      return openInit(stream, *request, std::move(bytes).unwrap());
    }
    return primeFromFirstSegment(stream);
  }

  // --- Protected segments ------------------------------------------------------

  // Without a key, ciphertext parsed anyway fails to look like any container, reporting
  // corruption instead of the one fact that matters.
  auto decryptSegment(const Segment& segment, std::vector<uint8_t> bytes)
      -> Result<std::vector<uint8_t>, OMError> {
    if (!segment.encryption) return Ok(std::move(bytes));
    // SAMPLE-AES protects samples inside a readable container. Its packet-level
    // encryption is reported by the reader; only AES-128 needs whole-segment work.
    if (!segment.encryption->whole_segment) return Ok(std::move(bytes));
    if (!options_.decrypt) return Err(OM_FORMAT_ENCRYPTED);

    auto plain = options_.decrypt(*segment.encryption, bytes);
    if (plain.isErr()) return plain;
    std::vector<uint8_t> out = std::move(plain).unwrap();
    if (out.empty()) return Err(OM_FORMAT_ENCRYPTED);
    return Ok(std::move(out));
  }

  // HLS declares SAMPLE-AES in the playlist, but a TS or ADTS reader cannot
  // describe protected samples. Do not hand their ciphertext to a decoder.
  static auto reportsSampleEncryption(const Segment& segment, const SegmentReader& reader) -> bool {
    if (!segment.encryption || segment.encryption->whole_segment) return true;
    const auto& tracks = reader.tracks();
    return !tracks.empty() && std::all_of(tracks.begin(), tracks.end(), [](const Track& track) {
      return track.metadata.getBool(ENCRYPTED);
    });
  }

  // --- Priming a stream from its own media --------------------------------------

  // One place decides, so the two callers priming a stream cannot disagree about the bytes.
  struct ReaderProbe {
    std::unique_ptr<SegmentReader> reader;
    // Whether the segment doubles as the header, so openInit() has to be given it
    // before the samples behind it in the same bytes are pushed.
    bool self_contained = false;
  };

  static auto probeReader(std::span<const uint8_t> bytes) -> ReaderProbe {
    if (looksLikeMpegTs(bytes)) return {createMpegTsReader(), false};
    if (looksLikeAdts(bytes)) return {createAdtsReader(), false};
    return {createFragmentedMP4Reader(), true};
  }

  auto primeFromFirstSegment(Stream& stream) -> OMError {
    for (int attempt = 0; attempt < MAX_EMPTY_SEGMENTS; ++attempt) {
      const SegmentIndex& index = stream.index();
      const auto segment = index.segmentAt(stream.read_ordinal);
      if (!segment) return OM_FORMAT_NO_STREAMS;

      if (stream.streaming) {
        if (!stream.reader->tracksDescribed()) return OM_IO_NOT_ENOUGH_DATA;
        // Settled out of a segment the reader is part-way through, so read_ordinal
        // stays put until that segment ends.
        stream.needs_init = false;
        return OM_SUCCESS;
      }

      // Nothing to prime from and nothing coming: step over it rather than report a
      // stream that cannot be described, which it can -- by the next segment.
      if (segment->gap) {
        ++stream.read_ordinal;
        continue;
      }

      // A transport stream describes itself from its first packets. Self-contained fMP4 needs
      // the whole `moov`, so it waits, and a segment to be deciphered cannot be read at all yet.
      if (const auto partial = stream.inbox.find(stream.read_ordinal);
          !segment->encryption && partial != stream.inbox.end() &&
          !partial->second.complete) {
        ReaderProbe probe = probeReader(partial->second.bytes);
        if (probe.self_contained) return OM_IO_NOT_ENOUGH_DATA;
        const std::optional<Stream::Held> held = stream.takeHeld(stream.read_ordinal);

        stream.reader = std::move(probe.reader);
        if (!stream.reader) return OM_COMMON_OUT_OF_MEMORY;
        if (const OMError opened = stream.reader->openInit({}); opened != OM_SUCCESS) {
          return opened;
        }
        if (const OMError error = openStreamed(stream, *segment, held->bytes);
            error != OM_SUCCESS) {
          return error;
        }
        if (!stream.reader->tracksDescribed()) return OM_IO_NOT_ENOUGH_DATA;
        stream.needs_init = false;
        return OM_SUCCESS;
      }

      std::optional<Stream::Held> inbox_held = stream.takeHeld(stream.read_ordinal);
      std::optional<std::vector<uint8_t>> held;
      if (inbox_held && inbox_held->complete) held = std::move(inbox_held->bytes);
      auto fetched = obtain(segment->request, held);
      if (fetched.isErr()) {
        // Put it back, so a fetch that failed or declined leaves the stream able to
        // try the same segment again.
        if (held) stream.hold(stream.read_ordinal, std::move(*held), /*complete=*/true);
        return std::move(fetched).unwrapErr();
      }

      auto plain = decryptSegment(*segment, std::move(fetched).unwrap());
      if (plain.isErr()) return std::move(plain).unwrapErr();
      std::vector<uint8_t> bytes = std::move(plain).unwrap();

      // A fresh reader: after a quality switch the new rendition may be laid out nothing like
      // the last, with another program and other stream identifiers.
      ReaderProbe probe = probeReader(bytes);
      stream.reader = std::move(probe.reader);
      if (!stream.reader) return OM_COMMON_OUT_OF_MEMORY;
      // Self-contained fMP4 reads its header out of the same bytes, hence given twice.
      const OMError opened = probe.self_contained ? stream.reader->openInit(bytes)
                                                  : stream.reader->openInit({});
      if (opened != OM_SUCCESS) return opened;
      if (!reportsSampleEncryption(*segment, *stream.reader)) return OM_FORMAT_ENCRYPTED;

      stream.reader->expectSegmentStart(timingOf(*segment, index));
      const OMError pushed = stream.reader->pushSegment(std::move(bytes));
      stream.sample_key_uri = segment->encryption ? segment->encryption->uri : std::string();
      ++stream.read_ordinal;
      if (pushed != OM_SUCCESS && pushed != OM_FORMAT_NO_STREAMS) return pushed;

      // Priming belongs to the stream, not one segment: one that described no track
      // leaves it unprimed, and the next is tried.
      if (!stream.reader->tracks().empty()) {
        stream.needs_init = false;
        return OM_SUCCESS;
      }
    }
    return OM_FORMAT_CORRUPTED;
  }

  // Written back in place so references into tracks() survive a quality switch. A switch that
  // would renumber tracks is refused: a caller holding track 1 could not learn its new meaning.
  auto publishTracks() -> OMError {
    std::vector<Track> next;
    Dictionary metadata;
    for (Stream& stream : streams_) {
      const SegmentIndex& index = stream.index();
      stream.public_tracks.clear();

      // Where a protected stream's `pssh` comes out; dropping it leaves no way to ask for a key.
      for (const auto& [key, value] : stream.reader->metadata()) {
        if (metadata.get(key) == nullptr) metadata.set(key, value);
      }

      for (const Track& reader_track : stream.reader->tracks()) {
        Track track = reader_track;
        // Timestamps come off `tfdt`/`trun`, so the unit is the init segment's, not the manifest's.
        const uint32_t media_timescale = stream.reader->timescaleOf(reader_track.index);
        track.index = static_cast<int32_t>(next.size());
        track.time_base = {1, static_cast<int32_t>(media_timescale)};
        if (track.bitrate == 0) track.bitrate = index.bandwidth();
        // Unstated when the parameter sets are in the segments; a caller may be sizing a window.
        if (track.format.type == OM_MEDIA_VIDEO && track.format.video.width == 0) {
          track.format.video.width = index.width();
          track.format.video.height = index.height();
        }
        if (track.format.type == OM_MEDIA_AUDIO && track.format.audio.channels == 0) {
          track.format.audio.channels = stream.track->channels;
        }
        // Where this track sits in the presentation, in the timestamps' own unit.
        track.start_time = rescaleTime(index.presentationTimeOffset(), index.timescale(),
                                       media_timescale);
        if (track.duration <= 0 && source_.duration_ns > 0) {
          track.duration = nsToScale(source_.duration_ns, media_timescale);
        }
        // Added, not overwritten: the media saying so itself is the better source.
        if (!stream.track->language.empty() && track.metadata.get(LANGUAGE) == nullptr) {
          track.metadata.setString(LANGUAGE, stream.track->language);
        }
        if (!stream.track->name.empty() && track.metadata.get(TITLE) == nullptr) {
          track.metadata.setString(TITLE, stream.track->name);
        }
        track.disposition = static_cast<OMDisposition>(
            static_cast<uint16_t>(track.disposition) |
            static_cast<uint16_t>(stream.track->disposition));
        // Otherwise a SAMPLE-AES TS track looks clear right up to readPacket() refusing it.
        describeEncryption(stream, track, metadata);
        stream.public_tracks.push_back(track.index);
        next.push_back(std::move(track));
      }
    }

    if (next.empty()) {
      ready_ = false;
      return OM_FORMAT_NO_STREAMS;
    }
    metadata_ = std::move(metadata);
    if (tracks_.empty() || tracks_.size() == next.size()) {
      if (tracks_.empty()) {
        tracks_ = std::move(next);
      } else {
        for (size_t i = 0; i < next.size(); ++i) tracks_[i] = std::move(next[i]);
      }
      ready_ = true;
      return OM_SUCCESS;
    }
    // A published track list cannot change shape underneath its caller.
    ready_ = false;
    return OM_FORMAT_NO_STREAMS;
  }

  // A key is named per segment, so a stream protected later says so when it gets there.
  void describeEncryption(const Stream& stream, Track& track, Dictionary& metadata) const {
    const auto segment = stream.index().segmentAt(stream.read_ordinal);
    if (!segment || !segment->encryption) return;
    const SegmentEncryption& key = *segment->encryption;

    track.metadata.setBool(ENCRYPTED, true);
    track.metadata.setString(ENCRYPTION_SCHEME, key.method);
    metadata.setBool(ENCRYPTED, true);
    // The URI is init data in the only sense HLS has one: for `identity` it is where
    // to fetch the key, and for everything else it is what the key system is handed.
    if (!key.uri.empty() && metadata.get(ENCRYPTION_INIT_DATA) == nullptr) {
      metadata.setString(ENCRYPTION_INIT_DATA, key.uri);
    }
  }

  void settleInitsIfComplete() {
    for (const Stream& stream : streams_) {
      if (!stream.needs_init) continue;
      if (initWantedBy(stream)) {
        // Half an initialization segment describes nothing.
        if (!stream.init_complete) return;
        continue;
      }
      // A stream with no initialization section is primed by its first media
      // segment, which arrives through the same door as every other.
      if (!stream.streaming && !stream.inbox.contains(stream.read_ordinal)) return;
    }
    settleInits();
  }

  // A partial track list would renumber as the rest arrived, so there is none until
  // every stream's initialization segment is in.
  auto settleInits() -> OMError {
    for (Stream& stream : streams_) {
      const OMError error = ensureInit(stream);
      if (error != OM_SUCCESS) return error;
    }
    return publishTracks();
  }

  auto advance(Stream& stream) -> OMError {
    // Only a segment that held nothing for this track counts against the bound:
    // opening one costs a turn round the loop and is not a failure.
    uint64_t skipped = 0;
    for (int empty = 0; empty < MAX_EMPTY_SEGMENTS;) {
      if (skipped > MAX_SKIPPED_SEGMENTS) return OM_FORMAT_CORRUPTED;
      // Part-way through a segment: what the reader wants is the rest of that one.
      if (stream.streaming) {
        if (!stream.pulling) {
          // The rest is the caller's to hand over, through appendSegmentChunk().
          return OM_IO_NOT_ENOUGH_DATA;
        }
        const OMError error = pumpStreamed(stream);
        if (error != OM_SUCCESS) return error;
        if (!stream.reader->needsSegment()) return OM_SUCCESS;
        ++empty; // it ended with nothing in it for this track
        continue;
      }

      const SegmentIndex& index = stream.index();
      if (const auto bound = index.segmentCount(); bound && stream.read_ordinal >= *bound) {
        stream.finished = true;
        return OM_SUCCESS;
      }
      const auto segment = index.segmentAt(stream.read_ordinal);
      if (!segment) {
        stream.finished = true;
        return OM_SUCCESS;
      }

      // Nothing was read to find this out, so it does not count as an empty segment.
      if (segment->gap) {
        ++stream.read_ordinal;
        ++skipped;
        continue;
      }

      // What follows decodes against parameter sets the current reader has never seen.
      if (initWantedBy(stream)) {
        const OMError error = ensureInitForNextSegment(stream);
        if (error != OM_SUCCESS) return error;
        // openInit() recorded it, so the test above is now false. Counted all the
        // same, so that an index somehow asking for one for ever cannot spin here.
        ++skipped;
        continue;
      }

      // A segment the caller is still downloading is read from where it has got to.
      // One that has to be deciphered cannot be: it is held until it is whole.
      if (const auto partial = stream.inbox.find(stream.read_ordinal);
          !segment->encryption && partial != stream.inbox.end() &&
          !partial->second.complete) {
        const std::optional<Stream::Held> held = stream.takeHeld(stream.read_ordinal);
        const OMError error = openStreamed(stream, *segment, held->bytes);
        if (error != OM_SUCCESS) return error;
        if (!stream.reader->needsSegment()) return OM_SUCCESS;
        return OM_IO_NOT_ENOUGH_DATA; // what has arrived completed no packet yet
      }

      // At 4K a segment is tens of megabytes; a protected one cannot be read in part.
      if (!stream.inbox.contains(stream.read_ordinal) && options_.stream_fetch &&
          !segment->encryption) {
        auto input = options_.stream_fetch(segment->request);
        if (input.isErr()) return std::move(input).unwrapErr();
        stream.pulling = std::move(input).unwrap();
        if (!stream.pulling || !stream.pulling->isValid()) {
          stream.pulling.reset();
          return OM_IO_OPEN_FAILED;
        }
        const OMError error = openStreamed(stream, *segment, {});
        if (error != OM_SUCCESS) {
          stream.streaming = false;
          stream.pulling.reset();
          return error;
        }
        continue; // read by the branch at the top of the next turn round
      }

      std::optional<Stream::Held> inbox_held = stream.takeHeld(stream.read_ordinal);
      std::optional<std::vector<uint8_t>> held;
      // Half a segment is no use to a cipher, so it goes back and waits for the rest
      // rather than being handed over as though it were the whole of one.
      if (inbox_held && (inbox_held->complete || !segment->encryption)) {
        held = std::move(inbox_held->bytes);
      } else if (inbox_held) {
        stream.hold(stream.read_ordinal, std::move(inbox_held->bytes), /*complete=*/false);
        return OM_IO_NOT_ENOUGH_DATA;
      }

      auto bytes = obtain(segment->request, held);
      if (bytes.isErr()) {
        // Put it back: a failed or declined fetch has to leave the stream able to
        // try the same segment again.
        if (held) stream.hold(stream.read_ordinal, std::move(*held), /*complete=*/true);
        return std::move(bytes).unwrapErr();
      }

      auto plain = decryptSegment(*segment, std::move(bytes).unwrap());
      if (plain.isErr()) {
        const OMError error = std::move(plain).unwrapErr();
        // A scheme or key format this caller does not handle is this segment's
        // problem, not the presentation's, so it is stepped over the way a gap is.
        if (error == OM_FORMAT_NOT_SUPPORTED) {
          ++stream.read_ordinal;
          ++skipped;
          continue;
        }
        return error;
      }

      if (!reportsSampleEncryption(*segment, *stream.reader)) return OM_FORMAT_ENCRYPTED;
      stream.reader->expectSegmentStart(timingOf(*segment, index));
      const OMError error = stream.reader->pushSegment(std::move(plain).unwrap());
      stream.sample_key_uri = segment->encryption ? segment->encryption->uri : std::string();
      ++stream.read_ordinal;
      if (error == OM_SUCCESS) return OM_SUCCESS;
      if (error != OM_FORMAT_NO_STREAMS) return error;
      // A segment with nothing in it for this track: skip it and read on.
      ++empty;
    }
    return OM_FORMAT_CORRUPTED;
  }

  // Republishes tracks: the new section may state another picture size or parameter sets.
  auto ensureInitForNextSegment(Stream& stream) -> OMError {
    dropStaleInit(stream);
    const auto request = initWantedBy(stream);
    if (!request) return OM_SUCCESS;
    if (stream.init_inbox && !stream.init_complete) return OM_IO_NOT_ENOUGH_DATA;

    auto bytes = obtain(*request, stream.init_inbox);
    if (bytes.isErr()) return std::move(bytes).unwrapErr();
    if (const OMError error = openInit(stream, *request, std::move(bytes).unwrap());
        error != OM_SUCCESS) {
      return error;
    }
    return publishTracks();
  }

  // One buffer for every pull, rather than 64 KiB of stack per call on whatever
  // thread the caller happens to demux on.
  std::vector<uint8_t> pull_buffer_ = std::vector<uint8_t>(PULL_CHUNK);
};

} // namespace

auto createSegmentDemuxer(SegmentSource source, const StreamOptions& options)
    -> Result<std::unique_ptr<SegmentedDemuxer>, OMError> {
  auto demuxer = std::make_unique<SegmentDemuxer>();
  const OMError error = demuxer->start(std::move(source), options);
  if (error != OM_SUCCESS) return Err(error);
  return Ok(std::unique_ptr<SegmentedDemuxer>(std::move(demuxer)));
}

namespace {

// Reads one byte range and nothing past it, so a segment given as a range of a
// larger resource ends where the playlist said rather than at the end of the file.
class RangeStream final : public InputStream {
  std::unique_ptr<InputStream> source_;
  int64_t remaining_;

public:
  RangeStream(std::unique_ptr<InputStream> source, int64_t length)
      : source_(std::move(source)), remaining_(length) {}

  auto read(std::span<uint8_t> buffer) -> size_t override {
    const size_t want = std::min<size_t>(buffer.size(), static_cast<size_t>(
                                                            std::max<int64_t>(remaining_, 0)));
    if (want == 0) return 0;
    const size_t read = source_->read(buffer.first(want));
    remaining_ -= static_cast<int64_t>(read);
    return read;
  }

  auto tell() const -> int64_t override { return source_->tell(); }
  auto isEOF() const -> bool override { return remaining_ <= 0 || source_->isEOF(); }
  auto isValid() const -> bool override { return source_ && source_->isValid(); }

  auto skip(size_t bytes) -> bool override {
    if (static_cast<int64_t>(bytes) > remaining_) return false;
    if (!source_->skip(bytes)) return false;
    remaining_ -= static_cast<int64_t>(bytes);
    return true;
  }

  // Read front to back, and nothing here asks otherwise, so there is no position
  // for a seek to be relative to.
  auto canSeek() const -> bool override { return false; }
  auto seek(int64_t, Whence) -> bool override { return false; }
  auto size() const -> int64_t override { return remaining_; }
};

} // namespace

namespace {

auto openRequestedFile(const SegmentRequest& request) -> Result<std::unique_ptr<InputStream>, OMError> {
  auto input = InputStream::createFileStream(urlToLocalPath(request.url));
  if (!input || !input->isValid()) return Err(OM_IO_OPEN_FAILED);
  if (request.offset != 0 && !input->seek(request.offset, Whence::BEG)) {
    return Err(OM_IO_SEEK_FAILED);
  }
  return Ok(std::move(input));
}

} // namespace

auto fileStreamFetch() -> StreamFetchFn {
  return [](const SegmentRequest& request) -> Result<std::unique_ptr<InputStream>, OMError> {
    auto opened = openRequestedFile(request);
    if (opened.isErr() || request.length < 0) return opened;
    std::unique_ptr<InputStream> input = std::move(opened).unwrap();
    return Ok(std::unique_ptr<InputStream>(
        std::make_unique<RangeStream>(std::move(input), request.length)));
  };
}

auto fileFetch() -> FetchFn {
  return [](const SegmentRequest& request) -> Result<std::vector<uint8_t>, OMError> {
    auto opened = openRequestedFile(request);
    if (opened.isErr()) return Err(std::move(opened).unwrapErr());
    const std::unique_ptr<InputStream> input = std::move(opened).unwrap();
    if (request.length < 0) return Ok(readAll(*input));

    // One read() may return less than asked, which is not a truncated segment.
    std::vector<uint8_t> bytes(static_cast<size_t>(request.length));
    size_t filled = 0;
    while (filled < bytes.size()) {
      const size_t read = input->read(std::span(bytes).subspan(filled));
      if (read == 0) break;
      filled += read;
    }
    if (filled != bytes.size()) return Err(OM_IO_NOT_ENOUGH_DATA);
    return Ok(std::move(bytes));
  };
}

} // namespace openmedia
