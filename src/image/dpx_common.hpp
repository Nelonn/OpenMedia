#pragma once

// What DPX (SMPTE 268M) and Kodak Cineon share: header fields at fixed offsets in the file's byte
// order, the sample packings of 10- and 12-bit film scans (three 10-bit samples to a 32-bit word,
// one 12-bit sample to a 16-bit word, padded at the low end -- method A -- or the high end --
// method B; or no padding at all, a bitstream of 32-bit words), and SMPTE time code as BCD.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <functional>
#include <openmedia/codec_api.hpp>
#include <openmedia/format_api.hpp>
#include <openmedia/packet.hpp>
#include <openmedia/track.hpp>
#include <util/demuxer_base.hpp>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace openmedia {

auto createDPXEncoder() -> std::unique_ptr<Encoder>;
auto createCineonEncoder() -> std::unique_ptr<Encoder>;

namespace film {

// A still whose file is its one packet: read whole, described by `describe` (which fills the
// track and returns false for a file it does not take).
class StillFileDemuxer final : public BaseDemuxer {
public:
  using Describe = std::function<bool(std::span<const uint8_t>, Track&)>;
  explicit StillFileDemuxer(Describe describe)
      : describe_(std::move(describe)) {}

  auto open(std::unique_ptr<InputStream> input) -> OMError override {
    input_ = std::move(input);
    if (!input_ || !input_->isValid()) return OM_IO_INVALID_STREAM;
    const int64_t size = input_->size();
    if (size <= 0) return OM_IO_INVALID_STREAM;
    raw_.resize(static_cast<size_t>(size));
    if (input_->read({raw_.data(), raw_.size()}) < raw_.size()) return OM_IO_NOT_ENOUGH_DATA;
    Track track;
    track.index = 0;
    track.format.type = OM_MEDIA_IMAGE;
    track.time_base = {1, 1};
    track.duration = 1;
    track.nb_frames = 1;
    if (!describe_(raw_, track)) return OM_FORMAT_PARSE_FAILED;
    tracks_.push_back(std::move(track));
    return OM_SUCCESS;
  }

  auto readPacket() -> Result<Packet, OMError> override {
    if (packet_read_ || tracks_.empty()) return Err(OM_FORMAT_END_OF_FILE);
    packet_read_ = true;
    Packet pkt;
    pkt.allocate(raw_.size());
    std::memcpy(pkt.bytes.data(), raw_.data(), raw_.size());
    pkt.bytes = pkt.bytes.subspan(0, raw_.size());
    pkt.stream_index = 0;
    pkt.pos = 0;
    pkt.pts = 0;
    pkt.dts = 0;
    pkt.is_keyframe = true;
    return Ok(std::move(pkt));
  }

  auto seek(int32_t /*stream_idx*/, int64_t timestamp, SeekMode /*mode*/) -> OMError override {
    if (timestamp <= 0) packet_read_ = false;
    return OM_SUCCESS;
  }

private:
  Describe describe_;
  std::vector<uint8_t> raw_;
  bool packet_read_ = false;
};

enum class Packing : uint8_t {
  Packed = 0,  // a bitstream of 32-bit words, no padding between samples
  FilledA = 1, // 10-bit: three per word, bits 31..2; 12-bit: one per 16-bit word, bits 15..4
  FilledB = 2, // 10-bit: three per word, bits 29..0; 12-bit: one per 16-bit word, bits 11..0
};

inline auto roundUp4(size_t n) -> size_t { return (n + 3) & ~static_cast<size_t>(3); }

// Bytes of a row of `count` samples of `bits` (8, 10, 12, 16, 32). Layouts built on 32-bit words
// (bitstreams, filled 10-bit) fill whole words; 8-, filled 12- and 16-bit rows are padded to 32
// bits only with `pad_byte_rows` (Cineon; DPX, as libdpx writes it, does not).
inline auto rowBytes(size_t count, int bits, Packing packing, bool pad_byte_rows) -> size_t {
  if (bits == 32) return count * 4;
  if (bits == 8) return pad_byte_rows ? roundUp4(count) : count;
  if (bits == 16 || (bits == 12 && packing != Packing::Packed)) return pad_byte_rows ? roundUp4(count * 2) : count * 2;
  if (packing == Packing::Packed) return ((count * static_cast<size_t>(bits) + 31) / 32) * 4;
  return ((count + 2) / 3) * 4; // 10-bit filled
}

// Fixed-offset fields in one byte order; reads past the end give zeros.
class Fields {
public:
  Fields(std::span<uint8_t> bytes, bool big)
      : w_(bytes), r_(bytes), big_(big) {}
  Fields(std::span<const uint8_t> bytes, bool big)
      : r_(bytes), big_(big) {}

  auto u8(size_t at) const -> uint8_t { return at < r_.size() ? r_[at] : 0; }
  auto u16(size_t at) const -> uint16_t {
    if (at + 2 > r_.size()) return 0;
    return big_ ? static_cast<uint16_t>((r_[at] << 8) | r_[at + 1]) : static_cast<uint16_t>(r_[at] | (r_[at + 1] << 8));
  }
  auto u32(size_t at) const -> uint32_t {
    if (at + 4 > r_.size()) return 0;
    const uint32_t b0 = r_[at], b1 = r_[at + 1], b2 = r_[at + 2], b3 = r_[at + 3];
    return big_ ? (b0 << 24) | (b1 << 16) | (b2 << 8) | b3 : b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
  }
  auto f32(size_t at) const -> float {
    const uint32_t bits = u32(at);
    float v;
    std::memcpy(&v, &bits, 4);
    return v;
  }
  // NUL- (or 0xFF-) terminated text of at most `width` bytes.
  auto text(size_t at, size_t width) const -> std::string {
    std::string s;
    for (size_t i = 0; i < width && at + i < r_.size(); ++i) {
      const auto c = r_[at + i];
      if (c == 0 || c == 0xFF) break;
      s.push_back(static_cast<char>(c));
    }
    return s;
  }

  void setU8(size_t at, uint8_t v) { w_[at] = v; }
  void setU16(size_t at, uint16_t v) {
    if (big_) {
      w_[at] = static_cast<uint8_t>(v >> 8);
      w_[at + 1] = static_cast<uint8_t>(v);
    } else {
      w_[at] = static_cast<uint8_t>(v);
      w_[at + 1] = static_cast<uint8_t>(v >> 8);
    }
  }
  void setU32(size_t at, uint32_t v) {
    for (int i = 0; i < 4; ++i) w_[at + static_cast<size_t>(i)] = static_cast<uint8_t>(v >> (big_ ? 24 - 8 * i : 8 * i));
  }
  void setF32(size_t at, float v) {
    uint32_t bits;
    std::memcpy(&bits, &v, 4);
    setU32(at, bits);
  }
  // Text padded with NULs to `width` bytes (cut if longer).
  void setText(size_t at, std::string_view s, size_t width) {
    for (size_t i = 0; i < width; ++i) w_[at + i] = i < s.size() ? static_cast<uint8_t>(s[i]) : 0;
  }

private:
  std::span<uint8_t> w_;
  std::span<const uint8_t> r_;
  bool big_;
};

// The integer codes of one row: `count` samples of `bits` in `packing`. `lsb_first` picks the
// bitstream order (DPX fills its words from bit 0, Cineon from bit 31). 32-bit rows are left to
// the caller (floats).
inline void unpackRow(const uint8_t* row, size_t count, int bits, Packing packing, bool big, bool lsb_first,
                      uint32_t* out) {
  const Fields f(std::span<const uint8_t>(row, rowBytes(count, bits, packing, false)), big);
  if (bits == 8) {
    for (size_t i = 0; i < count; ++i) out[i] = row[i];
    return;
  }
  if (bits == 16) {
    for (size_t i = 0; i < count; ++i) out[i] = f.u16(i * 2);
    return;
  }
  if (bits == 32) {
    for (size_t i = 0; i < count; ++i) out[i] = f.u32(i * 4);
    return;
  }
  if (packing != Packing::Packed) {
    const bool a = packing == Packing::FilledA;
    if (bits == 10) {
      for (size_t i = 0; i < count; ++i) {
        const uint32_t word = f.u32((i / 3) * 4);
        const uint32_t shift = (a ? 2u : 0u) + 20u - 10u * static_cast<uint32_t>(i % 3);
        out[i] = (word >> shift) & 0x3FFu;
      }
    } else {
      for (size_t i = 0; i < count; ++i) out[i] = (f.u16(i * 2) >> (a ? 4u : 0u)) & 0xFFFu;
    }
    return;
  }
  const uint32_t mask = (1u << bits) - 1u;
  for (size_t i = 0; i < count; ++i) {
    const size_t pos = i * static_cast<size_t>(bits);
    const size_t w = pos / 32;
    const uint32_t off = static_cast<uint32_t>(pos % 32);
    const uint32_t first = f.u32(w * 4);
    const bool straddles = off + static_cast<uint32_t>(bits) > 32u;
    const uint32_t second = straddles ? f.u32((w + 1) * 4) : 0u;
    if (lsb_first) {
      uint32_t v = first >> off;
      if (straddles) v |= second << (32u - off);
      out[i] = v & mask;
    } else if (!straddles) {
      out[i] = (first >> (32u - off - static_cast<uint32_t>(bits))) & mask;
    } else {
      const uint32_t low = off + static_cast<uint32_t>(bits) - 32u;
      out[i] = ((first << low) | (second >> (32u - low))) & mask;
    }
  }
}

// The reverse: `count` codes into a row of rowBytes(count, bits, packing, false) bytes (zeroed by
// the caller).
inline void packRow(const uint32_t* codes, size_t count, int bits, Packing packing, bool big, bool lsb_first, uint8_t* row) {
  const size_t bytes = rowBytes(count, bits, packing, false);
  Fields f(std::span<uint8_t>(row, bytes), big);
  if (bits == 8) {
    for (size_t i = 0; i < count; ++i) row[i] = static_cast<uint8_t>(codes[i]);
    return;
  }
  if (bits == 16) {
    for (size_t i = 0; i < count; ++i) f.setU16(i * 2, static_cast<uint16_t>(codes[i]));
    return;
  }
  if (bits == 32) {
    for (size_t i = 0; i < count; ++i) f.setU32(i * 4, codes[i]);
    return;
  }
  if (packing != Packing::Packed) {
    const bool a = packing == Packing::FilledA;
    if (bits == 10) {
      for (size_t w = 0; w * 3 < count; ++w) {
        uint32_t word = 0;
        for (size_t k = 0; k < 3 && w * 3 + k < count; ++k)
          word |= (codes[w * 3 + k] & 0x3FFu) << ((a ? 2u : 0u) + 20u - 10u * static_cast<uint32_t>(k));
        f.setU32(w * 4, word);
      }
    } else {
      for (size_t i = 0; i < count; ++i) f.setU16(i * 2, static_cast<uint16_t>((codes[i] & 0xFFFu) << (a ? 4u : 0u)));
    }
    return;
  }
  const uint32_t mask = (1u << bits) - 1u;
  std::vector<uint32_t> words(bytes / 4, 0u);
  for (size_t i = 0; i < count; ++i) {
    const uint32_t code = codes[i] & mask;
    const size_t pos = i * static_cast<size_t>(bits);
    const size_t w = pos / 32;
    const uint32_t off = static_cast<uint32_t>(pos % 32);
    const bool straddles = off + static_cast<uint32_t>(bits) > 32u;
    if (lsb_first) {
      words[w] |= code << off;
      if (straddles) words[w + 1] |= code >> (32u - off);
    } else if (!straddles) {
      words[w] |= code << (32u - off - static_cast<uint32_t>(bits));
    } else {
      const uint32_t low = off + static_cast<uint32_t>(bits) - 32u;
      words[w] |= code >> low;
      words[w + 1] |= code << (32u - low);
    }
  }
  for (size_t w = 0; w < words.size(); ++w) f.setU32(w * 4, words[w]);
}

// SMPTE time code as BCD in a 32-bit word, 0xHHMMSSFF; "HH:MM:SS:FF" (';' or '.' also separate).
// 0xFFFFFFFF is DPX's "undefined", and what bad text gives.
inline auto timecodeToBcd(std::string_view text) -> uint32_t {
  if (text.size() != 11) return 0xFFFFFFFFu;
  uint32_t bcd = 0;
  for (size_t field = 0; field < 4; ++field) {
    const char hi = text[field * 3], lo = text[field * 3 + 1];
    if (hi < '0' || hi > '9' || lo < '0' || lo > '9') return 0xFFFFFFFFu;
    if (field < 3) {
      const char sep = text[field * 3 + 2];
      if (sep != ':' && sep != ';' && sep != '.') return 0xFFFFFFFFu;
    }
    bcd = (bcd << 8) | static_cast<uint32_t>(((hi - '0') << 4) | (lo - '0'));
  }
  return bcd;
}

inline auto bcdToTimecode(uint32_t bcd) -> std::string {
  if (bcd == 0xFFFFFFFFu) return {};
  int d[8];
  for (int i = 0; i < 8; ++i) {
    d[i] = static_cast<int>((bcd >> (28 - 4 * i)) & 0xFu);
    if (d[i] > 9) return {};
  }
  char buf[16];
  std::snprintf(buf, sizeof buf, "%d%d:%d%d:%d%d:%d%d", d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
  return buf;
}

// ---- DPX ----------------------------------------------------------------------------------------

// Offsets of the fields used, from SMPTE 268M-2003.
namespace dpx {
constexpr uint32_t MAGIC = 0x53445058; // "SDPX" read big-endian
constexpr size_t HEADER_SIZE = 2048;
constexpr uint32_t UNDEFINED = 0xFFFFFFFFu;
constexpr size_t IMAGE_OFFSET = 4, VERSION = 8, FILE_SIZE = 16, DITTO_KEY = 20, GENERIC_SIZE = 24, INDUSTRY_SIZE = 28,
                 USER_SIZE = 32, FILE_NAME = 36, TIME_STAMP = 136, CREATOR = 160, PROJECT = 260, COPYRIGHT = 460,
                 ENCRYPTION = 660, RESERVED1 = 664;
constexpr size_t ORIENTATION = 768, ELEMENT_COUNT = 770, WIDTH = 772, HEIGHT = 776;
constexpr size_t ELEMENT = 780; // the first image element, 72 bytes
constexpr size_t DATA_SIGN = 0, REF_LOW_DATA = 4, REF_HIGH_DATA = 12, DESCRIPTOR = 20, TRANSFER = 21, COLORIMETRIC = 22,
                 BIT_SIZE = 23, PACKING = 24, ENCODING = 26, DATA_OFFSET = 28, EOL_PADDING = 32, EOI_PADDING = 36,
                 DESCRIPTION = 40;
constexpr size_t RESERVED2 = 1356, SOURCE_X_OFFSET = 1408, SOURCE_ORIG_WIDTH = 1424, SOURCE_FILE_NAME = 1432,
                 SOURCE_TIME = 1532, INPUT_DEVICE = 1556, INPUT_SERIAL = 1588, BORDER = 1620, ASPECT = 1628;
constexpr size_t FILM_MAKER = 1664, FILM_FRAME_RATE = 1724, FILM_FRAME_ID = 1732, FILM_SLATE = 1764;
constexpr size_t TV_TIMECODE = 1920, TV_USER_BITS = 1924, TV_INTERLACE = 1928, TV_FRAME_RATE = 1940;

struct Info {
  bool big = true;
  uint32_t width = 0, height = 0;
  int descriptor = 0; // 6 luma, 50 RGB, 51 RGBA, 52 ABGR
  int channels = 0;
  int bits = 0;
  Packing packing = Packing::Packed;
  int packing_code = 0;
  size_t data_offset = 0;
  size_t row_bytes = 0; // with end-of-line padding
  int orientation = 0;  // 0..3: flips across (1) and down (2)
  int transfer = 0, colorimetric = 0;
  std::string creator, project, copyright, timecode;
  float frame_rate = 0.0f;
};

inline auto channelsOf(int descriptor) -> int {
  switch (descriptor) {
    case 6: return 1;
    case 50: return 3;
    case 51:
    case 52: return 4;
    default: return 0;
  }
}

inline auto defined(float v) -> bool {
  uint32_t bits;
  std::memcpy(&bits, &v, 4);
  return bits != UNDEFINED && v == v && v > 0.0f && v < 1.0e9f;
}

// The header of a DPX file, checked against the data that follows it. False for anything this
// reader does not take (run-length encoding, transposed orientations, other descriptors).
inline auto parse(std::span<const uint8_t> data, Info& info) -> bool {
  if (data.size() < RESERVED2) return false;
  const uint32_t magic = (static_cast<uint32_t>(data[0]) << 24) | (data[1] << 16) | (data[2] << 8) | data[3];
  if (magic != MAGIC && magic != 0x58504453u) return false;
  info.big = magic == MAGIC;
  const Fields h(data, info.big);
  info.width = h.u32(WIDTH);
  info.height = h.u32(HEIGHT);
  if (info.width == 0 || info.height == 0 || info.width > 65536 || info.height > 65536) return false;
  if (h.u16(ELEMENT_COUNT) == 0) return false;
  const size_t e = ELEMENT;
  info.descriptor = h.u8(e + DESCRIPTOR);
  info.channels = channelsOf(info.descriptor);
  info.bits = h.u8(e + BIT_SIZE);
  info.packing_code = h.u16(e + PACKING);
  if (info.channels == 0) return false;
  if (info.bits != 8 && info.bits != 10 && info.bits != 12 && info.bits != 16 && info.bits != 32) return false;
  if (h.u16(e + ENCODING) != 0) return false; // run-length encoded
  if (info.packing_code > 2) return false;
  info.packing = static_cast<Packing>(info.packing_code);
  uint32_t offset = h.u32(e + DATA_OFFSET);
  if (offset == 0 || offset == UNDEFINED) offset = h.u32(IMAGE_OFFSET);
  uint32_t eol = h.u32(e + EOL_PADDING);
  if (eol == UNDEFINED) eol = 0;
  info.data_offset = offset;
  info.row_bytes = rowBytes(static_cast<size_t>(info.width) * static_cast<size_t>(info.channels), info.bits, info.packing, false) + eol;
  if (info.data_offset > data.size() || info.row_bytes * info.height > data.size() - info.data_offset) return false;
  info.orientation = h.u16(ORIENTATION);
  if (info.orientation > 3) return false;
  info.transfer = h.u8(e + TRANSFER);
  info.colorimetric = h.u8(e + COLORIMETRIC);
  info.creator = h.text(CREATOR, 100);
  info.project = h.text(PROJECT, 200);
  info.copyright = h.text(COPYRIGHT, 200);
  if (data.size() >= HEADER_SIZE) {
    info.timecode = bcdToTimecode(h.u32(TV_TIMECODE));
    float rate = h.f32(TV_FRAME_RATE);
    if (!defined(rate)) rate = h.f32(FILM_FRAME_RATE);
    info.frame_rate = defined(rate) ? rate : 0.0f;
  }
  return true;
}
} // namespace dpx

// ---- Cineon -------------------------------------------------------------------------------------

// Offsets from the Kodak Cineon 4.5 file format specification.
namespace cineon {
constexpr uint32_t MAGIC = 0x802A5FD7;
constexpr size_t HEADER_SIZE = 2048; // 1024 generic + 1024 motion-picture industry header
constexpr size_t IMAGE_OFFSET = 4, GENERIC_SIZE = 8, INDUSTRY_SIZE = 12, USER_SIZE = 16, FILE_SIZE = 20, VERSION = 24,
                 FILE_NAME = 32, DATE = 132, TIME = 144;
constexpr size_t ORIENTATION = 192, CHANNEL_COUNT = 193;
constexpr size_t CHANNEL = 196; // 8 channel records of 28 bytes
constexpr size_t DESIGNATOR1 = 0, DESIGNATOR2 = 1, BITS_PER_PIXEL = 2, PIXELS_PER_LINE = 4, LINES_PER_IMAGE = 8,
                 MIN_DATA = 12, MIN_QUANTITY = 16, MAX_DATA = 20, MAX_QUANTITY = 24;
constexpr size_t WHITE_POINT = 420, LABEL = 452;
constexpr size_t INTERLEAVE = 680, PACKING = 681, DATA_SIGNED = 682, IMAGE_SENSE = 683, EOL_PADDING = 684,
                 EOC_PADDING = 688;
constexpr size_t X_OFFSET = 712, SOURCE_FILE_NAME = 720, SOURCE_DATE = 820, SOURCE_TIME = 832, INPUT_DEVICE = 844,
                 DEVICE_MODEL = 908, DEVICE_SERIAL = 940, X_PITCH = 972, Y_PITCH = 976, GAMMA = 980;
constexpr uint32_t UNDEFINED_FLOAT = 0x7F800000u;

struct Info {
  bool big = true;
  uint32_t width = 0, height = 0;
  int channels = 0;
  int bits = 0;
  Packing packing = Packing::Packed;
  int packing_code = 0;
  size_t data_offset = 0;
  size_t row_bytes = 0;
  int orientation = 0;
  std::string input_device;
};

inline auto parse(std::span<const uint8_t> data, Info& info) -> bool {
  if (data.size() < 1024) return false;
  const uint32_t magic = (static_cast<uint32_t>(data[0]) << 24) | (data[1] << 16) | (data[2] << 8) | data[3];
  if (magic != MAGIC && magic != 0xD75F2A80u) return false;
  info.big = magic == MAGIC;
  const Fields h(data, info.big);
  info.channels = h.u8(CHANNEL_COUNT);
  if (info.channels != 1 && info.channels != 3) return false;
  info.bits = h.u8(CHANNEL + BITS_PER_PIXEL);
  info.width = h.u32(CHANNEL + PIXELS_PER_LINE);
  info.height = h.u32(CHANNEL + LINES_PER_IMAGE);
  for (int c = 1; c < info.channels; ++c) {
    const size_t rec = CHANNEL + 28 * static_cast<size_t>(c);
    if (h.u8(rec + BITS_PER_PIXEL) != info.bits || h.u32(rec + PIXELS_PER_LINE) != info.width ||
        h.u32(rec + LINES_PER_IMAGE) != info.height)
      return false; // channels of different sizes or depths
  }
  if (info.width == 0 || info.height == 0 || info.width > 65536 || info.height > 65536) return false;
  if (info.bits != 8 && info.bits != 10 && info.bits != 16) return false;
  if (h.u8(INTERLEAVE) != 0) return false; // only pixel interleaved
  info.packing_code = h.u8(PACKING);
  if (info.packing_code == 0) {
    info.packing = Packing::Packed;
  } else if (info.packing_code == 5) {
    info.packing = Packing::FilledA;
  } else if (info.packing_code == 6) {
    info.packing = Packing::FilledB;
  } else if (info.bits == 8 && (info.packing_code == 1 || info.packing_code == 2)) {
    info.packing = Packing::Packed;
  } else {
    return false;
  }
  uint32_t eol = h.u32(EOL_PADDING);
  if (eol == 0xFFFFFFFFu) eol = 0;
  info.data_offset = h.u32(IMAGE_OFFSET);
  info.row_bytes = rowBytes(static_cast<size_t>(info.width) * static_cast<size_t>(info.channels), info.bits, info.packing, true) + eol;
  if (info.data_offset > data.size() || info.row_bytes * info.height > data.size() - info.data_offset) return false;
  info.orientation = h.u8(ORIENTATION);
  if (info.orientation > 3) return false;
  info.input_device = h.text(INPUT_DEVICE, 64);
  return true;
}
} // namespace cineon

} // namespace film

} // namespace openmedia
