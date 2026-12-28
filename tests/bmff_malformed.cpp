// Damaged MP4 files the demuxer has to turn down, or read what is left of, in no time and little
// memory: boxes nested without end, which used to overflow the stack, and a `trun` that counts
// billions of samples it has no records for. And a sound but rare one: a `traf` of no samples,
// which used to take the encryption off those before it. Made here, byte by byte.
//
// Usage: bmff_malformed
// Exit codes: 0 pass, 1 fail.

#include <openmedia/format_api.hpp>
#include <openmedia/format_registry.hpp>
#include <openmedia/io.hpp>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

using namespace openmedia;

namespace {

using Bytes = std::vector<uint8_t>;

int failures = 0;

void fail(const std::string& what) {
  std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  ++failures;
}

auto operator+(Bytes a, const Bytes& b) -> Bytes {
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

auto u32(uint32_t v) -> Bytes {
  return {static_cast<uint8_t>(v >> 24), static_cast<uint8_t>(v >> 16), static_cast<uint8_t>(v >> 8),
          static_cast<uint8_t>(v)};
}

auto box(std::string_view type, const Bytes& body) -> Bytes {
  return u32(static_cast<uint32_t>(body.size() + 8)) + Bytes(type.begin(), type.end()) + body;
}

auto zeros(size_t n) -> Bytes { return Bytes(n, 0); }

// One Opus track, whose samples are in fragments.
auto fragmentedHeader(bool encrypted = false) -> Bytes {
  const Bytes tkhd = box("tkhd", zeros(12) + u32(1) + zeros(68));
  const Bytes mdhd = box("mdhd", zeros(12) + u32(48000) + zeros(8));
  const Bytes hdlr = box("hdlr", zeros(8) + Bytes {'s', 'o', 'u', 'n'} + zeros(13));
  Bytes sound = zeros(16) + Bytes {0, 2, 0, 16, 0, 0, 0, 0} + u32(48000u << 16);
  if (encrypted) {
    const Bytes frma = box("frma", Bytes {'O', 'p', 'u', 's'});
    const Bytes schm = box("schm", zeros(4) + Bytes {'c', 'e', 'n', 'c'} + u32(0x10000));
    const Bytes tenc = box("tenc", zeros(6) + Bytes {1, 8} + zeros(16));
    sound = std::move(sound) + box("sinf", frma + schm + box("schi", tenc));
  }
  const Bytes entry = box(encrypted ? "enca" : "Opus", sound);
  const Bytes stbl = box("stbl", box("stsd", zeros(4) + u32(1) + entry));
  const Bytes trak = box("trak", tkhd + box("mdia", mdhd + hdlr + box("minf", stbl)));
  const Bytes mvhd = box("mvhd", zeros(12) + u32(1000) + zeros(84));
  const Bytes trex = box("trex", zeros(4) + u32(1) + u32(1) + zeros(12));
  return box("moov", mvhd + trak + box("mvex", trex));
}

// A `trun` with no per-sample records: every sample is as `tfhd` says.
auto fragment(uint32_t sample_count, uint32_t sample_size) -> Bytes {
  const Bytes tfhd = box("tfhd", u32(0x020018) + u32(1) + u32(960) + u32(sample_size));
  const Bytes trun = box("trun", u32(0) + u32(sample_count));
  return box("moof", box("traf", tfhd + trun));
}

// Opens `file` and returns how many packets it gives, or -1 when it does not open.
auto countPackets(const std::string& what, const Bytes& file) -> int64_t {
  FormatRegistry registry;
  registerBuiltInFormats(&registry);
  const auto demuxer = registry.createDecoder(OM_CONTAINER_MP4);

  const auto start = std::chrono::steady_clock::now();
  int64_t packets = -1;
  if (demuxer->open(InputStream::createMemoryStream(file)) == OM_SUCCESS) {
    packets = 0;
    while (demuxer->readPacket().isOk()) ++packets;
  }
  if (std::chrono::steady_clock::now() - start > std::chrono::seconds(2)) fail(what + " took over 2 seconds");
  return packets;
}

void nestedBoxes() {
  constexpr uint32_t DEPTH = 200'000;
  Bytes file;
  for (uint32_t i = 0; i < DEPTH; ++i) {
    file = std::move(file) + u32(8 * (DEPTH - i)) + Bytes {'m', 'o', 'o', 'v'};
  }
  if (countPackets("nested boxes", file) != -1) fail("nested boxes opened");
}

void hugeSampleCounts() {
  // What the file has room for is read, whatever the count.
  const Bytes sized = fragmentedHeader() + fragment(UINT32_MAX, 100) + box("mdat", zeros(1000));
  const int64_t with_bytes = countPackets("a huge trun", sized);
  if (with_bytes < 10 || with_bytes > static_cast<int64_t>(sized.size() / 100)) {
    fail("a huge trun gave " + std::to_string(with_bytes) + " packets");
  }

  const int64_t empty = countPackets("a huge trun of empty samples",
                                     fragmentedHeader() + fragment(UINT32_MAX, 0) + box("mdat", zeros(1000)));
  if (empty > 10'000) fail("a huge trun of empty samples gave " + std::to_string(empty) + " packets");

  const int64_t sane = countPackets("a small trun",
                                    fragmentedHeader() + fragment(5, 100) + box("mdat", zeros(1000)));
  if (sane != 5) fail("a small trun gave " + std::to_string(sane) + " packets, expected 5");
}

// The samples of the first fragment stay protected after a second that has none.
void emptyFragmentKeepsEncryption() {
  const Bytes tfhd = box("tfhd", u32(0x020018) + u32(1) + u32(960) + u32(100));
  const Bytes senc = box("senc", u32(0) + u32(5) + zeros(5 * 8));
  const Bytes full = box("moof", box("traf", tfhd + box("trun", u32(0) + u32(5)) + senc));
  const Bytes empty = box("moof", box("traf", box("tfhd", u32(0x030000) + u32(1))));
  const Bytes file = fragmentedHeader(true) + full + box("mdat", zeros(1000)) + empty;

  FormatRegistry registry;
  registerBuiltInFormats(&registry);
  const auto demuxer = registry.createDecoder(OM_CONTAINER_MP4);
  int encrypted = 0;
  if (demuxer->open(InputStream::createMemoryStream(file)) == OM_SUCCESS) {
    for (auto packet = demuxer->readPacket(); packet.isOk(); packet = demuxer->readPacket()) {
      if (packet.unwrap().encryption) ++encrypted;
    }
  }
  if (encrypted != 5) fail("an empty traf left " + std::to_string(encrypted) + " packets encrypted, expected 5");
}

} // namespace

auto main() -> int {
  nestedBoxes();
  hugeSampleCounts();
  emptyFragmentKeepsEncryption();
  if (failures == 0) std::puts("ok");
  return failures == 0 ? 0 : 1;
}
