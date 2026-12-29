#pragma once

#include <openmedia/codec_defs.h>
#include <openmedia/macro.h>

#include <cstdint>
#include <optional>
#include <span>

namespace openmedia {

// The brightness one picture says it has, from its HDR10+ (SMPTE ST 2094-40) metadata, in nits:
// of its first window, which is the whole picture.
struct OPENMEDIA_ABI Hdr10PlusMetadata {
  double target_peak = 0.0; // of the display the picture was graded for
  double max_r = 0.0;
  double max_g = 0.0;
  double max_b = 0.0;
  double average = 0.0;
};

// Finds the HDR10+ message in a packet of a video track, as a demuxer hands it out: no decoder is
// needed. Empty where the picture carries none.
OPENMEDIA_ABI auto readHdr10Plus(OMCodecId codec, std::span<const uint8_t> packet) -> std::optional<Hdr10PlusMetadata>;

} // namespace openmedia
