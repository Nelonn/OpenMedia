#pragma once

// The samples of a file, millions of them in hours of recording, in a few bytes each.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace openmedia::bmff {

struct Sample {
  static constexpr uint64_t MAX_OFFSET = (uint64_t {1} << 48) - 1;
  static constexpr size_t MAX_STREAMS = (size_t {1} << 15) - 1;

  int64_t dts = 0;
  uint64_t offset_bits : 48;
  uint64_t stream_bits : 15;
  uint64_t is_keyframe : 1;
  uint32_t size = 0;
  uint32_t duration = 0;
  int32_t cts_offset = 0;
  // Index into TrackCrypto::samples, or -1. Until applyCryptoScope(), the sample's number
  // within its `traf` or `stbl`, which is how auxiliary records address it.
  int32_t crypto = -1;

  Sample() : offset_bits(0), stream_bits(0), is_keyframe(0) {}

  // `offset` as sampleFitsInStream() has passed it. The stream is stamped on later.
  Sample(int64_t offset, uint32_t size_in, int64_t dts_in, int32_t cts_offset_in,
         uint32_t duration_in, bool keyframe, int32_t crypto_in)
      : dts(dts_in), offset_bits(static_cast<uint64_t>(offset)), stream_bits(0), is_keyframe(keyframe ? 1 : 0), size(size_in), duration(duration_in), cts_offset(cts_offset_in), crypto(crypto_in) {}

  auto offset() const -> int64_t { return static_cast<int64_t>(offset_bits); }
  auto pts() const -> int64_t { return dts + cts_offset; }
  auto dtsEnd() const -> int64_t { return dts + static_cast<int64_t>(duration); }
  auto ptsEnd() const -> int64_t { return pts() + static_cast<int64_t>(duration); }
  auto streamIndex() const -> int32_t { return static_cast<int32_t>(stream_bits); }
  void setStreamIndex(int32_t index) { stream_bits = static_cast<uint64_t>(index); }
};
static_assert(sizeof(Sample) == 32);

/**
 * An append-only list of samples, packed in blocks.
 *
 * A sample mostly follows from the one before it in its stream: it starts where that ended, in
 * time and often in the file, and lasts as long. Only what does not is stored, which leaves about
 * 5 bytes of 32. Each block stands on its own, so any sample is at most one block's decoding
 * away; the last, unfinished block is kept as it is.
 *
 * Reading keeps the last block decoded, so even const access is for one thread at a time.
 */
class SampleList {
public:
  static constexpr size_t BLOCK_SIZE = 128;

private:
  // What the next sample of each stream is expected to be. Packing and unpacking run the same
  // one over the same samples, so they always agree.
  class Prediction {
  public:
    struct Stream {
      uint64_t block = 0; // the block this is from; left over from an earlier one otherwise
      uint64_t offset_end = 0;
      uint64_t dts_end = 0;
      uint32_t size = 0;
      uint32_t duration = 0;
      int32_t cts_offset = 0;
      int32_t crypto = -1;

      // Records of protected samples are numbered in order, and a clear sample follows a clear one.
      auto nextCrypto() const -> int32_t {
        return crypto < 0 ? -1 : static_cast<int32_t>(static_cast<uint32_t>(crypto) + 1);
      }
    };

    // Where the last sample of any stream ended.
    uint64_t offset_end = 0;

    void beginBlock() {
      ++block_;
      offset_end = 0;
    }

    auto stream(size_t index) -> Stream& {
      if (index >= streams_.size()) streams_.resize(index + 1);
      Stream& stream = streams_[index];
      if (stream.block != block_) stream = Stream {.block = block_};
      return stream;
    }

    void update(Stream& stream, const Sample& sample) {
      stream.offset_end = offset_end = sample.offset_bits + sample.size;
      stream.dts_end = static_cast<uint64_t>(sample.dts) + sample.duration;
      stream.size = sample.size;
      stream.duration = sample.duration;
      stream.cts_offset = sample.cts_offset;
      stream.crypto = sample.crypto;
    }

  private:
    uint64_t block_ = 0;
    std::vector<Stream> streams_;
  };

public:
  // Reads a list from anywhere, best forwards. For as long as the list is not cleared.
  class Cursor {
    static constexpr size_t NONE = static_cast<size_t>(-1);

    size_t block_ = NONE;
    std::unique_ptr<Sample[]> samples_;
    Prediction prediction_;

    void load(const SampleList& list, size_t block);

  public:
    auto at(const SampleList& list, size_t index) -> const Sample& {
      const size_t block = index / BLOCK_SIZE;
      if (block >= list.blocks_.size()) return list.tail_[index - list.blocks_.size() * BLOCK_SIZE];
      if (block != block_) load(list, block);
      return samples_[index % BLOCK_SIZE];
    }

    void reset() { block_ = NONE; }
  };

  auto size() const -> size_t { return blocks_.size() * BLOCK_SIZE + tail_.size(); }
  auto empty() const -> bool { return tail_.empty(); }
  auto back() const -> const Sample& { return tail_.back(); }

  // By value: the next access may replace the block it is in.
  auto operator[](size_t index) const -> Sample { return cursor_.at(*this, index); }

  void push_back(const Sample& sample) {
    // Packed only once another follows, so that back() is always at hand.
    if (tail_.size() == BLOCK_SIZE) packTail();
    tail_.push_back(sample);
  }

  void clear();

  // The first position whose sample `before` is false of, in a list where it is true up to some
  // point and false from there on.
  template<typename Fn>
  auto partitionPoint(Fn before) const -> size_t {
    // The block by the first samples alone, so that only one block is unpacked.
    size_t low = 0;
    size_t high = blocks_.size() + 1;
    while (high - low > 1) {
      const size_t middle = low + (high - low) / 2;
      (before(firstOf(middle)) ? low : high) = middle;
    }
    size_t first = low * BLOCK_SIZE;
    size_t last = std::min(first + BLOCK_SIZE, size());
    while (first < last) {
      const size_t middle = first + (last - first) / 2;
      if (before(cursor_.at(*this, middle))) {
        first = middle + 1;
      } else {
        last = middle;
      }
    }
    return first;
  }

private:
  // Packed blocks lie in these one after another, never across two, so nothing moves as it grows.
  std::vector<std::unique_ptr<uint8_t[]>> arenas_;
  uint8_t* free_ = nullptr;
  size_t free_size_ = 0;
  size_t next_arena_size_ = MIN_ARENA;

  std::vector<const uint8_t*> blocks_;
  std::vector<Sample> tail_;
  Prediction prediction_;
  mutable Cursor cursor_;

  static constexpr size_t MIN_ARENA = size_t {4} << 10;
  static constexpr size_t MAX_ARENA = size_t {64} << 10;

  static auto pack(Prediction& prediction, const Sample& sample, uint8_t* out) -> uint8_t*;
  static auto unpackHeader(const uint8_t*& in, uint32_t& index) -> uint32_t;
  static auto unpackBody(const uint8_t* in, uint32_t header, const Prediction::Stream& stream,
                         uint64_t last_end, Sample& sample) -> const uint8_t*;

  void packTail();
  auto firstOf(size_t block) const -> Sample;
};

} // namespace openmedia::bmff
