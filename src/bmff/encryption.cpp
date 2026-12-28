#include <bmff/encryption.hpp>

#include <algorithm>
#include <cstring>

#include <bmff/atoms.hpp>
#include <openmedia/metadata_keys.hpp>

namespace openmedia::bmff {

namespace {

// SampleEncryptionBox flag: every record carries a subsample map.
constexpr uint32_t SENC_SUBSAMPLES = 0x000002;

} // namespace

auto encryptionSchemeOf(uint32_t scheme_type) -> OMEncryptionScheme {
  switch (scheme_type) {
    case ATOM('c', 'e', 'n', 'c'): return OM_ENCRYPTION_CENC;
    case ATOM('c', 'b', 'c', '1'): return OM_ENCRYPTION_CBC1;
    case ATOM('c', 'e', 'n', 's'): return OM_ENCRYPTION_CENS;
    case ATOM('c', 'b', 'c', 's'): return OM_ENCRYPTION_CBCS;
    // PIFF predates common encryption and is `cenc` by another name, so files
    // carrying a standard `tenc` and `senc` are readable as they stand.
    case ATOM('p', 'i', 'f', 'f'): return OM_ENCRYPTION_CENC;
    default: return OM_ENCRYPTION_NONE;
  }
}

namespace {

// `tenc` and 'seig' share this shape (23001-7 8.2.2, 6). In a version 0 `tenc` the crypt/skip
// byte is a reserved zero, reading as "no pattern", right for schemes that have none.
auto parseCencKey(ByteReader& r, CencKey& key) -> bool {
  r.skip(1); // reserved
  const uint8_t pattern = r.u8();
  key.crypt_byte_block = pattern >> 4u;
  key.skip_byte_block = pattern & 0x0Fu;
  key.is_protected = r.u8() != 0;
  key.iv_size = r.u8();

  const auto kid = r.bytes(sizeof(key.key_id));
  if (kid.size() != sizeof(key.key_id)) return false;
  memcpy(key.key_id, kid.data(), kid.size());

  if (key.is_protected && key.iv_size == 0) {
    const uint8_t declared = r.u8();
    const auto iv = r.bytes(declared <= sizeof(key.constant_iv) ? declared : 0);
    if (iv.empty()) return false;
    memcpy(key.constant_iv, iv.data(), iv.size());
    key.constant_iv_size = static_cast<uint8_t>(iv.size());
  }

  // The only widths common encryption defines, and the width every auxiliary record
  // is read against -- a third value puts all of them at the wrong offset.
  return r.ok() && (key.iv_size == 0 || key.iv_size == 8 || key.iv_size == 16);
}

} // namespace

void parseTenc(std::span<const uint8_t> body, BMFFTrack& track) {
  ByteReader r(body);
  r.skip(4); // version + flags

  CencKey key;
  if (!parseCencKey(r, key)) return;

  if (track.crypto.keys.empty()) {
    track.crypto.keys.push_back(key);
  } else {
    track.crypto.keys[0] = key;
  }

  if (key.is_protected) {
    track.track.metadata.setBool(ENCRYPTED, true);
    track.track.metadata.setBinary(ENCRYPTION_KEY_ID, key.key_id);
  }
}

void parseSgpd(std::span<const uint8_t> body, CryptoScope& scope) {
  ByteReader r(body);
  const uint8_t version = r.u8();
  r.skip(3); // flags

  const auto grouping_bytes = r.bytes(4);
  if (grouping_bytes.size() != 4 ||
      load_u32(grouping_bytes.data()) != ATOM('s', 'e', 'i', 'g')) {
    return;
  }

  uint32_t default_length = 0;
  if (version == 1) default_length = r.u32be();
  if (version >= 2) r.skip(4); // default_sample_description_index

  // The shortest a 'seig' entry can be: reserved, pattern, isProtected, IV size, KID.
  constexpr size_t MIN_ENTRY_SIZE = 4 + 16;
  const uint32_t count = clampEntryCount(r, r.u32be(), MIN_ENTRY_SIZE);

  for (uint32_t i = 0; i < count && r.ok(); ++i) {
    // Version 0 states no length, so a 'seig' entry is as long as reading it makes it.
    uint32_t length = default_length;
    if (version == 1 && default_length == 0) length = r.u32be();
    if (length > r.remaining()) break;

    CencKey key;
    // A copy shares the body and the position, so `entry.tell()` is an absolute
    // offset into the body: only the distance it moved may be skipped over.
    const size_t before = r.tell();
    ByteReader entry = (length != 0) ? r.sub(length) : r;
    const bool read = parseCencKey(entry, key);
    if (length == 0) r.skip(entry.tell() - before);
    if (!read) break;

    scope.group_keys.push_back(key);
  }
}

void parseSeigGroups(std::span<const uint8_t> body, CryptoScope& scope) {
  ByteReader r(body);
  const uint8_t version = r.u8();
  r.skip(3);                   // flags
  r.skip(4);                   // grouping_type, already read by the caller
  if (version == 1) r.skip(4); // grouping_type_parameter

  const uint32_t count = clampEntryCount(r, r.u32be(), 8);
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t sample_count = r.u32be();
    const uint32_t group_description_index = r.u32be();
    if (!r.ok()) break;
    scope.group_runs.emplace_back(sample_count, group_description_index);
  }
}

void parseSaiz(std::span<const uint8_t> body, CryptoScope& scope,
               size_t stream_size) {
  ByteReader r(body);
  r.skip(1); // version
  const uint32_t flags = r.u24be();

  if (flags & 0x000001u) {
    const auto type_bytes = r.bytes(4);
    if (type_bytes.size() != 4) return;
    if (encryptionSchemeOf(load_u32(type_bytes.data())) == OM_ENCRYPTION_NONE) return;
    r.skip(4); // aux_info_type_parameter
  }

  const uint32_t default_size = r.u8();
  const uint32_t sample_count = r.u32be();
  if (!r.ok()) return;

  scope.aux_default_size = default_size;
  scope.aux_sizes.clear();
  if (default_size == 0) {
    const uint32_t count = clampEntryCount(r, sample_count, 1);
    scope.aux_sizes.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
      scope.aux_sizes[i] = r.u8();
    }
    scope.aux_sample_count = count;
    return;
  }
  // The records are in the stream, so however many the box claims, there cannot be
  // more of them than the stream has room for.
  scope.aux_sample_count =
      static_cast<uint32_t>(std::min<uint64_t>(sample_count, stream_size / default_size));
}

void parseSaio(std::span<const uint8_t> body, CryptoScope& scope) {
  ByteReader r(body);
  const uint8_t version = r.u8();
  const uint32_t flags = r.u24be();

  if (flags & 0x000001u) {
    const auto type_bytes = r.bytes(4);
    if (type_bytes.size() != 4) return;
    if (encryptionSchemeOf(load_u32(type_bytes.data())) == OM_ENCRYPTION_NONE) return;
    r.skip(4); // aux_info_type_parameter
  }

  const size_t width = (version == 1) ? 8 : 4;
  const uint32_t count = clampEntryCount(r, r.u32be(), width);
  scope.aux_offsets.clear();
  scope.aux_offsets.reserve(count);
  for (uint32_t i = 0; i < count && r.ok(); ++i) {
    scope.aux_offsets.push_back((version == 1) ? r.u64be() : r.u32be());
  }
}

auto readCencAuxRecord(ByteReader& r, const CencKey& key, bool has_subsamples,
                       CencSample& record,
                       std::vector<SubsampleEntry>& subsamples) -> bool {
  if (key.iv_size != 0) {
    const auto iv = r.bytes(key.iv_size);
    if (iv.size() != key.iv_size) return false;
    memcpy(record.iv, iv.data(), iv.size());
    record.iv_size = key.iv_size;
  } else {
    // A constant IV is stated once in the key and shared by every sample.
    memcpy(record.iv, key.constant_iv, key.constant_iv_size);
    record.iv_size = key.constant_iv_size;
  }
  record.is_protected = key.is_protected;

  if (!has_subsamples) return r.ok();

  const uint16_t count = r.u16be();
  if (!r.ok()) return false;

  record.subsample_first = static_cast<uint32_t>(subsamples.size());
  for (uint16_t i = 0; i < count; ++i) {
    const uint16_t clear = r.u16be();
    const uint32_t enciphered = r.u32be();
    if (!r.ok()) {
      // A half-read map describes the sample wrongly, which is worse for a decryptor
      // than no map at all.
      subsamples.resize(record.subsample_first);
      return false;
    }
    subsamples.push_back({clear, enciphered});
  }
  record.subsample_count = count;
  return true;
}

auto internKey(TrackCrypto& crypto, const CencKey& key) -> uint32_t {
  for (size_t i = 0; i < crypto.keys.size(); ++i) {
    if (crypto.keys[i] == key) return static_cast<uint32_t>(i);
  }
  crypto.keys.push_back(key);
  return static_cast<uint32_t>(crypto.keys.size() - 1);
}

void readSenc(const CryptoScope& scope, const SampleKeys& keys,
              std::vector<CencSample>& records,
              std::vector<SubsampleEntry>& subsamples) {
  ByteReader r(scope.senc);
  r.skip(1); // version
  const uint32_t flags = r.u24be();
  const uint32_t sample_count = r.u32be();
  const bool has_subsamples = (flags & SENC_SUBSAMPLES) != 0;

  // A record is at least an initialization vector or a subsample count, so the box
  // body caps how many the count can describe.
  const uint32_t count = clampEntryCount(r, sample_count, 2);
  records.reserve(count);

  for (uint32_t i = 0; i < count; ++i) {
    CencSample record;
    record.key_index = keys.indexOf(i);
    if (!readCencAuxRecord(r, keys.at(i), has_subsamples, record, subsamples)) break;
    records.push_back(record);
  }
}

auto normalizeSubsampleMap(std::vector<SubsampleEntry>& subsamples,
                           size_t size) -> bool {
  if (subsamples.empty()) return false; // whole-sample encryption, not a short map

  uint64_t total = 0;
  for (const SubsampleEntry& entry : subsamples) {
    total += static_cast<uint64_t>(entry.clear_bytes) + entry.protected_bytes;
  }
  if (total > size) return false;
  if (total < size) {
    subsamples.push_back({static_cast<uint32_t>(size - total), 0});
  }
  return true;
}

auto lengthPrefixedNalStarts(std::span<const uint8_t> sample,
                             uint8_t length_size) -> std::vector<uint32_t> {
  std::vector<uint32_t> starts;
  if (length_size == 0 || length_size > 4) return starts;

  size_t offset = 0;
  while (offset + length_size <= sample.size()) {
    uint64_t nal_size = 0;
    for (uint8_t i = 0; i < length_size; ++i) {
      nal_size = (nal_size << 8u) | sample[offset + i];
    }
    if (nal_size == 0 || offset + length_size + nal_size > sample.size()) return {};
    starts.push_back(static_cast<uint32_t>(offset));
    offset += length_size + static_cast<size_t>(nal_size);
  }
  if (offset != sample.size()) return {};
  return starts;
}

auto shiftSubsamplesForStartCodes(std::vector<SubsampleEntry>& subsamples,
                                  std::span<const uint32_t> nal_starts,
                                  uint8_t length_size,
                                  size_t prefix_size) -> bool {
  // Which subsample each length prefix falls in, walked once to check and once to
  // apply: half an adjustment leaves the map describing neither framing.
  std::vector<size_t> owners;
  owners.reserve(nal_starts.size());

  size_t index = 0;
  uint64_t base = 0; // first byte of subsamples[index], in the stored sample
  for (const uint32_t start : nal_starts) {
    while (index < subsamples.size() &&
           start >= base + subsamples[index].clear_bytes + subsamples[index].protected_bytes) {
      base += static_cast<uint64_t>(subsamples[index].clear_bytes) +
              subsamples[index].protected_bytes;
      ++index;
    }
    if (index >= subsamples.size()) return false;
    // The whole prefix has to be clear, since it is about to be overwritten: a
    // decryptor told to decipher it would work on bytes the packager never produced.
    if (start + length_size > base + subsamples[index].clear_bytes) return false;
    owners.push_back(index);
  }

  const uint32_t grown = START_CODE_SIZE - length_size;
  for (const size_t owner : owners) {
    subsamples[owner].clear_bytes += grown;
  }
  if (prefix_size != 0) {
    subsamples.front().clear_bytes += static_cast<uint32_t>(prefix_size);
  }
  return true;
}

auto buildSampleEncryption(const BMFFTrack& track,
                           const CencSample& record) -> SampleEncryption {
  const auto& keys = track.crypto.keys;
  const CencKey& key = keys[record.key_index < keys.size() ? record.key_index : 0];

  SampleEncryption out;
  out.scheme = track.crypto.scheme;
  memcpy(out.key_id, key.key_id, sizeof(out.key_id));
  memcpy(out.iv, record.iv, sizeof(out.iv));
  out.iv_size = record.iv_size;
  out.crypt_byte_block = key.crypt_byte_block;
  out.skip_byte_block = key.skip_byte_block;

  const auto& all = track.crypto.subsamples;
  const size_t first = record.subsample_first;
  if (record.subsample_count != 0 && first <= all.size() &&
      record.subsample_count <= all.size() - first) {
    out.subsamples.assign(all.begin() + static_cast<ptrdiff_t>(first),
                          all.begin() + static_cast<ptrdiff_t>(first + record.subsample_count));
  }
  return out;
}

} // namespace openmedia::bmff
