#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <openmedia/dictionary.hpp>
#include <openmedia/error.h>
#include <openmedia/packet.hpp>
#include <openmedia/result.hpp>
#include <openmedia/track.hpp>
#include <span>
#include <util/timescale.hpp>
#include <vector>

namespace openmedia {

// How a source's own clock relates to the presentation's timeline within one discontinuity
// domain. One per domain for the whole presentation, shared by every reader in it: tracks
// delivered separately -- an HLS audio rendition beside its video -- then keep the offset
// their common clock gives them, and a segment reached by a seek lands where linear reading
// put it rather than where the playlist's rounded durations add up to.
struct ClockAnchor {
  bool known = false;
  int64_t media = 0;           // a time on the source's own clock...
  uint32_t timescale = 0;      // ...in these units...
  int64_t presentation_ns = 0; // ...and where in the presentation it falls
};

struct SegmentTiming {
  int64_t start_ns = 0; // where the playlist or manifest puts the segment
  // The clock does not carry over from the segment read before: a declared discontinuity,
  // or the first segment a reader is handed.
  bool discontinuity = false;
  // Null where the source's timestamps already are the presentation's (DASH).
  ClockAnchor* anchor = nullptr;
};

// The offset, media minus presentation in `timescale` units, that places a segment whose
// earliest time on the source's clock is `first`. The shared anchor wins where there is one,
// unless it would put this segment implausibly far from where the playlist says it starts:
// an undeclared discontinuity, or renditions that do not share a clock after all. `modulus`
// is the clock's wrap period, 0 where it does not wrap.
inline auto anchoredOffset(const SegmentTiming& timing, int64_t first, uint32_t timescale,
                           int64_t modulus) -> int64_t {
  const int64_t local = first - nsToScale(timing.start_ns, timescale);
  if (!timing.anchor) return local;

  ClockAnchor& anchor = *timing.anchor;
  if (!anchor.known) {
    anchor = ClockAnchor {true, first, timescale, timing.start_ns};
    return local;
  }

  int64_t offset = rescaleTime(anchor.media, anchor.timescale, timescale) -
                   nsToScale(anchor.presentation_ns, timescale);
  if (modulus > 0) {
    // The anchor may have been taken an epoch or more away on a clock that wraps.
    const int64_t away = local - offset;
    const int64_t epochs = away >= 0 ? (away + modulus / 2) / modulus
                                     : -((-away + modulus / 2) / modulus);
    offset += epochs * modulus;
  }

  // Durations a playlist rounds drift by a fraction of a percent; a clock that jumped
  // is out by far more than that.
  constexpr int64_t MIN_TOLERANCE_NS = INT64_C(30'000'000'000);
  const int64_t tolerance_ns = std::max(MIN_TOLERANCE_NS, timing.start_ns / 50);
  const int64_t drift_ns = scaleToNs(local - offset, timescale);
  if (drift_ns > tolerance_ns || drift_ns < -tolerance_ns) return local;
  return offset;
}

// Addresses nothing outside the segment in hand, so a presentation need not be reachable,
// seekable or of known length. Headers come either separately (openInit, fragmented BMFF)
// or inside every segment (MPEG-TS), where tracks are known after the first one.
class SegmentReader {
public:
  virtual ~SegmentReader() = default;

  // The initialization section, or nothing for a container that repeats its
  // headers in every segment.
  virtual auto openInit(std::span<const uint8_t> init) -> OMError = 0;

  // Settled by openInit(), or by the first pushSegment() for a container that
  // carries its headers in the segments themselves.
  virtual auto tracks() const -> const std::vector<Track>& = 0;
  virtual auto metadata() const -> const Dictionary& = 0;

  // Differs from having tracks only while a segment arrives: MPEG-TS names tracks in its PMT
  // but describes them when each one's first access unit turns up.
  virtual auto tracksDescribed() const -> bool { return !tracks().empty(); }

  // Where the segment about to be read sits in the presentation, which its own timestamps
  // need not say: an MPEG-TS clock starts wherever the encoder's did, and an HLS `tfdt` is
  // whatever the packager wrote.
  virtual void expectSegmentStart(const SegmentTiming& /*timing*/) {}

  // Takes ownership: packets may point into these bytes rather than copy out of them.
  virtual auto pushSegment(std::vector<uint8_t> segment) -> OMError = 0;

  // beginSegment(), feedSegment() per piece, endSegment(). In between, needsSegment() means
  // "nothing readable yet" rather than "next segment", which segmentOpen() tells apart.

  virtual auto beginSegment() -> OMError = 0;

  // Reads as much of `bytes` as completes something, keeping the remainder. The
  // packets that produced are readable on return.
  virtual auto feedSegment(std::span<const uint8_t> bytes) -> OMError = 0;

  // Reports what pushSegment() would have; OM_FORMAT_NO_STREAMS covers a segment with nothing
  // for these tracks and a download that stopped before anything readable arrived.
  virtual auto endSegment() -> OMError = 0;

  // Between beginSegment() and endSegment().
  virtual auto segmentOpen() const -> bool = 0;

  virtual auto needsSegment() const -> bool = 0;
  virtual auto readPacket() -> Result<Packet, OMError> = 0;

  // For interleaving several readers by time. INT64_MAX when there is no packet.
  virtual auto nextDecodeTimeNs() const -> int64_t = 0;

  virtual auto remainingDurationNs() const -> int64_t = 0;
  virtual auto timescaleOf(int32_t stream_index) const -> uint32_t = 0;

  // Drops the segment in hand. The tracks survive, which is how a seek lands.
  virtual void flushSegments() = 0;
};

} // namespace openmedia
