#pragma once

// The `stbl`: its boxes, and the list of samples they describe together.

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include <bmff/track.hpp>

namespace openmedia::bmff {

// The constant-size form stores no table, so the box body does not limit it; the stream does.
void parseStsz(std::span<const uint8_t> body, BMFFTrack& track,
               size_t stream_size);

void parseStz2(std::span<const uint8_t> body, BMFFTrack& track);
void parseStco(std::span<const uint8_t> body, BMFFTrack& track);
void parseCo64(std::span<const uint8_t> body, BMFFTrack& track);
void parseStsc(std::span<const uint8_t> body, BMFFTrack& track);
void parseStts(std::span<const uint8_t> body, BMFFTrack& track);
void parseCtts(std::span<const uint8_t> body, BMFFTrack& track);
void parseStss(std::span<const uint8_t> body, BMFFTrack& track);

// Open-GOP streams often list only the first IDR in stss and mark other random access points
// through a group; without these, seeking can only land on the first frame.
void parseSbgp(std::span<const uint8_t> body, BMFFTrack& track);

void parseTrex(std::span<const uint8_t> body, std::vector<TREXEntry>& trex_entries);

// The most PCM frames one table entry, and so one packet, holds: about an AAC frame's worth, so
// sound still interleaves with the picture and a seek lands close.
inline constexpr uint32_t PCM_FRAMES_PER_PACKET = 1024;

// Goes through the samples a `stbl` describes, without ever listing them. Those out of the
// stream are passed over.
class SampleTableReader {
  // Walks {count, value} entries one value at a time.
  class Runs {
    std::span<const uint8_t> entries_;
    uint32_t remaining_ = 0;
    uint32_t value_ = 0;

    // Entries of no samples are legal and do appear.
    void settle() {
      while (remaining_ == 0 && entries_.size() >= 8) {
        remaining_ = load_u32_be(entries_.data());
        value_ = load_u32_be(entries_.data() + 4);
        entries_ = entries_.subspan(8);
      }
    }

  public:
    explicit Runs(std::span<const uint8_t> entries) : entries_(entries) {}

    // How many of the next values are the same, and that value; 0 and 0 past the end.
    auto length() -> uint32_t {
      settle();
      return remaining_;
    }
    auto value() -> uint32_t { return length() > 0 ? value_ : 0; }

    void skip(uint32_t count) { remaining_ -= count; }

    auto next() -> uint32_t {
      settle();
      if (remaining_ == 0) return 0;
      --remaining_;
      return value_;
    }
  };

  const SampleTableBoxes* table_;
  size_t stream_size_;
  bool crypto_;
  // Whether PCM frames go out in runs instead of one by one. A sample per frame would not do: a
  // three hour recording with three sound tracks needed 79 GB to open that way.
  bool packs_pcm_;
  uint32_t max_pcm_run_ = 0; // which keeps a run's size in bytes within 32 bits

  Runs durations_;
  Runs cts_offsets_;
  std::span<const uint8_t> chunk_runs_;
  std::vector<uint8_t> ordered_chunk_runs_; // what those are of, if the table had them out of order
  size_t next_chunk_ = 0;
  size_t next_sync_ = 0;
  std::vector<bool> in_rap_group_; // by sample; empty when there are no such groups

  uint32_t samples_per_chunk_ = 0;
  uint32_t left_in_chunk_ = 0;
  uint32_t left_ = 0;
  uint32_t index_ = 0;
  int64_t offset_ = 0;
  int64_t dts_ = 0;

  void orderChunkRuns();
  auto enterNextChunk() -> bool;
  auto sampleSize(uint32_t index) const -> uint32_t;
  auto isSync(uint32_t index) -> bool;
  auto nextPcmRun(Sample& sample) -> bool;

public:
  // `track.table` has to stay as it is while this reads it.
  SampleTableReader(const BMFFTrack& track, size_t stream_size);

  auto next(Sample& sample) -> bool;
};

// Goes through a track's samples, wherever they are described.
class SampleSource {
  const SampleList* list_ = nullptr;
  SampleList::Cursor cursor_;
  size_t position_ = 0;
  std::optional<SampleTableReader> table_;

public:
  SampleSource(const BMFFTrack& track, size_t stream_size) {
    if (track.samples.empty()) {
      table_.emplace(track, stream_size);
    } else {
      list_ = &track.samples;
    }
  }

  auto next(Sample& sample) -> bool {
    if (table_) return table_->next(sample);
    if (position_ >= list_->size()) return false;
    sample = cursor_.at(*list_, position_++);
    return true;
  }
};

} // namespace openmedia::bmff
