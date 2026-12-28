#include <bmff/sample_list.hpp>

#include <bit>
#include <cstring>

namespace openmedia::bmff {

namespace {

// Every packed sample opens with 16 bits: these flags, the widths of its size and composition
// offset, and its stream. The two widths are here, and not in the bytes themselves, because these
// are what differs from one sample to the next: this way nothing branches on them.
enum : uint32_t {
  KEYFRAME = 1u << 0,
  FOLLOWS_LAST = 1u << 1,   // starts in the file where the sample before it ended
  FOLLOWS_STREAM = 1u << 2, // or where the one before it in its stream did
  SAME_DURATION = 1u << 3,
  NO_GAP = 1u << 4, // decoded right as the one before it in its stream ends
  NEXT_CRYPTO = 1u << 5,
};
constexpr uint32_t SIZE_SHIFT = 6;    // 3 bits: bytes of the size, 0 when it is the last one's again
constexpr uint32_t CTS_SHIFT = 9;     // 2 bits: likewise, as an index into CTS_WIDTHS
constexpr uint32_t STREAM_SHIFT = 11; // 5 bits
constexpr uint32_t LONG_STREAM = 31;  // too large an index, which follows instead

constexpr uint8_t CTS_WIDTHS[] = {0, 1, 2, 4};
constexpr uint32_t WIDTH_MASKS[] = {0, 0xFF, 0xFFFF, 0xFFFFFF, 0xFFFFFFFF};

// The header, then a size, a composition offset, an index, a duration and a crypto record in up to
// 5 bytes each, and an offset and a timestamp in up to 10.
constexpr size_t MAX_PACKED_SIZE = 2 + 5 * 5 + 2 * 10;
// Fields of 1 to 4 bytes are read and written as 4, so this much is touched past the end.
constexpr size_t SLACK = 4;

auto putBytes(uint8_t* out, uint32_t value, uint32_t width) -> uint8_t* {
  memcpy(out, &value, sizeof(value));
  return out + width;
}

// Little-endian in memory, or the bytes kept would be the wrong ones.
static_assert(std::endian::native == std::endian::little);

auto getBytes(const uint8_t*& in, uint32_t width) -> uint32_t {
  uint32_t value = 0;
  memcpy(&value, in, sizeof(value));
  in += width;
  return value & WIDTH_MASKS[width];
}

auto putVarint(uint8_t* out, uint64_t value) -> uint8_t* {
  while (value >= 0x80) {
    *out++ = static_cast<uint8_t>(value) | 0x80u;
    value >>= 7;
  }
  *out++ = static_cast<uint8_t>(value);
  return out;
}

auto getVarint(const uint8_t*& in) -> uint64_t {
  uint64_t value = *in++;
  if (value < 0x80) return value;
  value &= 0x7F;
  for (uint32_t shift = 7;; shift += 7) {
    const uint64_t byte = *in++;
    value |= (byte & 0x7F) << shift;
    if (byte < 0x80) return value;
  }
}

// Differences of either sign, small ones in few bytes. In unsigned arithmetic throughout, as
// timestamps out of a damaged file can be anything.
auto putDifference(uint8_t* out, uint64_t difference) -> uint8_t* {
  return putVarint(out, (difference << 1) ^ (0 - (difference >> 63)));
}

auto getDifference(const uint8_t*& in) -> uint64_t {
  const uint64_t value = getVarint(in);
  return (value >> 1) ^ (0 - (value & 1));
}

} // namespace

auto SampleList::pack(Prediction& prediction, const Sample& sample, uint8_t* out) -> uint8_t* {
  const auto index = static_cast<uint32_t>(sample.stream_bits);
  Prediction::Stream& stream = prediction.stream(index);
  const uint64_t offset = sample.offset_bits;
  const auto dts = static_cast<uint64_t>(sample.dts);

  uint32_t header = std::min(index, LONG_STREAM) << STREAM_SHIFT;
  if (sample.is_keyframe) header |= KEYFRAME;
  if (offset == prediction.offset_end)
    header |= FOLLOWS_LAST;
  else if (offset == stream.offset_end)
    header |= FOLLOWS_STREAM;
  if (sample.duration == stream.duration) header |= SAME_DURATION;
  if (dts == stream.dts_end) header |= NO_GAP;
  if (sample.crypto == stream.nextCrypto()) header |= NEXT_CRYPTO;

  const uint32_t size_width =
      sample.size == stream.size ? 0 : (static_cast<uint32_t>(std::bit_width(sample.size | 1u)) + 7) / 8;
  const auto raw_cts = static_cast<uint32_t>(sample.cts_offset);
  const uint32_t cts = (raw_cts << 1) ^ (0 - (raw_cts >> 31));
  const uint32_t cts_code = sample.cts_offset == stream.cts_offset ? 0 : 1u + (cts > 0xFF) + (cts > 0xFFFF);
  header |= size_width << SIZE_SHIFT | cts_code << CTS_SHIFT;

  const auto stored = static_cast<uint16_t>(header);
  memcpy(out, &stored, sizeof(stored));
  out += sizeof(stored);
  if (index >= LONG_STREAM) out = putVarint(out, index);
  out = putBytes(out, sample.size, size_width);
  out = putBytes(out, cts, CTS_WIDTHS[cts_code]);
  if (!(header & (FOLLOWS_LAST | FOLLOWS_STREAM))) out = putDifference(out, offset - stream.offset_end);
  if (!(header & SAME_DURATION)) out = putVarint(out, sample.duration);
  if (!(header & NO_GAP)) out = putDifference(out, dts - stream.dts_end);
  if (!(header & NEXT_CRYPTO)) out = putVarint(out, static_cast<uint32_t>(sample.crypto) + 1);

  prediction.update(stream, sample);
  return out;
}

inline auto SampleList::unpackHeader(const uint8_t*& in, uint32_t& index) -> uint32_t {
  uint16_t header = 0;
  memcpy(&header, in, sizeof(header));
  in += sizeof(header);
  index = uint32_t {header} >> STREAM_SHIFT;
  if (index == LONG_STREAM) index = static_cast<uint32_t>(getVarint(in));
  return header;
}

// The rest of a sample, after what `stream` had and what ended at `last_end`.
inline auto SampleList::unpackBody(const uint8_t* in, uint32_t header, const Prediction::Stream& stream,
                                   uint64_t last_end, Sample& sample) -> const uint8_t* {
  const uint32_t size_width = (header >> SIZE_SHIFT) & 7u;
  const uint32_t cts_code = (header >> CTS_SHIFT) & 3u;
  const uint32_t size = getBytes(in, size_width);
  const uint32_t cts = getBytes(in, CTS_WIDTHS[cts_code]);

  uint64_t offset = last_end;
  if (!(header & FOLLOWS_LAST)) {
    offset = stream.offset_end;
    if (!(header & FOLLOWS_STREAM)) offset += getDifference(in);
  }
  sample.offset_bits = offset;
  sample.is_keyframe = header & KEYFRAME;
  sample.size = size_width == 0 ? stream.size : size;
  sample.cts_offset = cts_code == 0 ? stream.cts_offset : static_cast<int32_t>((cts >> 1) ^ (0 - (cts & 1)));
  sample.duration = (header & SAME_DURATION) ? stream.duration : static_cast<uint32_t>(getVarint(in));
  sample.dts = static_cast<int64_t>(stream.dts_end + ((header & NO_GAP) ? 0 : getDifference(in)));
  sample.crypto = (header & NEXT_CRYPTO) ? stream.nextCrypto()
                                         : static_cast<int32_t>(static_cast<uint32_t>(getVarint(in)) - 1);
  return in;
}

void SampleList::packTail() {
  uint8_t packed[BLOCK_SIZE * MAX_PACKED_SIZE + SLACK];
  uint8_t* end = packed;
  prediction_.beginBlock();
  for (const Sample& sample : tail_) end = pack(prediction_, sample, end);
  tail_.clear();

  const auto size = static_cast<size_t>(end - packed);
  if (free_size_ < size + SLACK) {
    const size_t arena_size = std::max(next_arena_size_, size + SLACK);
    arenas_.push_back(std::make_unique_for_overwrite<uint8_t[]>(arena_size));
    free_ = arenas_.back().get();
    free_size_ = arena_size;
    next_arena_size_ = std::min(next_arena_size_ * 2, MAX_ARENA);
  }
  memcpy(free_, packed, size);
  blocks_.push_back(free_);
  free_ += size;
  free_size_ -= size;
}

auto SampleList::firstOf(size_t block) const -> Sample {
  if (block == blocks_.size()) return tail_.front();
  // The one sample no other in the block bears on.
  Sample sample;
  uint32_t index = 0;
  const uint8_t* in = blocks_[block];
  const uint32_t header = unpackHeader(in, index);
  unpackBody(in, header, Prediction::Stream {}, 0, sample);
  sample.stream_bits = index;
  return sample;
}

void SampleList::clear() {
  arenas_.clear();
  free_ = nullptr;
  free_size_ = 0;
  next_arena_size_ = MIN_ARENA;
  blocks_.clear();
  tail_.clear();
  cursor_.reset();
}

void SampleList::Cursor::load(const SampleList& list, size_t block) {
  if (!samples_) samples_ = std::make_unique<Sample[]>(BLOCK_SIZE);
  prediction_.beginBlock();
  const uint8_t* in = list.blocks_[block];
  for (size_t i = 0; i < BLOCK_SIZE; ++i) {
    Sample& sample = samples_[i];
    uint32_t index = 0;
    const uint32_t header = unpackHeader(in, index);
    Prediction::Stream& stream = prediction_.stream(index);
    in = unpackBody(in, header, stream, prediction_.offset_end, sample);
    sample.stream_bits = index;
    prediction_.update(stream, sample);
  }
  block_ = block;
}

} // namespace openmedia::bmff
