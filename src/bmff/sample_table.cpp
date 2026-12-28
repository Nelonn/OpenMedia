#include <bmff/sample_table.hpp>

#include <algorithm>

#include <bmff/atoms.hpp>
#include <bmff/sample_entry.hpp>

namespace openmedia::bmff {

void parseStsz(std::span<const uint8_t> body, BMFFTrack& track,
               size_t stream_size) {
  ByteReader r(body);
  r.skip(4);
  const uint32_t global_size = r.u32be();
  const uint32_t raw_count = r.u32be();

  if (global_size == 0) {
    track.table.sizes = readEntries(r, raw_count, 4);
    track.table.size_bits = 32;
    track.table.size_count = static_cast<uint32_t>(track.table.sizes.size() / 4);
    return;
  }

  const auto max_samples = static_cast<uint32_t>(
      std::min<size_t>(raw_count, stream_size / global_size));
  track.table.sizes = {};
  track.table.size_count = 0;
  track.table.constant_size = global_size;
  track.table.constant_count = max_samples;
}

void parseStz2(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  r.skip(4);
  r.skip(3); // reserved
  const uint8_t field_size = r.u8();
  const uint32_t count = r.u32be();
  // 4-bit fields pack two samples per byte; anything but 4 or 8 is read as 16.
  const uint32_t bits = (field_size == 4 || field_size == 8) ? field_size : 16;

  track.table.size_bits = bits;
  track.table.size_count = static_cast<uint32_t>(std::min<uint64_t>(count, uint64_t {r.remaining()} * 8 / bits));
  track.table.sizes = r.bytes(r.remaining());
}

void parseStco(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  r.skip(4);
  track.table.chunk_offsets = readEntries(r, r.u32be(), 4);
  track.table.chunk_offset_bytes = 4;
}

void parseCo64(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  r.skip(4);
  track.table.chunk_offsets = readEntries(r, r.u32be(), 8);
  track.table.chunk_offset_bytes = 8;
}

void parseStsc(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  r.skip(4);
  track.table.stsc = readEntries(r, r.u32be(), 12);
}

void parseStts(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  r.skip(4);
  track.table.stts = readEntries(r, r.u32be(), 8);
}

void parseCtts(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  r.skip(4); // version + flags
  track.table.ctts = readEntries(r, r.u32be(), 8);
}

void parseStss(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  r.skip(4);
  const std::span<const uint8_t> entries = readEntries(r, r.u32be(), 4);
  auto& sync = track.table.sync_samples;
  sync.resize(entries.size() / 4);
  for (size_t i = 0; i < sync.size(); ++i) sync[i] = load_u32_be(entries.data() + i * 4);
  if (!std::is_sorted(sync.begin(), sync.end())) std::sort(sync.begin(), sync.end());
}

void parseSbgp(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  const uint8_t version = r.u8();
  r.skip(3);
  const auto grouping_bytes = r.bytes(4);
  if (grouping_bytes.size() != 4) return;
  const uint32_t grouping_type = load_u32(grouping_bytes.data());
  if (grouping_type != ATOM('r', 'a', 'p', ' ') &&
      grouping_type != ATOM('s', 'y', 'n', 'c')) {
    return;
  }
  if (version == 1) r.skip(4); // grouping_type_parameter

  const uint32_t count = clampEntryCount(r, r.u32be(), 8);
  uint64_t sample_number = 1;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t sample_count = r.u32be();
    const uint32_t group_description_index = r.u32be();
    if (!r.ok()) break;
    // Kept as runs: counts are unchecked until expanded against the real sample count.
    if (group_description_index != 0 && sample_count != 0) {
      track.table.rap_ranges.emplace_back(sample_number, sample_count);
    }
    sample_number += sample_count;
  }
}

void parseTrex(std::span<const uint8_t> body, std::vector<TREXEntry>& trex_entries) {
  if (body.size() < 24) return;
  ByteReader r(body);
  r.skip(4);

  TREXEntry entry;
  entry.track_id = r.u32be();
  entry.default_sample_description_index = r.u32be();
  entry.default_sample_duration = r.u32be();
  entry.default_sample_size = r.u32be();
  entry.default_sample_flags = r.u32be();

  const auto it = std::find_if(
      trex_entries.begin(), trex_entries.end(),
      [&](const TREXEntry& existing) { return existing.track_id == entry.track_id; });
  if (it != trex_entries.end()) {
    *it = entry;
  } else {
    trex_entries.push_back(entry);
  }
}

SampleTableReader::SampleTableReader(const BMFFTrack& track, size_t stream_size)
    : table_(&track.table), stream_size_(stream_size), crypto_(track.hasCrypto()), packs_pcm_(isLinearPcm(track.track.format.codec_id) && !crypto_ && table_->constant_count > 0 && table_->ctts.empty() && table_->sync_samples.empty()), durations_(table_->stts), cts_offsets_(table_->ctts), chunk_runs_(table_->stsc), dts_(-track.start_dts) {
  if (table_->stts.empty()) return; // no samples without times
  left_ = table_->sampleCount();
  orderChunkRuns();
  if (packs_pcm_) {
    max_pcm_run_ = std::max(1u, std::min(PCM_FRAMES_PER_PACKET, UINT32_MAX / table_->constant_size));
  }

  if (!packs_pcm_ && !table_->rap_ranges.empty()) {
    in_rap_group_.resize(left_);
    for (const auto& [first, count] : table_->rap_ranges) {
      const uint64_t end = std::min<uint64_t>(first - 1 + count, in_rap_group_.size());
      for (uint64_t i = first - 1; i < end; ++i) in_rap_group_[i] = true;
    }
  }
}

// Each run holds until the next begins, so they have to come in order. Where a damaged table has
// them otherwise, those that start no earlier than a later one are left out, and so is any from
// chunk 0, as they count from 1.
void SampleTableReader::orderChunkRuns() {
  constexpr size_t ENTRY = 12;
  const std::span<const uint8_t> runs = table_->stsc;
  const size_t count = runs.size() / ENTRY;

  uint32_t previous = 0;
  size_t in_order = 0;
  for (; in_order < count; ++in_order) {
    const uint32_t first = load_u32_be(runs.data() + in_order * ENTRY);
    if (first <= previous) break;
    previous = first;
  }
  if (in_order == count) return;

  // From the back, which is where the ones kept end up as well.
  ordered_chunk_runs_.resize(runs.size());
  size_t kept = count;
  uint32_t next = UINT32_MAX;
  for (size_t i = count; i-- > 0;) {
    const uint8_t* run = runs.data() + i * ENTRY;
    const uint32_t first = load_u32_be(run);
    if (first == 0 || first >= next) continue;
    next = first;
    --kept;
    std::copy_n(run, ENTRY, ordered_chunk_runs_.data() + kept * ENTRY);
  }
  chunk_runs_ = std::span<const uint8_t>(ordered_chunk_runs_).subspan(kept * ENTRY);
}

// To the next chunk with samples in it.
auto SampleTableReader::enterNextChunk() -> bool {
  const size_t width = table_->chunk_offset_bytes;
  while (left_ > 0 && next_chunk_ < table_->chunk_offsets.size() / width) {
    const uint8_t* entry = table_->chunk_offsets.data() + next_chunk_ * width;
    ++next_chunk_; // from here the chunk's number, which `stsc` counts from 1

    while (chunk_runs_.size() >= 12 && load_u32_be(chunk_runs_.data()) <= next_chunk_) {
      samples_per_chunk_ = load_u32_be(chunk_runs_.data() + 4);
      chunk_runs_ = chunk_runs_.subspan(12);
    }
    if (samples_per_chunk_ == 0) continue;

    offset_ = static_cast<int64_t>(width == 8 ? load_u64_be(entry) : load_u32_be(entry));
    left_in_chunk_ = std::min(samples_per_chunk_, left_);
    left_ -= left_in_chunk_;
    return true;
  }
  return false;
}

auto SampleTableReader::sampleSize(uint32_t index) const -> uint32_t {
  if (table_->constant_count > 0) return table_->constant_size;
  const uint8_t* sizes = table_->sizes.data();
  switch (table_->size_bits) {
    case 32: return load_u32_be(sizes + size_t {index} * 4);
    case 16: return load_u16_be(sizes + size_t {index} * 2);
    case 8: return sizes[index];
    default: return (index % 2 == 0) ? sizes[index / 2] >> 4 : sizes[index / 2] & 0xFu;
  }
}

// Asked of every sample in turn: `sync_samples` is sorted, so it is one walk over both.
auto SampleTableReader::isSync(uint32_t index) -> bool {
  const std::vector<uint32_t>& sync = table_->sync_samples;
  if (sync.empty()) return true;
  const uint32_t number = index + 1;
  while (next_sync_ < sync.size() && sync[next_sync_] < number) ++next_sync_;
  return (next_sync_ < sync.size() && sync[next_sync_] == number) ||
         (!in_rap_group_.empty() && in_rap_group_[index]);
}

auto SampleTableReader::nextPcmRun(Sample& sample) -> bool {
  const uint32_t size = table_->constant_size;
  while (left_in_chunk_ > 0 || enterNextChunk()) {
    uint32_t run = std::min(left_in_chunk_, max_pcm_run_);
    const uint32_t delta = durations_.value();
    if (const uint32_t same = durations_.length(); same > 0) {
      run = std::min(run, same);
      // The duration stays within 32 bits, whatever the file claims.
      if (uint64_t {run} * delta > UINT32_MAX) run = std::max(1u, UINT32_MAX / delta);
      durations_.skip(run);
    }
    // A file cut short keeps the whole frames it still has.
    uint32_t kept = 0;
    if (sampleFitsInStream(offset_, run * size, stream_size_)) {
      kept = run;
    } else if (sampleFitsInStream(offset_, 1, stream_size_)) {
      kept = static_cast<uint32_t>(
          std::min<uint64_t>(run, (stream_size_ - static_cast<uint64_t>(offset_)) / size));
    }
    if (kept > 0) sample = Sample(offset_, kept * size, dts_, 0, kept * delta, true, -1);

    offset_ += static_cast<int64_t>(run) * size;
    dts_ += static_cast<int64_t>(run) * delta;
    left_in_chunk_ -= run;
    if (kept > 0) return true;
  }
  return false;
}

auto SampleTableReader::next(Sample& sample) -> bool {
  if (packs_pcm_) return nextPcmRun(sample);

  while (left_in_chunk_ > 0 || enterNextChunk()) {
    const uint32_t index = index_++;
    const uint32_t size = sampleSize(index);
    const uint32_t duration = durations_.next();
    const auto cts_offset = static_cast<int32_t>(cts_offsets_.next());
    const bool sync = isSync(index);
    const bool fits = sampleFitsInStream(offset_, size, stream_size_);
    if (fits) {
      sample = Sample(offset_, size, dts_, cts_offset, duration, sync,
                      crypto_ ? static_cast<int32_t>(index) : -1);
    }

    offset_ += size;
    dts_ += duration;
    --left_in_chunk_;
    if (fits) return true;
  }
  return false;
}

} // namespace openmedia::bmff
