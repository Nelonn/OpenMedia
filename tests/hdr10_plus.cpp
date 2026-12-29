// The HDR10+ reader, on messages written here: no data files.

#include <openmedia/hdr10_plus.hpp>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

using namespace openmedia;

namespace {

int failures = 0;

void check(bool ok, const char* what) {
  if (ok) return;
  ++failures;
  std::fprintf(stderr, "FAILED: %s\n", what);
}

struct BitWriter {
  std::vector<uint8_t> bytes;
  int used = 0;

  void write(uint32_t value, int count) {
    for (int i = count - 1; i >= 0; --i) {
      if (used % 8 == 0) bytes.push_back(0);
      bytes.back() |= static_cast<uint8_t>(((value >> i) & 1u) << (7 - used % 8));
      ++used;
    }
  }
};

auto escape(const std::vector<uint8_t>& plain) -> std::vector<uint8_t> {
  std::vector<uint8_t> out;
  int zeros = 0;
  for (const uint8_t byte : plain) {
    if (zeros >= 2 && byte <= 3) {
      out.push_back(3);
      zeros = 0;
    }
    out.push_back(byte);
    zeros = byte == 0 ? zeros + 1 : 0;
  }
  return out;
}

void testHdr10Plus() {
  BitWriter message;
  for (const int byte : {0xB5, 0x00, 0x3C, 0x00, 0x01, 0x04, 0x01}) message.write(static_cast<uint32_t>(byte), 8);
  message.write(1, 2);     // windows
  message.write(1000, 27); // target
  message.write(0, 1);
  message.write(12345, 17);
  message.write(5, 17);
  message.write(0, 17);
  message.write(1000, 17);
  message.write(0, 32);
  for (const bool escaped : {false, true}) {
    std::vector<uint8_t> packet {1, 2, 3, 4};
    const std::vector<uint8_t> body = escaped ? escape(message.bytes) : message.bytes;
    packet.insert(packet.end(), body.begin(), body.end());
    const auto frame = readHdr10Plus(escaped ? OM_CODEC_H265 : OM_CODEC_AV1, packet);
    check(frame && std::abs(frame->max_r - 1234.5) < 1e-6 && std::abs(frame->max_g - 0.5) < 1e-6
              && frame->max_b == 0.0 && std::abs(frame->average - 100.0) < 1e-6 && frame->target_peak == 1000.0,
          escaped ? "HDR10+ with emulation prevention" : "HDR10+");
  }
  check(!readHdr10Plus(OM_CODEC_AV1, std::span(message.bytes).first(10)), "HDR10+ cut short");
  check(!readHdr10Plus(OM_CODEC_H265, {}), "no HDR10+");
}

// ST 2094-40 B.3, and an application version that is not HDR10+ as it is known.
void testDistribution() {
  for (const uint32_t version : {1u, 2u}) {
    BitWriter message;
    for (const int byte : {0xB5, 0x00, 0x3C, 0x00, 0x01, 0x04}) message.write(static_cast<uint32_t>(byte), 8);
    message.write(version, 8);
    message.write(1, 2);
    message.write(1000, 27);
    message.write(0, 1);
    for (const uint32_t value : {0u, 5000u, 0u, 1000u}) message.write(value, 17);
    message.write(2, 4);
    message.write(50, 7);
    message.write(200, 17);
    message.write(99, 7);
    message.write(7000, 17);
    const auto frame = readHdr10Plus(OM_CODEC_AV1, message.bytes);
    if (version > 1) check(!frame, "an unknown application version");
    else check(frame && frame->max_r == 700.0 && frame->max_g == 500.0 && frame->max_b == 700.0, "a maximum out of the distribution");
  }
}

// The display's peak luminance table comes before the brightness, and is by far the longest part.
void testPeakLuminanceTable() {
  for (const bool escaped : {false, true}) {
    BitWriter message;
    for (const int byte : {0xB5, 0x00, 0x3C, 0x00, 0x01, 0x04, 0x01}) message.write(static_cast<uint32_t>(byte), 8);
    message.write(1, 2);
    message.write(1000, 27);
    message.write(1, 1);
    message.write(25, 5);
    message.write(25, 5);
    for (int i = 0; i < 25 * 25; ++i) message.write(0, 4); // zeros: the most emulation prevention
    for (const uint32_t value : {1000u, 2000u, 3000u, 500u}) message.write(value, 17);
    message.write(0, 4);
    const auto frame = readHdr10Plus(escaped ? OM_CODEC_H265 : OM_CODEC_AV1, escaped ? escape(message.bytes) : message.bytes);
    check(frame && frame->max_r == 100.0 && frame->max_g == 200.0 && frame->max_b == 300.0 && frame->average == 50.0,
          "HDR10+ behind the largest luminance table");
  }
}

} // namespace

auto main() -> int {
  testHdr10Plus();
  testPeakLuminanceTable();
  testDistribution();
  return failures == 0 ? 0 : 1;
}
