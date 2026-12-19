#pragma once

#include <cstdint>
#include <memory>
#include <openmedia/codec_defs.h>
#include <openmedia/error.h>
#include <openmedia/macro.h>
#include <span>
#include <vector>

namespace openmedia {

// IEC 61937 framing for compressed-audio passthrough: wraps demuxed packets into the bursts
// an S/PDIF or HDMI receiver decodes itself. The bursts are written to the audio output as if
// they were 16-bit PCM, at the rate and channel count the packer reports, with nothing in
// between resampling, mixing or changing the volume.
//
// Supported: Dolby TrueHD, which travels as MAT frames of 24 access units over the HDMI
// high-bitrate link (8 channels at 192 kHz, or 176.4 kHz for 44.1 kHz-family streams).
class OPENMEDIA_ABI SpdifPacker {
public:
  virtual ~SpdifPacker() = default;

  // One demuxer packet: one or more whole access units. Packets go in decode order; after a
  // seek call reset() first.
  virtual auto push(std::span<const uint8_t> packet) -> OMError = 0;

  // Moves the next finished burst into `burst`: interleaved 16-bit samples, little-endian
  // unless the packer was made big-endian. False while none is ready, which for TrueHD is
  // most of the time: one burst holds 24 access units.
  virtual auto pop(std::vector<uint8_t>& burst) -> bool = 0;

  // The output to open: frames per second and channels of 16-bit samples. 0 until the first
  // packet says what the stream is.
  virtual auto sampleRate() const -> uint32_t = 0;
  virtual auto channels() const -> uint32_t = 0;

  // Drops everything partly assembled or not yet popped.
  virtual void reset() = 0;
};

// Null when `codec` has no IEC 61937 framing here.
OPENMEDIA_ABI auto createSpdifPacker(OMCodecId codec, bool big_endian = false)
    -> std::unique_ptr<SpdifPacker>;

} // namespace openmedia
