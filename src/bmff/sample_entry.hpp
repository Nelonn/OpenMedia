#pragma once

// What the four-CC of a sample entry says about the codec inside.

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include <openmedia/codec_defs.h>
#include <openmedia/track.hpp>

namespace openmedia::bmff {

auto detectFontCodec(std::string_view mime, std::string_view name) -> OMCodecId;
auto isAvcVariant(uint32_t fmt) -> bool;
auto isDolbyVisionAvcVariant(uint32_t fmt) -> bool;
auto isHevcVariant(uint32_t fmt) -> bool;
auto isDolbyVisionHevcVariant(uint32_t fmt) -> bool;
auto isVvcVariant(uint32_t fmt) -> bool;
auto isEncryptedEntry(uint32_t fmt) -> bool;
auto isMp4aVariant(uint32_t fmt) -> bool;
auto isPcmVariant(uint32_t fmt) -> bool;

// QuickTime sound four-CCs carry the layout. A `wave/enda` box may flip the endianness,
// so that is resolved separately.
enum class PcmLayout : uint8_t { Unknown,
                                 U8,
                                 S16,
                                 S24,
                                 S32,
                                 F32,
                                 F64 };

auto pcmLayoutOf(uint32_t fmt) -> PcmLayout;

// `sowt` ("twos" reversed) is the only inherently little-endian code; every
// other QuickTime PCM four-CC is big-endian unless `enda` says otherwise.
auto pcmDefaultLittleEndian(uint32_t fmt) -> bool;

// OM_CODEC_NONE for layouts this codec set has no id for (big-endian float).
// Reporting the track as unsupported beats decoding it as noise.
auto pcmCodecId(PcmLayout layout, bool little_endian) -> OMCodecId;

auto pcmBitDepth(PcmLayout layout) -> uint32_t;

// ISO 23003-5 PCM: the layout in the configuration rather than the four-CC.
void parsePcmC(std::span<const uint8_t> body, uint32_t entry_fmt, Track& track);

auto dtsProfile(uint32_t fmt) -> std::optional<OMProfile>;

// SMPTE ST 2019-1 (VC-3): every frame opens with a header prefix and carries its
// compression ID at 0x28, which alone tells DNxHD from each DNxHR profile.
auto vc3Profile(uint32_t cid) -> OMProfile;

auto proresProfile(uint32_t fmt) -> std::optional<OMProfile>;

// Linear PCM, where a "sample" is one audio frame of a few bytes and any run of them decodes alike.
auto isLinearPcm(OMCodecId codec) -> bool;

// `esds` and friends appear under both audio and video entries, so the kind travels with
// the recursion.
enum class SampleEntryKind : uint8_t { None,
                                       Mp4aAudio,
                                       AlacAudio,
                                       Pcm,
                                       OtherAudio,
                                       Mpeg4Video,
                                       OtherVideo };

auto isAudioEntry(SampleEntryKind kind) -> bool;

} // namespace openmedia::bmff
