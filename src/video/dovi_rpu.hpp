#pragma once

#include <openmedia/video.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace openmedia::dovi {

// Reads the Dolby Vision reference processing units (RPUs) of one stream. An RPU may refer to
// mappings sent with an earlier one, so there is one parser per stream, fed in decoding order.
class RpuParser {
public:
  // The RPU of an H.265 access unit in Annex B form, a NAL unit of type 62. Null where the packet
  // carries none that can be read.
  auto parseHevc(std::span<const uint8_t> packet) -> std::shared_ptr<const OMDolbyVisionMetadata>;

  // The RPU of an AV1 temporal unit, in a metadata OBU. It belongs to the picture the unit shows.
  auto parseAv1(std::span<const uint8_t> packet) -> std::shared_ptr<const OMDolbyVisionMetadata>;

  // An AV1 ITU-T T.35 metadata message, from its country code on. Null for other messages.
  auto parseT35(std::span<const uint8_t> message) -> std::shared_ptr<const OMDolbyVisionMetadata>;

  // The RPU itself: from its type to the terminating 0x80, without emulation prevention.
  auto parseRpu(std::span<const uint8_t> rpu) -> std::shared_ptr<const OMDolbyVisionMetadata>;

  // For a seek: what comes next refers to nothing before it.
  void reset();

private:
  using Curves = std::array<OMDolbyVisionCurve, 3>;

  std::array<std::optional<Curves>, 16> mappings_;
  // The colour description last sent, which a compressed RPU leaves out.
  std::optional<OMDolbyVisionMetadata> color_;
};

} // namespace openmedia::dovi
