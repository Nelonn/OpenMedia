// The Dolby Vision RPU parser, on RPUs written here: no data files.

#include <video/dovi_rpu.hpp>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

int failures = 0;

void check(bool ok, const char* what) {
  if (ok) return;
  ++failures;
  std::fprintf(stderr, "FAILED: %s\n", what);
}

auto near(float a, double b) -> bool { return std::abs(a - b) < 1e-5; }

class BitWriter {
  std::vector<bool> bits_;

public:
  void u(uint64_t value, int count) {
    for (int i = count - 1; i >= 0; --i) bits_.push_back(((value >> i) & 1u) != 0);
  }
  void ue(uint32_t value) {
    int length = 0;
    while (((value + 1) >> length) > 1) ++length;
    u(0, length);
    u(value + 1, length + 1);
  }
  void coefficient(double value) {
    const auto fixed = static_cast<int64_t>(std::llround(value * (1 << 23)));
    const auto whole = static_cast<int32_t>(fixed >> 23);
    ue(whole > 0 ? static_cast<uint32_t>(2 * whole - 1) : static_cast<uint32_t>(-2 * whole));
    u(static_cast<uint64_t>(fixed - static_cast<int64_t>(whole) * (1 << 23)), 23);
  }
  void align() {
    while (bits_.size() % 8 != 0) bits_.push_back(false);
  }
  auto bytes() -> std::vector<uint8_t> {
    align();
    std::vector<uint8_t> out(bits_.size() / 8);
    for (size_t i = 0; i < bits_.size(); ++i) {
      if (bits_[i]) out[i / 8] |= static_cast<uint8_t>(0x80u >> (i % 8));
    }
    return out;
  }
};

// Luma in two polynomial pieces, blue-difference by a regression of the second order, red-difference
// left alone. With `earlier` it refers to the mapping sent before.
auto makeRpu(bool earlier, uint32_t max_pq) -> std::vector<uint8_t> {
  BitWriter w;
  w.u(2, 6);
  w.u(18, 11);
  w.u(1, 4);
  w.u(0, 4);
  w.u(1, 1);
  w.u(0, 1);
  w.u(0, 2);
  w.ue(23);
  w.u(1, 2);
  w.u(0, 1);
  w.ue(2);
  w.ue(2);
  w.ue(4);
  w.u(0, 1);
  w.u(0, 3);
  w.u(0, 1);
  w.u(1, 1); // no residual
  w.u(1, 1); // colour metadata
  w.u(earlier ? 1 : 0, 1);
  w.ue(0);
  if (!earlier) {
    w.ue(0);
    w.ue(0);
    w.ue(1);
    w.u(0, 10);
    w.u(256, 10);
    w.u(767, 10);
    for (int c = 0; c < 2; ++c) {
      w.ue(0);
      w.u(0, 10);
      w.u(1023, 10);
    }
    w.ue(0);
    w.ue(0);
    for (const double slope : {0.5, 1.25}) {
      w.ue(0);
      w.ue(1);
      w.coefficient(-0.125);
      w.coefficient(slope);
      w.coefficient(0.0625);
    }
    w.ue(1);
    w.u(1, 2);
    w.coefficient(0.25);
    for (int i = 0; i < 14; ++i) w.coefficient(i * 0.5 - 3.0);
    w.ue(0);
    w.ue(0);
    w.u(0, 1);
    w.coefficient(0.0);
    w.coefficient(1.0);
  }
  w.ue(0);
  w.ue(0);
  w.ue(1);
  for (int i = 0; i < 9; ++i) w.u(static_cast<uint16_t>(i % 2 == 0 ? 8192 : -4096), 16);
  for (int i = 0; i < 3; ++i) w.u(i == 0 ? 1u << 24 : 1u << 27, 32);
  for (int i = 0; i < 9; ++i) w.u(static_cast<uint16_t>(i % 4 == 0 ? 16384 : 0), 16);
  w.u(65535, 16);
  w.u(0, 64);
  w.u(12, 5);
  w.u(0, 6);
  w.u(7, 12);
  w.u(3079, 12);
  w.u(42, 10);
  w.ue(2);
  w.align();
  w.ue(1); // a level nobody asked for comes first
  w.u(255, 8);
  w.u(0xFF, 8);
  w.ue(5);
  w.u(1, 8);
  w.u(12, 12);
  w.u(max_pq, 12);
  w.u(1398, 12);
  w.u(0, 4);

  std::vector<uint8_t> out = w.bytes();
  uint32_t crc = 0xFFFFFFFFu;
  for (const uint8_t byte : out) {
    crc ^= static_cast<uint32_t>(byte) << 24;
    for (int bit = 0; bit < 8; ++bit) crc = (crc << 1) ^ ((crc & 0x80000000u) != 0 ? 0x04C11DB7u : 0u);
  }
  for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<uint8_t>(crc >> shift));
  out.push_back(0x80);
  return out;
}

auto toNal(const std::vector<uint8_t>& rpu) -> std::vector<uint8_t> {
  // A slice before it, as in a real access unit.
  std::vector<uint8_t> out {0, 0, 0, 1, 0x26, 0x01, 0xAF, 0x80, 0, 0, 0, 1, 0x7C, 0x01, 25};
  int zeros = 0;
  for (const uint8_t byte : rpu) {
    if (zeros >= 2 && byte <= 3) {
      out.push_back(3);
      zeros = 0;
    }
    out.push_back(byte);
    zeros = byte == 0 ? zeros + 1 : 0;
  }
  return out;
}

auto toT35(const std::vector<uint8_t>& rpu) -> std::vector<uint8_t> {
  BitWriter w;
  for (const uint8_t byte : {0xB5, 0x00, 0x3B, 0x00, 0x00, 0x08, 0x00}) w.u(byte, 8);
  w.u(0x01BE6841u, 27);
  const auto size = static_cast<uint32_t>(rpu.size());
  if (size > 255) {
    w.u((size >> 8) - 1, 8);
    w.u(1, 1);
  }
  w.u(size & 0xFFu, 8);
  w.u(0, 1);
  for (const uint8_t byte : rpu) w.u(byte, 8);
  return w.bytes();
}

auto toAv1(const std::vector<uint8_t>& rpu) -> std::vector<uint8_t> {
  // A temporal delimiter, a metadata OBU of another type with an extension byte, the RPU, and a frame.
  std::vector<uint8_t> out {0x12, 0x00, 0x2E, 0x00, 0x05, 0x01, 1, 2, 3, 4, 0x2A};
  std::vector<uint8_t> body = toT35(rpu);
  body.insert(body.begin(), 4);
  body.push_back(0x80);
  out.push_back(static_cast<uint8_t>((body.size() & 0x7Fu) | 0x80u));
  out.push_back(static_cast<uint8_t>(body.size() >> 7));
  out.insert(out.end(), body.begin(), body.end());
  out.insert(out.end(), {0x32, 0x01, 0x00});
  return out;
}

void checkMetadata(const std::shared_ptr<const OMDolbyVisionMetadata>& m, uint32_t max_pq, const char* what) {
  check(m != nullptr, what);
  if (!m) return;
  check(m->curves[0].num_pivots == 3 && near(m->curves[0].pivots[1], 0.25) && near(m->curves[0].pivots[2], 1023.0 / 1024.0),
        "pivots are sums of what is written");
  check(near(m->curves[0].pieces[0].polynomial[0], -0.125) && near(m->curves[0].pieces[1].polynomial[1], 1.25)
            && near(m->curves[0].pieces[1].polynomial[2], 0.0625),
        "polynomials");
  const auto& piece = m->curves[1].pieces[0];
  check(piece.mmr_order == 2 && near(piece.mmr_constant, 0.25) && near(piece.mmr[0][0], -3.0) && near(piece.mmr[1][6], 3.5),
        "the regression");
  check(m->curves[2].pieces[0].mmr_order == 0 && near(m->curves[2].pieces[0].polynomial[1], 1.0), "a linear piece");
  check(near(m->ycc_to_rgb[0][1], -0.5) && near(m->ycc_offset[0], 0.0625) && near(m->ycc_offset[2], 0.5)
            && near(m->rgb_to_lms[1][1], 1.0) && near(m->rgb_to_lms[0][1], 0.0),
        "the matrices");
  check(m->source_min_pq == 7 && m->source_max_pq == 3079, "the mastering display");
  check(m->has_light && m->min_pq == 12 && m->max_pq == max_pq && m->avg_pq == 1398, "the light of the picture");
}

} // namespace

auto main() -> int {
  using openmedia::dovi::RpuParser;
  const std::vector<uint8_t> whole = makeRpu(false, 2375);
  const std::vector<uint8_t> referring = makeRpu(true, 2000);

  RpuParser parser;
  check(parser.parseRpu(referring) == nullptr, "a mapping never sent is not made up");
  checkMetadata(parser.parseHevc(toNal(whole)), 2375, "an RPU in an H.265 access unit");
  checkMetadata(parser.parseRpu(referring), 2000, "an RPU that keeps the mapping before it");
  parser.reset();
  check(parser.parseRpu(referring) == nullptr, "a reset forgets the mapping");
  checkMetadata(parser.parseT35(toT35(whole)), 2375, "an RPU in an AV1 metadata message");

  const std::vector<uint8_t> unit = toAv1(whole);
  checkMetadata(parser.parseAv1(unit), 2375, "an RPU in an AV1 temporal unit");
  for (size_t size = 0; size + 3 < unit.size(); ++size) {
    check(parser.parseAv1({unit.data(), size}) == nullptr, "a truncated temporal unit");
  }

  std::vector<uint8_t> damaged = whole;
  damaged[20] ^= 0x10;
  check(parser.parseRpu(damaged) == nullptr, "an RPU whose checksum is wrong");
  for (size_t size = 0; size < whole.size(); ++size) {
    check(parser.parseRpu({whole.data(), size}) == nullptr, "a truncated RPU");
  }
  check(parser.parseHevc({}) == nullptr, "nothing at all");

  if (failures == 0) std::puts("ok");
  return failures == 0 ? 0 : 1;
}
