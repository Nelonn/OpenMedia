#pragma once

// Common encryption, ISO/IEC 23001-7: keys, per-sample records, and carrying a subsample map over to
// Annex-B framing.

#include <bmff/track.hpp>

namespace openmedia::bmff {

// Widevine's DRM system id, singled out so a caller driving a Widevine CDM need not
// walk the headers of every system the content was packaged for.
inline constexpr uint8_t WIDEVINE_SYSTEM_ID[16] = {
    0xED, 0xEF, 0x8B, 0xA9, 0x79, 0xD6, 0x4A, 0xCE,
    0xA3, 0xC8, 0x27, 0xDC, 0xD5, 0x1D, 0x21, 0xED};

// Four bytes wide, matching AnnexBFilter -- and the width a protected sample's
// subsample map has to be shifted by.
inline constexpr uint32_t START_CODE_SIZE = 4;

// Above this, a 'seig' group description index names one in the enclosing `traf`
// rather than in `stbl` (ISO/IEC 14496-12 8.9.2.3).
inline constexpr uint32_t FRAGMENT_GROUP_BASE = 0x10000;

auto encryptionSchemeOf(uint32_t scheme_type) -> OMEncryptionScheme;

// TrackEncryptionBox. A `schm` names the scheme but not the key, so this box is what
// makes a track decryptable rather than merely known to be encrypted.
void parseTenc(std::span<const uint8_t> body, BMFFTrack& track);

// Only 'seig': a stream rotating keys points at these from `sbgp` instead of a new `tenc`.
void parseSgpd(std::span<const uint8_t> body, CryptoScope& scope);

// The 'seig' arm of SampleToGroupBox. Kept as runs, since one routinely covers a
// whole fragment.
void parseSeigGroups(std::span<const uint8_t> body, CryptoScope& scope);

// `stream_size` bounds the count: with a default size there is no table to bound it against.
void parseSaiz(std::span<const uint8_t> body, CryptoScope& scope,
               size_t stream_size);

// SampleAuxiliaryInformationOffsetsBox, the companion to the above.
void parseSaio(std::span<const uint8_t> body, CryptoScope& scope);

// The record states no width of its own, hence the key has to be known first.
auto readCencAuxRecord(ByteReader& r, const CencKey& key, bool has_subsamples,
                       CencSample& record,
                       std::vector<SubsampleEntry>& subsamples) -> bool;

// Both record readers need this first, since the key states the IV width. A sample no run
// named falls back to the `tenc` default, always key 0.
struct SampleKeys {
  const std::vector<CencKey>& keys;
  const std::vector<uint32_t>& by_sample;

  auto indexOf(size_t sample) const -> uint32_t {
    return sample < by_sample.size() ? by_sample[sample] : 0u;
  }

  auto at(size_t sample) const -> const CencKey& {
    const uint32_t index = indexOf(sample);
    return keys[index < keys.size() ? index : 0u];
  }
};

// Keys repeat: a stream that rotates them names the same handful over and over.
auto internKey(TrackCrypto& crypto, const CencKey& key) -> uint32_t;

// SampleEncryptionBox, ISO/IEC 23001-7 7.2: an initialization vector per sample
// and, when the flags say so, each sample's clear/protected split.
void readSenc(const CryptoScope& scope, const SampleKeys& keys,
              std::vector<CencSample>& records,
              std::vector<SubsampleEntry>& subsamples);

// A map stopping short leaves the rest clear, so it is made explicit; one that overruns
// describes some other sample and cannot be reframed against this one.
auto normalizeSubsampleMap(std::vector<SubsampleEntry>& subsamples,
                           size_t size) -> bool;

// Empty when not a clean tiling, as with end-to-end encryption whose length fields are
// ciphertext too: the signal that the sample must not be reframed.
auto lengthPrefixedNalStarts(std::span<const uint8_t> sample,
                             uint8_t length_size) -> std::vector<uint32_t>;

// From length-prefixed framing to Annex-B. Only ever adds clear bytes, so the map survives
// while every prefix is in a clear run; false says otherwise and leaves it untouched.
auto shiftSubsamplesForStartCodes(std::vector<SubsampleEntry>& subsamples,
                                  std::span<const uint32_t> nal_starts,
                                  uint8_t length_size,
                                  size_t prefix_size) -> bool;

// The public form of one sample's protection, built only for the packets read --
// the sample table keeps the flat form above.
auto buildSampleEncryption(const BMFFTrack& track,
                           const CencSample& record) -> SampleEncryption;

} // namespace openmedia::bmff
