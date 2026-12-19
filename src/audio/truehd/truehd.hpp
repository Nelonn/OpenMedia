#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

// Dolby TrueHD access-unit framing: what a demuxer needs to cut a stream into access units
// and time them, and what IEC 61937 passthrough needs to pace them. Nothing here decodes.
//
// An access unit opens with four bytes: a check nibble, its own length in 16-bit words and
// a 16-bit input timing counter. Some access units carry a major sync right after, which is
// the only place the stream says what it is and the only place a decoder may start.
namespace openmedia::truehd {

constexpr uint32_t FORMAT_SYNC_TRUEHD = 0xF8726FBA;
// Meridian Lossless Packing, the DVD-Audio ancestor. Same framing, a different major sync.
constexpr uint32_t FORMAT_SYNC_MLP = 0xF8726FBB;

constexpr size_t ACCESS_UNIT_HEADER_SIZE = 4;
// The length field is 12 bits of 16-bit words.
constexpr size_t MAX_ACCESS_UNIT_SIZE = 0xFFF * 2;
// Without the extension words that may follow.
constexpr size_t MAJOR_SYNC_MIN_SIZE = 28;

struct AccessUnitHeader {
  size_t size = 0;           // the whole access unit in bytes, header included
  uint16_t input_timing = 0; // in samples, wrapping
  bool major_sync = false;   // a major sync follows the header
};

// What a major sync says about the stream. The presentation described is the richest one
// carried: the 8-channel one when present, else the 6-channel one.
struct StreamInfo {
  uint32_t format_info = 0;      // the 32 bits a `dmlp` box repeats
  uint32_t sample_rate = 0;
  uint32_t samples_per_unit = 0; // 40 at 48 kHz, doubling with each rate step
  uint32_t channels = 0;
  uint32_t channels_6ch = 0;     // the 6-channel presentation alone
  uint32_t channels_8ch = 0;     // 0 when the stream has no 8-channel presentation
  uint32_t peak_bitrate = 0;     // bits per second
  uint8_t substreams = 0;
  bool variable_rate = false;
  bool atmos = false;            // a fourth substream carrying the 16-channel presentation
  size_t major_sync_size = 0;    // bytes, checksum included
};

// Reads the four-byte header. Fails on lengths that cannot hold one, never on content.
auto readAccessUnitHeader(std::span<const uint8_t> bytes) -> std::optional<AccessUnitHeader>;

// Reads the major sync of an access unit that starts at bytes[0], verifying its checksum.
// Only TrueHD is described; an MLP major sync fails.
auto readMajorSync(std::span<const uint8_t> access_unit) -> std::optional<StreamInfo>;

// Fills rate, channels and unit length from format_info alone, as a `dmlp` box carries it.
auto describeFormatInfo(uint32_t format_info) -> std::optional<StreamInfo>;

// 48000 for ratebits 0, 96000 for 1, 192000 for 2, and the 44.1 kHz family from 8.
// 0 for anything reserved.
auto sampleRateFromBits(uint32_t ratebits) -> uint32_t;

// Total speakers of a 13-bit 8-channel (or 5-bit 6-channel) assignment.
auto channelsFromAssignment(uint32_t assignment) -> uint32_t;

// The check nibble: the access unit header and substream directory XOR down to 0xF. A 1-in-16
// test, enough to notice framing gone astray between major syncs. `substreams` comes from the
// last major sync.
auto checkAccessUnit(std::span<const uint8_t> access_unit, size_t major_sync_size,
                     uint32_t substreams) -> bool;

// Offset of the first access unit at or after `from` that carries a valid major sync, or
// bytes.size() when the rest holds none. Only checks what lies inside `bytes`: a unit whose
// major sync is cut off by the end is not found.
auto findMajorSync(std::span<const uint8_t> bytes, size_t from = 0) -> size_t;

} // namespace openmedia::truehd
