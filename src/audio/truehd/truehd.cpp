#include <audio/truehd/truehd.hpp>

#include <array>

namespace openmedia::truehd {
namespace {

auto loadBe16(const uint8_t* p) -> uint32_t {
  return (static_cast<uint32_t>(p[0]) << 8) | p[1];
}

auto loadBe32(const uint8_t* p) -> uint32_t {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

// CRC-16 with polynomial 0x002D, MSB first, from zero: the major sync's checksum.
constexpr auto makeCrcTable() -> std::array<uint16_t, 256> {
  std::array<uint16_t, 256> table = {};
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t crc = i << 8;
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc & 0x8000) != 0 ? (crc << 1) ^ 0x002D : crc << 1;
    }
    table[i] = static_cast<uint16_t>(crc);
  }
  return table;
}

constexpr auto CRC_TABLE = makeCrcTable();

auto crc16(std::span<const uint8_t> bytes) -> uint16_t {
  uint16_t crc = 0;
  for (const uint8_t byte : bytes) {
    crc = static_cast<uint16_t>((crc << 8) ^ CRC_TABLE[((crc >> 8) ^ byte) & 0xFF]);
  }
  return crc;
}

// Speakers per bit of the 8-channel assignment; the 6-channel one is its low five bits.
// L/R, C, LFE, Ls/Rs, Lvh/Rvh, Lc/Rc, Lrs/Rrs, Cs, Ts, Lsd/Rsd, Lw/Rw, Cvh, LFE2.
constexpr uint8_t ASSIGNMENT_CHANNELS[13] = {2, 1, 1, 2, 2, 2, 2, 1, 1, 2, 2, 1, 1};

// Major sync bytes past the format sync. Offsets count from the format sync.
constexpr size_t FORMAT_INFO_AT = 4;
constexpr size_t SIGNATURE_AT = 8;
constexpr uint32_t MAJOR_SYNC_SIGNATURE = 0xB752;
constexpr size_t PEAK_RATE_AT = 14;
constexpr size_t SUBSTREAMS_AT = 16;
constexpr size_t SUBSTREAM_INFO_AT = 17;
constexpr size_t EXTENSION_FLAG_AT = 25;
constexpr size_t EXTENSION_COUNT_AT = 26;

auto majorSyncSize(std::span<const uint8_t> sync) -> size_t {
  if (sync.size() < MAJOR_SYNC_MIN_SIZE) return 0;
  size_t size = MAJOR_SYNC_MIN_SIZE;
  if ((sync[EXTENSION_FLAG_AT] & 0x01) != 0) {
    size += 2 + static_cast<size_t>(sync[EXTENSION_COUNT_AT] >> 4) * 2;
  }
  return size;
}

} // namespace

auto sampleRateFromBits(uint32_t ratebits) -> uint32_t {
  switch (ratebits) {
    case 0: return 48000;
    case 1: return 96000;
    case 2: return 192000;
    case 8: return 44100;
    case 9: return 88200;
    case 10: return 176400;
    default: return 0;
  }
}

auto channelsFromAssignment(uint32_t assignment) -> uint32_t {
  uint32_t channels = 0;
  for (uint32_t bit = 0; bit < 13; ++bit) {
    if ((assignment >> bit) & 1u) channels += ASSIGNMENT_CHANNELS[bit];
  }
  return channels;
}

auto describeFormatInfo(uint32_t format_info) -> std::optional<StreamInfo> {
  // ratebits(4) reserved(4) modifier(2) modifier(2) 6ch assignment(5) modifier(2) 8ch assignment(13)
  const uint32_t ratebits = format_info >> 28;
  const uint32_t assignment_6ch = (format_info >> 15) & 0x1F;
  const uint32_t assignment_8ch = format_info & 0x1FFF;

  StreamInfo info;
  info.format_info = format_info;
  info.sample_rate = sampleRateFromBits(ratebits);
  if (info.sample_rate == 0) return std::nullopt;
  info.samples_per_unit = 40u << (ratebits & 7u);
  info.channels_6ch = channelsFromAssignment(assignment_6ch);
  info.channels_8ch = channelsFromAssignment(assignment_8ch);
  info.channels = info.channels_8ch != 0 ? info.channels_8ch : info.channels_6ch;
  return info;
}

auto readAccessUnitHeader(std::span<const uint8_t> bytes) -> std::optional<AccessUnitHeader> {
  if (bytes.size() < ACCESS_UNIT_HEADER_SIZE) return std::nullopt;
  AccessUnitHeader header;
  header.size = static_cast<size_t>(loadBe16(bytes.data()) & 0x0FFF) * 2;
  header.input_timing = static_cast<uint16_t>(loadBe16(bytes.data() + 2));
  if (header.size < ACCESS_UNIT_HEADER_SIZE + 2) return std::nullopt;
  header.major_sync = bytes.size() >= ACCESS_UNIT_HEADER_SIZE + 4 &&
                      loadBe32(bytes.data() + ACCESS_UNIT_HEADER_SIZE) == FORMAT_SYNC_TRUEHD;
  return header;
}

auto readMajorSync(std::span<const uint8_t> access_unit) -> std::optional<StreamInfo> {
  if (access_unit.size() < ACCESS_UNIT_HEADER_SIZE + MAJOR_SYNC_MIN_SIZE) return std::nullopt;
  const std::span<const uint8_t> sync = access_unit.subspan(ACCESS_UNIT_HEADER_SIZE);
  if (loadBe32(sync.data()) != FORMAT_SYNC_TRUEHD) return std::nullopt;
  if (loadBe16(sync.data() + SIGNATURE_AT) != MAJOR_SYNC_SIGNATURE) return std::nullopt;

  const size_t size = majorSyncSize(sync);
  if (size == 0 || size > sync.size()) return std::nullopt;
  // The CRC of all but the last four bytes, folded with the first two of them, is the last two.
  const uint16_t expected = static_cast<uint16_t>(loadBe16(sync.data() + size - 2));
  const uint16_t computed =
      static_cast<uint16_t>(crc16(sync.first(size - 4)) ^ loadBe16(sync.data() + size - 4));
  if (computed != expected) return std::nullopt;

  auto info = describeFormatInfo(loadBe32(sync.data() + FORMAT_INFO_AT));
  if (!info) return std::nullopt;

  const uint32_t rate_word = loadBe16(sync.data() + PEAK_RATE_AT);
  info->variable_rate = (rate_word & 0x8000) != 0;
  // Counted in sixteenths of a bit per sample period.
  info->peak_bitrate = static_cast<uint32_t>(
      ((static_cast<uint64_t>(rate_word & 0x7FFF) * info->sample_rate) + 8) >> 4);
  info->substreams = static_cast<uint8_t>(sync[SUBSTREAMS_AT] >> 4);
  // The top bit of substream_info announces the 16-channel presentation that object audio
  // rides in, and only a fourth substream can carry it.
  info->atmos = info->substreams >= 4 && (sync[SUBSTREAM_INFO_AT] & 0x80) != 0;
  info->major_sync_size = size;
  return info;
}

auto checkAccessUnit(std::span<const uint8_t> access_unit, size_t major_sync_size,
                     uint32_t substreams) -> bool {
  if (substreams == 0) return true; // nothing known to check against yet
  size_t at = ACCESS_UNIT_HEADER_SIZE + major_sync_size;
  uint8_t parity = 0;
  for (size_t i = 0; i < ACCESS_UNIT_HEADER_SIZE && i < access_unit.size(); ++i) {
    parity ^= access_unit[i];
  }
  const size_t directory_start = at;
  for (uint32_t i = 0; i < substreams; ++i) {
    if (at + 2 > access_unit.size()) return false;
    const bool extra_word = (access_unit[at] & 0x80) != 0;
    at += extra_word ? 4 : 2;
  }
  if (at > access_unit.size()) return false;
  for (size_t i = directory_start; i < at; ++i) parity ^= access_unit[i];
  return (((parity >> 4) ^ parity) & 0x0F) == 0x0F;
}

auto findMajorSync(std::span<const uint8_t> bytes, size_t from) -> size_t {
  for (size_t at = from; at + ACCESS_UNIT_HEADER_SIZE + MAJOR_SYNC_MIN_SIZE <= bytes.size(); ++at) {
    // Cheap test on the third byte of the format sync before anything else.
    if (bytes[at + ACCESS_UNIT_HEADER_SIZE + 2] != 0x6F) continue;
    const std::span<const uint8_t> candidate = bytes.subspan(at);
    const auto header = readAccessUnitHeader(candidate);
    if (!header || !header->major_sync) continue;
    if (header->size < ACCESS_UNIT_HEADER_SIZE + MAJOR_SYNC_MIN_SIZE) continue;
    if (readMajorSync(candidate)) return at;
  }
  return bytes.size();
}

} // namespace openmedia::truehd
