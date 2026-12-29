#include <openmedia/hdr10_plus.hpp>

#include <util/bit_reader.hpp>

#include <algorithm>
#include <array>
#include <vector>

namespace openmedia {

auto readHdr10Plus(OMCodecId codec, std::span<const uint8_t> packet) -> std::optional<Hdr10PlusMetadata> {
  // An ITU-T T.35 message: the United States, Samsung, ST 2094-40, application 4. It is looked for
  // by these bytes, wherever the codec puts it.
  static constexpr std::array<uint8_t, 6> HEADER {0xB5, 0x00, 0x3C, 0x00, 0x01, 0x04};
  const auto found = std::search(packet.begin(), packet.end(), HEADER.begin(), HEADER.end());
  if (found == packet.end()) return std::nullopt;

  // Only the front of the message is read, and that is within this: three windows, the largest table
  // of the display's peak luminance (31 x 31) and a distribution are 579 bytes, half as much again
  // with emulation prevention.
  constexpr size_t MESSAGE_BYTES = 1024;
  std::span<const uint8_t> message(found + HEADER.size(), packet.end());
  message = message.first(std::min(message.size(), MESSAGE_BYTES));
  std::vector<uint8_t> rbsp;
  if (codec == OM_CODEC_H264 || codec == OM_CODEC_H265 || codec == OM_CODEC_VVC) {
    rbsp = nalToRbsp(message);
    message = rbsp;
  }

  BitReader bits(message);
  if (bits.readBits(8) > 1) return std::nullopt; // application_version: later ones mean other things
  const uint32_t windows = bits.readBits(2);
  if (windows < 1 || windows > 3) return std::nullopt;
  // Every window past the first is placed: four corners, a centre, an angle, three axes and a flag.
  bits.skipBits((windows - 1) * (16 * 4 + 16 * 2 + 8 + 16 * 3 + 1));

  Hdr10PlusMetadata metadata;
  metadata.target_peak = bits.readBits(27);
  if (bits.readFlag()) { // the display's actual peak luminance
    const uint32_t rows = bits.readBits(5);
    const uint32_t columns = bits.readBits(5);
    bits.skipBits(rows * columns * 4);
  }
  // Fractions of 10 000 nits in steps of a hundred-thousandth.
  constexpr double NITS = 10000.0 / 100000.0;
  metadata.max_r = bits.readBits(17) * NITS;
  metadata.max_g = bits.readBits(17) * NITS;
  metadata.max_b = bits.readBits(17) * NITS;
  metadata.average = bits.readBits(17) * NITS;
  if (!bits.ok()) return std::nullopt;

  // ST 2094-40 B.3: a brightest component left out is the last value of the distribution.
  double brightest = 0.0;
  const uint32_t percentiles = bits.readBits(4);
  for (uint32_t i = 0; i < percentiles; ++i) {
    bits.skipBits(7);
    brightest = bits.readBits(17) * NITS;
  }
  if (bits.ok()) {
    for (double* component : {&metadata.max_r, &metadata.max_g, &metadata.max_b}) {
      if (*component <= 0.0) *component = brightest;
    }
  }
  return metadata;
}

} // namespace openmedia
