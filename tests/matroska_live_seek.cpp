// Seeking in Matroska written live: a Segment of unknown size and no Cues, as a muxer writing to
// an output it cannot seek back in leaves it. Read whole (its length known), the demuxer finds
// the cluster by binary search over positions and reads a small part of the file; read while it
// still grows (no length), it walks the clusters from the start, and still lands right.
//
// The file is made here: 400 seconds of 8 kHz mono 16-bit PCM in quarter-second packets, through
// the library's own Matroska muxer, which cuts audio-only clusters at one second.
//
// Usage: matroska_live_seek
// Exit codes: 0 pass, 1 fail.

#include <openmedia/format_api.hpp>
#include <openmedia/format_registry.hpp>
#include <openmedia/io.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace openmedia;

namespace {

int failures = 0;

void fail(const std::string& what) {
  std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  ++failures;
}

void expectEqual(const std::string& what, int64_t got, int64_t expected) {
  if (got != expected) fail(what + " is " + std::to_string(got) + ", expected " + std::to_string(expected));
}

constexpr int SAMPLE_RATE = 8000;
constexpr int PACKET_SAMPLES = SAMPLE_RATE / 4;
constexpr int SECONDS = 400;
constexpr int PACKETS = SECONDS * 4;

// An output that cannot seek, so the muxer cannot go back to give the segment its size.
class LiveOutput final : public OutputStream {
  std::vector<uint8_t>& data_;

public:
  explicit LiveOutput(std::vector<uint8_t>& data) : data_(data) {}

  auto write(std::span<const uint8_t> bytes) -> size_t override {
    data_.insert(data_.end(), bytes.begin(), bytes.end());
    return bytes.size();
  }
  auto tell() const -> int64_t override { return static_cast<int64_t>(data_.size()); }
  auto isValid() const -> bool override { return true; }
  auto canSeek() const -> bool override { return false; }
  auto seek(int64_t, Whence) -> bool override { return false; }
  auto flush() -> bool override { return true; }
};

struct Counters {
  int64_t bytes = 0;
  int64_t reads = 0;
};

// Memory read through a stream that counts what is read and may hide its length, as a download
// still in progress does.
class CountingInput final : public InputStream {
  const std::vector<uint8_t>& data_;
  Counters& counters_;
  bool report_size_;
  int64_t pos_ = 0;

public:
  CountingInput(const std::vector<uint8_t>& data, Counters& counters, bool report_size)
      : data_(data), counters_(counters), report_size_(report_size) {}

  auto read(std::span<uint8_t> buffer) -> size_t override {
    const auto left = static_cast<size_t>(std::max<int64_t>(static_cast<int64_t>(data_.size()) - pos_, 0));
    const size_t n = std::min(buffer.size(), left);
    std::memcpy(buffer.data(), data_.data() + pos_, n);
    pos_ += static_cast<int64_t>(n);
    counters_.bytes += static_cast<int64_t>(n);
    ++counters_.reads;
    return n;
  }
  auto tell() const -> int64_t override { return pos_; }
  auto isEOF() const -> bool override { return pos_ >= static_cast<int64_t>(data_.size()); }
  auto isValid() const -> bool override { return true; }
  auto skip(size_t bytes) -> bool override { return seek(static_cast<int64_t>(bytes), Whence::CUR); }
  auto canSeek() const -> bool override { return true; }
  auto seek(int64_t pos, Whence whence) -> bool override {
    const int64_t base = whence == Whence::BEG ? 0 : whence == Whence::CUR ? pos_ : static_cast<int64_t>(data_.size());
    if (base + pos < 0) return false;
    pos_ = base + pos;
    return true;
  }
  auto size() const -> int64_t override { return report_size_ ? static_cast<int64_t>(data_.size()) : -1; }
};

auto muxLive(const FormatRegistry& formats) -> std::vector<uint8_t> {
  std::vector<uint8_t> out;
  auto muxer = formats.createEncoder(OM_CONTAINER_MKV);
  if (!muxer || muxer->open(std::make_unique<LiveOutput>(out)) != OM_SUCCESS) {
    fail("muxer does not open");
    return {};
  }
  Track track;
  track.format.type = OM_MEDIA_AUDIO;
  track.format.codec_id = OM_CODEC_PCM_S16LE;
  track.format.audio = {.sample_rate = SAMPLE_RATE, .channels = 1, .bit_depth = 16};
  track.time_base = {1, SAMPLE_RATE};
  const int32_t index = muxer->addTrack(track);
  for (int p = 0; p < PACKETS; ++p) {
    Packet packet;
    packet.allocate(PACKET_SAMPLES * 2);
    // Every byte has its top bit set, so no element id turns up inside the samples.
    for (size_t i = 0; i < packet.bytes.size(); ++i) packet.bytes[i] = static_cast<uint8_t>(0x80 | ((i * 31 + p) & 0x7F));
    packet.stream_index = index;
    packet.pts = packet.dts = static_cast<int64_t>(p) * PACKET_SAMPLES;
    packet.duration = PACKET_SAMPLES;
    packet.is_keyframe = true;
    if (muxer->writePacket(packet) != OM_SUCCESS) {
      fail("packet " + std::to_string(p) + " refused");
      return {};
    }
  }
  if (muxer->finalize() != OM_SUCCESS) fail("finalize failed");
  return out;
}

auto find(const std::vector<uint8_t>& data, std::initializer_list<uint8_t> id) -> size_t {
  const auto it = std::search(data.begin(), data.end(), id.begin(), id.end());
  return it == data.end() ? std::string::npos : static_cast<size_t>(it - data.begin());
}

// What the file must be for the test to mean anything: a segment of unknown size, no cues.
auto isLiveShaped(const std::vector<uint8_t>& file) -> bool {
  const size_t segment = find(file, {0x18, 0x53, 0x80, 0x67});
  if (segment == std::string::npos || segment + 12 > file.size()) {
    fail("no Segment");
    return false;
  }
  constexpr uint8_t UNKNOWN[8] = {0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  if (!std::equal(UNKNOWN, UNKNOWN + 8, file.begin() + static_cast<std::ptrdiff_t>(segment + 4))) {
    fail("the Segment has a size; the muxer gave it one on an output that cannot seek");
    return false;
  }
  if (find(file, {0x1C, 0x53, 0xBB, 0x6B}) != std::string::npos) {
    fail("the file has Cues");
    return false;
  }
  return true;
}

auto micros(const Packet& packet, Rational tb) -> int64_t { return packet.pts * 1'000'000 * tb.num / tb.den; }

// Seeks to `target_us`, checks where reading resumes and that it goes on to the end, and returns
// the bytes the seek and the first packet after it read.
auto seekAndRead(Demuxer& demuxer, Counters& counters, const std::string& name, int64_t target_us,
                 SeekMode mode, int64_t expected_us) -> int64_t {
  const Rational tb = demuxer.tracks().at(0).time_base;
  const int64_t before = counters.bytes;
  if (const OMError err = demuxer.seek(-1, target_us, mode); err != OM_SUCCESS) {
    fail(name + ": seek failed with " + std::to_string(static_cast<int>(err)));
    return -1;
  }
  auto first = demuxer.readPacket();
  const int64_t spent = counters.bytes - before;
  if (!first) {
    fail(name + ": nothing to read after the seek");
    return spent;
  }
  const int64_t first_us = micros(std::move(first).unwrap(), tb);
  expectEqual(name + ": first packet after the seek, us", first_us, expected_us);

  // Reading goes on cluster after cluster to the end of the file.
  int64_t last_us = first_us;
  int64_t count = 1;
  for (;;) {
    auto next = demuxer.readPacket();
    if (!next) break;
    const int64_t us = micros(std::move(next).unwrap(), tb);
    if (us != last_us + 250'000) {
      fail(name + ": packet at " + std::to_string(us) + " us follows " + std::to_string(last_us));
      break;
    }
    last_us = us;
    ++count;
  }
  expectEqual(name + ": packets read after the seek", count, (SECONDS * 1'000'000LL - expected_us) / 250'000);
  expectEqual(name + ": last packet, us", last_us, SECONDS * 1'000'000LL - 250'000);
  return spent;
}

auto openCounting(const FormatRegistry& formats, const std::vector<uint8_t>& file, Counters& counters,
                  bool report_size, const std::string& name) -> std::unique_ptr<Demuxer> {
  auto demuxer = formats.createDecoder(OM_CONTAINER_MKV);
  if (!demuxer || demuxer->open(std::make_unique<CountingInput>(file, counters, report_size)) != OM_SUCCESS) {
    fail(name + ": does not open");
    return nullptr;
  }
  if (demuxer->tracks().size() != 1) {
    fail(name + ": " + std::to_string(demuxer->tracks().size()) + " tracks");
    return nullptr;
  }
  return demuxer;
}

// The length is known: seeks by binary search, which reads a few clusters' worth, not the file.
void knownLength(const FormatRegistry& formats, const std::vector<uint8_t>& file) {
  const std::string name = "known length";
  Counters counters;
  auto demuxer = openCounting(formats, file, counters, true, name);
  if (!demuxer) return;
  const auto size = static_cast<int64_t>(file.size());

  const int64_t spent = seekAndRead(*demuxer, counters, name + ", near the end", 380'500'000,
                                    SeekMode::PREVIOUS_SYNC, 380'000'000);
  std::printf("%s: seek near the end read %lld of %lld bytes\n", name.c_str(), static_cast<long long>(spent),
              static_cast<long long>(size));
  // A walk reads 95% of the file to get there; the search, a few clusters of 16 kB.
  if (spent < 0 || spent > size / 20) fail(name + ": the seek read " + std::to_string(spent) + " bytes");

  seekAndRead(*demuxer, counters, name + ", next sync", 200'100'000, SeekMode::NEXT_SYNC, 201'000'000);
  seekAndRead(*demuxer, counters, name + ", closest sync", 123'600'000, SeekMode::CLOSEST_SYNC, 124'000'000);
  seekAndRead(*demuxer, counters, name + ", to the start", 0, SeekMode::PREVIOUS_SYNC, 0);
  seekAndRead(*demuxer, counters, name + ", into the last cluster", 399'900'000, SeekMode::PREVIOUS_SYNC,
              399'000'000);
  seekAndRead(*demuxer, counters, name + ", past the end", 500'000'000, SeekMode::PREVIOUS_SYNC, 399'000'000);
}

// The length is not known yet: walks the clusters in order and lands where the search would.
void unknownLength(const FormatRegistry& formats, const std::vector<uint8_t>& file) {
  const std::string name = "unknown length";
  Counters counters;
  auto demuxer = openCounting(formats, file, counters, false, name);
  if (!demuxer) return;

  seekAndRead(*demuxer, counters, name + ", near the end", 380'500'000, SeekMode::PREVIOUS_SYNC, 380'000'000);
  seekAndRead(*demuxer, counters, name + ", to the start", 0, SeekMode::PREVIOUS_SYNC, 0);
}

} // namespace

auto main() -> int {
  FormatRegistry formats;
  registerBuiltInFormats(&formats);

  const std::vector<uint8_t> file = muxLive(formats);
  if (file.empty() || !isLiveShaped(file)) {
    std::fprintf(stderr, "%d failure(s)\n", failures + (failures == 0));
    return 1;
  }

  knownLength(formats, file);
  unknownLength(formats, file);

  if (failures) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::printf("PASS\n");
  return 0;
}
