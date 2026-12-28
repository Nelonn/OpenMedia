#pragma once

// What the ISO BMFF demuxer keeps of a track, and the small helpers everything reading boxes shares.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include <bitstream_filter.hpp>
#include <bmff/sample_list.hpp>
#include <openmedia/encryption.hpp>
#include <openmedia/track.hpp>
#include <util/byte_reader.hpp>

namespace openmedia::bmff {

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

// The `stbl`, still as the file has it: big-endian entries, read as the samples are gone through.
// Only the boxes SampleTableReader needs, and dropped once it is done with them.
struct SampleTableBoxes {
  // What the views below point into, unless the file is in memory as it is.
  std::vector<std::unique_ptr<uint8_t[]>> bodies;

  std::span<const uint8_t> sizes;
  uint32_t size_bits = 32; // of one entry of `sizes`: 4, 8, 16 or 32
  uint32_t size_count = 0;
  // The constant-size form of `stsz`, which leaves `sizes` empty: hours of PCM are
  // hundreds of millions of samples, all of one size.
  uint32_t constant_size = 0;
  uint32_t constant_count = 0;
  std::span<const uint8_t> chunk_offsets;
  uint32_t chunk_offset_bytes = 4;
  std::span<const uint8_t> stsc;      // {first chunk, samples per chunk, description}
  std::span<const uint8_t> stts;      // {count, duration}
  std::span<const uint8_t> ctts;      // {count, offset}
  std::vector<uint32_t> sync_samples; // sorted, as the box might not be
  // Runs of samples in a 'rap ' / 'sync' sample group: {first (1-based), count}.
  std::vector<std::pair<uint64_t, uint32_t>> rap_ranges;

  auto sampleCount() const -> uint32_t { return constant_count > 0 ? constant_count : size_count; }
};

// What merging a track's samples finds out about them all.
struct TrackExtent {
  size_t sample_count = 0;
  int64_t first_pts = INT64_MAX;
  int64_t pts_end = INT64_MIN;

  void add(const Sample& sample) {
    ++sample_count;
    first_pts = std::min(first_pts, sample.pts());
    pts_end = std::max(pts_end, sample.ptsEnd());
  }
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

  SampleTableBoxes table;
  std::vector<ELSTEntry> elst_entries;
  // What the fragments add up to. A plain file's stay in `table`: see SampleSource.
  SampleList samples;
  TrackExtent extent;
  // Track ids of QuickTime chapter tracks, from `tref/chap`.
  std::vector<uint32_t> chapter_refs;

  // Only means the samples take the crypto path: a clear lead or 'seig' override decides per sample.
  auto hasCrypto() const -> bool { return !crypto.keys.empty(); }

  // Nothing said leaves the `tenc` default: a file of only protected samples need not repeat itself.
  auto entryIsProtected(uint32_t description_index) const -> bool {
    if (description_index >= 1 && description_index <= protected_entries.size()) {
      return protected_entries[description_index - 1] != 0;
    }
    return hasCrypto();
  }
};

// Counts are 32-bit fields from the file, so corrupt bytes can ask for tens of gigabytes.
inline auto clampEntryCount(const ByteReader& r, uint32_t count,
                            size_t bytes_per_entry) -> uint32_t {
  const size_t max_entries = r.remaining() / bytes_per_entry;
  return static_cast<uint32_t>(std::min<size_t>(count, max_entries));
}

// The next `count` fixed-size entries, as many as there are of them.
inline auto readEntries(ByteReader& r, uint32_t count, size_t bytes_per_entry) -> std::span<const uint8_t> {
  return r.bytes(clampEntryCount(r, count, bytes_per_entry) * bytes_per_entry);
}

// The next box in `r`, whose body goes to `body`; false when there is none or it does not fit.
inline auto nextBox(ByteReader& r, uint32_t& type, std::span<const uint8_t>& body) -> bool {
  if (r.remaining() < 8) return false;
  const uint32_t size = r.u32be();
  type = load_u32(r.bytes(4).data());
  if (size < 8 || size - 8 > r.remaining()) return false;
  body = r.bytes(size - 8);
  return true;
}

// Split rather than multiplied first, so a long file cannot overflow. A damaged one still can, and
// then wraps around.
inline auto toNanoseconds(int64_t value, uint32_t timescale) -> int64_t {
  if (timescale == 0) return value;
  const int64_t scale = static_cast<int64_t>(timescale);
  const auto seconds = static_cast<uint64_t>(value / scale);
  const auto rest = static_cast<uint64_t>(((value % scale) * 1'000'000'000LL) / scale);
  return static_cast<int64_t>(seconds * 1'000'000'000ULL + rest);
}

inline auto rescaleTime(int64_t value, uint32_t from, uint32_t to) -> int64_t {
  if (from == 0 || to == 0 || from == to) return value;
  const auto from_scale = static_cast<int64_t>(from);
  const auto to_scale = static_cast<int64_t>(to);
  return (value / from_scale) * to_scale + ((value % from_scale) * to_scale) / from_scale;
}

// Checked here so seeking and readPacket's allocation can trust offsets and sizes rather
// than a 32-bit size field.
inline auto sampleFitsInStream(int64_t offset, uint32_t size, size_t stream_size) -> bool {
  return offset >= 0 && static_cast<uint64_t>(offset) <= Sample::MAX_OFFSET &&
         static_cast<uint64_t>(offset) + size <= stream_size;
}

} // namespace openmedia::bmff
