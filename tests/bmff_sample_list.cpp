// The packed list of samples behind the MP4 demuxer gives back what was put in: ordinary runs,
// more streams than fit the short form, and values at the ends of their ranges, in any order of
// access.
//
// Usage: bmff_sample_list
// Exit codes: 0 pass, 1 fail.

#include <bmff/sample_list.hpp>

#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

using openmedia::bmff::Sample;
using openmedia::bmff::SampleList;

namespace {

int failures = 0;

void fail(const char* what, size_t index) {
  std::fprintf(stderr, "FAIL: %s at %zu\n", what, index);
  ++failures;
}

auto same(const Sample& a, const Sample& b) -> bool {
  return a.dts == b.dts && a.offset_bits == b.offset_bits && a.stream_bits == b.stream_bits &&
         a.is_keyframe == b.is_keyframe && a.size == b.size && a.duration == b.duration &&
         a.cts_offset == b.cts_offset && a.crypto == b.crypto;
}

void roundTrip(const char* what, const std::vector<Sample>& samples, std::mt19937_64& random) {
  SampleList list;
  for (size_t i = 0; i < samples.size(); ++i) {
    list.push_back(samples[i]);
    if (!same(list.back(), samples[i]) || list.size() != i + 1) return fail(what, i);
  }
  for (size_t i = 0; i < samples.size(); ++i) {
    if (!same(list[i], samples[i])) return fail(what, i);
  }
  SampleList::Cursor cursor;
  for (size_t i = 0; i < samples.size(); ++i) {
    const size_t at = random() % samples.size();
    if (!same(list[at], samples[at]) || !same(cursor.at(list, i), samples[i])) return fail(what, at);
  }
  for (size_t i = 0; i <= samples.size(); i += 1 + samples.size() / 500) {
    size_t position = 0;
    // The list has no say in what orders it, so any numbering will do: here, the offsets.
    const auto before = [&](const Sample& sample) { return sample.offset_bits < i; };
    if (samples.front().offset_bits == 0 && samples.back().offset_bits == samples.size() - 1) {
      position = list.partitionPoint(before);
      if (position != i) return fail("partitionPoint", i);
    }
  }
  list.clear();
  if (!list.empty() || list.size() != 0) fail("clear", 0);
  list.push_back(samples.front());
  if (!same(list[0], samples.front())) fail("reuse", 0);
}

} // namespace

auto main() -> int {
  std::mt19937_64 random(1);

  std::vector<Sample> ordered;
  for (int64_t i = 0; i < 5000; ++i) ordered.emplace_back(i, 1, i * 10, 0, 10, i % 60 == 0, -1);
  // Whole blocks, one sample to either side of them, and next to nothing.
  for (const size_t size : {size_t {1}, size_t {2}, size_t {127}, size_t {128}, size_t {129}, size_t {256}, size_t {257}, ordered.size()}) {
    roundTrip("ordered", {ordered.begin(), ordered.begin() + static_cast<ptrdiff_t>(size)}, random);
  }

  const int64_t times[] = {INT64_MIN, INT64_MAX, 0, -1, 1};
  const uint32_t sizes[] = {0, 1, 0xFF, 0x100, 0xFFFF, 0x10000, 0xFFFFFF, 0x1000000, UINT32_MAX};
  const int32_t offsets[] = {INT32_MIN, INT32_MAX, 0, -1, 1, 127, -128, 128, 32767, -32768, 32768};
  const int32_t streams[] = {0, 1, 30, 31, 32, 255, 256, static_cast<int32_t>(Sample::MAX_STREAMS)};
  const int32_t records[] = {-1, 0, 1, INT32_MAX - 1, INT32_MAX};
  const auto any = [&](const auto& values) { return values[random() % std::size(values)]; };
  std::vector<Sample> extreme;
  for (int i = 0; i < 20'000; ++i) {
    const bool wild = random() % 2 == 0;
    Sample sample(static_cast<int64_t>(wild ? random() & Sample::MAX_OFFSET : random() % 2 * Sample::MAX_OFFSET),
                  any(sizes), wild ? static_cast<int64_t>(random()) : any(times), any(offsets), any(sizes),
                  random() % 2 == 0, any(records));
    sample.setStreamIndex(any(streams));
    extreme.push_back(sample);
  }
  roundTrip("extreme", extreme, random);

  if (failures == 0) std::puts("ok");
  return failures == 0 ? 0 : 1;
}
