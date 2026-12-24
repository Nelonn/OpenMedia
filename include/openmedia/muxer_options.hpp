#pragma once

#include <openmedia/dictionary.hpp>

// Keys for Muxer::setOptions(). A muxer takes the keys that mean something for its format and
// ignores the rest, so one dictionary can serve whichever format the caller ends up writing.
namespace openmedia::muxer_option {

// ---- Any format ------------------------------------------------------------------------------

// int64 - Seconds since the Unix epoch the file states it was made at. Unset takes CREATION_TIME
// from the metadata, failing that the current time; 0 keeps output reproducible.
constexpr Key CREATION_TIME = "creation_time";

// bool - Write the file so it stays playable while it is being written, and can be cut into
// segments for streaming: fragmented MP4, Matroska in live mode.
constexpr Key FRAGMENTED = "fragmented";
// int64 - Target length of a fragment, in microseconds. A fragment is cut at the first sync sample
// of the leading track (the first video track, else the first track) once this much is in it.
// 0 cuts at every sync sample, and every second where every sample is a sync sample.
constexpr Key FRAGMENT_DURATION_US = "fragment_duration_us";
// bool - Cut fragments only at sync samples (default). Off, a fragment is cut as soon as it is
// FRAGMENT_DURATION_US long: the partial segments of low-latency streaming.
constexpr Key FRAGMENT_AT_SYNC_ONLY = "fragment_at_sync_only";
// int64 - A fragment past this many bytes is cut regardless. 0, the default, means no limit.
constexpr Key FRAGMENT_MAX_BYTES = "fragment_max_bytes";

// ---- ISO BMFF: MP4, MOV, M4A, 3GP, CMAF -------------------------------------------------------

// string - "mp4", "mov", "m4a", "3gp" or "cmaf". Unset picks MP4, MOV when a track needs
// QuickTime (ProRes, DNxHD, PNG), or M4A when every track is audio iTunes plays. CMAF implies
// FRAGMENTED, segments that start `styp`, and negative composition offsets.
constexpr Key MP4_BRAND = "mp4.brand";

// bool - `moov` ahead of `mdat`, so playback can start before the whole file is in. Always on for
// an output that cannot seek. On an output that can read back what it wrote (OutputStream::canRead,
// as a file does) the media goes out as usual and finalize() moves it up behind the `moov`, as
// FFmpeg does. Any other output gets the media staged in memory and, past
// MP4_STAGING_MEMORY_LIMIT, in a temporary file, all written behind the `moov` at finalize().
constexpr Key MP4_FASTSTART = "mp4.faststart";
// int64 - Bytes MP4_FASTSTART (and a GLOBAL segment index) may stage in memory on an output that
// cannot be read back. Default 64 MiB.
constexpr Key MP4_STAGING_MEMORY_LIMIT = "mp4.staging_memory_limit";
// int64 - Bytes of `free` space left after `moov`, for tools that edit tags in place.
constexpr Key MP4_MOOV_PADDING = "mp4.moov_padding";

// int64 - Samples are stored in chunks of about this many microseconds each, interleaved across
// tracks in timestamp order however the packets arrive. Default 500 ms.
constexpr Key MP4_CHUNK_DURATION_US = "mp4.chunk_duration_us";
// int64 - A track lagging this many microseconds behind the others stops holding them back, as a
// sparse subtitle track would otherwise keep everything in memory. Default 10 s.
constexpr Key MP4_MAX_INTERLEAVE_DELTA_US = "mp4.max_interleave_delta_us";

// string - "none" (default), "segment": a `sidx` ahead of every segment, as DASH live streams have
// it, or "global": one `sidx` after `moov` listing every segment, the DASH on-demand profile,
// whose segments are moved or staged behind it like the media of MP4_FASTSTART.
constexpr Key MP4_SEGMENT_INDEX = "mp4.segment_index";
// bool - Every fragment starts a segment of its own with a `styp` box. On for CMAF.
constexpr Key MP4_WRITE_STYP = "mp4.write_styp";
// bool - `mfra` at the end of a fragmented file, for random access. On by default.
constexpr Key MP4_WRITE_MFRA = "mp4.write_mfra";

// int64 - Timescale the movie header and edit lists use. 0, the default, takes the first audio
// track's sample rate, so gapless trimming stays sample exact, else the first video track's.
constexpr Key MP4_MOVIE_TIMESCALE = "mp4.movie_timescale";
// int64 - Media timescale of video tracks. 0, the default, keeps the track's own time base.
constexpr Key MP4_VIDEO_TIMESCALE = "mp4.video_timescale";
// bool - Delays, B-frame reordering and encoder priming are expressed with edit lists (default).
// Off, the first sample of every track presents at zero.
constexpr Key MP4_EDIT_LISTS = "mp4.edit_lists";
// bool - Composition offsets may be negative, so B-frame reordering needs no edit list. On for CMAF.
constexpr Key MP4_NEGATIVE_CTS_OFFSETS = "mp4.negative_cts_offsets";
// bool - When the earliest track starts after zero, every track moves back by as much, as a remux
// of a transport stream ten hours in expects (default). Priming before zero is kept.
constexpr Key MP4_NORMALIZE_START = "mp4.normalize_start";

// string - Where H.264, HEVC and VVC parameter sets go. "out_of_band" (default): in the sample
// entry, `avc1`, `hvc1`, `vvc1`, with a new sample entry wherever the stream changes them.
// "in_band": in the samples as well, `avc3`, `hev1`, `vvi1`, for streams joined midway.
constexpr Key MP4_PARAMETER_SETS = "mp4.parameter_sets";

} // namespace openmedia::muxer_option
