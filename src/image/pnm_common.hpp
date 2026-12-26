#pragma once

// Netpbm greymaps and pixmaps (PGM, PPM: P2, P3, P5, P6) and the Portable Float Map (Pf, PF):
// the header both demuxers and decoders read, and what the codecs share.

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <openmedia/codec_api.hpp>
#include <openmedia/metadata_keys.hpp>
#include <openmedia/packet.hpp>
#include <openmedia/track.hpp>
#include <util/demuxer_base.hpp>
#include <span>
#include <string>
#include <vector>

namespace openmedia {

auto createPNMEncoder() -> std::unique_ptr<Encoder>;
auto createPFMEncoder() -> std::unique_ptr<Encoder>;

namespace pnm {

// Sizes past this are refused: a header claiming more is damaged, not a picture.
constexpr uint32_t MAX_SIDE = 65536;

// Whitespace-separated header tokens, '#' comments to the end of the line.
class Scanner {
public:
  explicit Scanner(std::span<const uint8_t> data, size_t pos = 0)
      : d_(data), pos_(pos) {}

  auto token() -> std::string {
    skipSpace();
    std::string t;
    while (pos_ < d_.size() && !isSpace(d_[pos_]) && d_[pos_] != '#') t.push_back(static_cast<char>(d_[pos_++]));
    return t;
  }

  // A decimal number of at most 9 digits, -1 when the token is not one.
  auto number() -> int64_t {
    skipSpace();
    int64_t v = 0;
    int digits = 0;
    while (pos_ < d_.size() && d_[pos_] >= '0' && d_[pos_] <= '9') {
      if (++digits > 9) return -1;
      v = v * 10 + (d_[pos_++] - '0');
    }
    if (digits == 0) return -1;
    // The number must end at whitespace, a comment or the end of the data.
    if (pos_ < d_.size() && !isSpace(d_[pos_]) && d_[pos_] != '#') return -1;
    return v;
  }

  // After the header's last field exactly one whitespace byte comes before a binary raster.
  auto skipSingleSpace() -> bool {
    if (pos_ >= d_.size() || !isSpace(d_[pos_])) return false;
    ++pos_;
    return true;
  }

  auto position() const -> size_t { return pos_; }

  static auto isSpace(uint8_t c) -> bool {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
  }

private:
  void skipSpace() {
    while (pos_ < d_.size()) {
      if (d_[pos_] == '#') {
        while (pos_ < d_.size() && d_[pos_] != '\n' && d_[pos_] != '\r') ++pos_;
      } else if (isSpace(d_[pos_])) {
        ++pos_;
      } else {
        break;
      }
    }
  }

  std::span<const uint8_t> d_;
  size_t pos_ = 0;
};

struct Header {
  bool pfm = false;
  bool ascii = false;    // P2 / P3
  int channels = 0;      // 1 or 3
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t max_value = 0; // PGM / PPM: 1..65535
  bool big_endian = false; // PFM: a positive scale
  float scale = 1.0f;      // PFM: the scale's magnitude
  size_t data_offset = 0;  // where the raster starts (binary files and PFM; ASCII: after the maxval)
};

// The header of a PGM, PPM or PFM file; false when it is damaged or not one of them.
inline auto parseHeader(std::span<const uint8_t> data, Header& h) -> bool {
  if (data.size() < 3 || data[0] != 'P' || !Scanner::isSpace(data[2])) return false;
  const uint8_t kind = data[1];
  Scanner s(data, 2);
  if (kind == 'F' || kind == 'f') {
    h.pfm = true;
    h.channels = kind == 'F' ? 3 : 1;
    const int64_t w = s.number();
    const int64_t hh = s.number();
    const std::string scale = s.token();
    if (w <= 0 || hh <= 0 || w > MAX_SIDE || hh > MAX_SIDE || scale.empty()) return false;
    char* end = nullptr;
    const double v = std::strtod(scale.c_str(), &end);
    if (end == nullptr || *end != '\0' || v == 0.0 || !std::isfinite(v)) return false;
    if (!s.skipSingleSpace()) return false;
    h.width = static_cast<uint32_t>(w);
    h.height = static_cast<uint32_t>(hh);
    h.big_endian = v > 0.0;
    h.scale = static_cast<float>(std::fabs(v));
    h.data_offset = s.position();
    return true;
  }
  if (kind != '2' && kind != '3' && kind != '5' && kind != '6') return false;
  h.ascii = kind == '2' || kind == '3';
  h.channels = kind == '3' || kind == '6' ? 3 : 1;
  const int64_t w = s.number();
  const int64_t hh = s.number();
  const int64_t max = s.number();
  if (w <= 0 || hh <= 0 || w > MAX_SIDE || hh > MAX_SIDE || max < 1 || max > 65535) return false;
  if (!h.ascii && !s.skipSingleSpace()) return false;
  h.width = static_cast<uint32_t>(w);
  h.height = static_cast<uint32_t>(hh);
  h.max_value = static_cast<uint32_t>(max);
  h.data_offset = s.position();
  return true;
}

// The bytes a binary raster needs (ASCII rasters have no fixed size).
inline auto rasterBytes(const Header& h) -> size_t {
  const size_t samples = static_cast<size_t>(h.width) * h.height * static_cast<size_t>(h.channels);
  if (h.pfm) return samples * 4;
  return samples * (h.max_value > 255 ? 2 : 1);
}

inline auto bitDepthOf(uint32_t max_value) -> int {
  int bits = 0;
  while (bits < 16 && (1u << bits) - 1u < max_value) ++bits;
  return bits;
}

// The image's one track, as both demuxers describe it.
inline auto makeTrack(const Header& h, OMCodecId codec) -> Track {
  Track track;
  track.index = 0;
  track.format.type = OM_MEDIA_IMAGE;
  track.format.codec_id = codec;
  track.time_base = {1, 1};
  track.duration = 1;
  track.nb_frames = 1;
  track.format.video.width = h.width;
  track.format.video.height = h.height;
  track.format.video.color_range = OM_COLOR_RANGE_FULL;
  track.format.video.color_space = OM_COLOR_SPACE_RGB;
  if (h.pfm) {
    track.format.video.format = OM_FORMAT_RGBA_F32;
    track.format.video.transfer_char = OM_TRANSFER_LINEAR; // float maps hold light, not code values
    track.metadata.setInt32(IMAGE_BIT_DEPTH, 32);
    track.metadata.setBool(IMAGE_FLOAT, true);
    track.metadata.setBool(IMAGE_BIG_ENDIAN, h.big_endian);
  } else {
    track.format.video.format = h.max_value > 255 ? OM_FORMAT_RGBA64 : OM_FORMAT_R8G8B8A8;
    track.metadata.setInt32(IMAGE_BIT_DEPTH, bitDepthOf(h.max_value));
    track.metadata.setBool(IMAGE_BIG_ENDIAN, true);
  }
  track.metadata.setInt32(IMAGE_CHANNELS, h.channels);
  track.metadata.setString(IMAGE_COMPRESSION, std::string_view("none"));
  return track;
}

inline auto packetOf(const std::vector<uint8_t>& bytes, int64_t pts, int64_t dts) -> Packet {
  Packet packet;
  packet.allocate(bytes.size());
  std::memcpy(packet.bytes.data(), bytes.data(), bytes.size());
  packet.pts = pts;
  packet.dts = dts;
  packet.is_keyframe = true;
  return packet;
}

// One image a file: the header read for the track, the whole file as the packet.
class FileDemuxer final : public BaseDemuxer {
public:
  explicit FileDemuxer(bool pfm)
      : pfm_(pfm) {}

  auto open(std::unique_ptr<InputStream> input) -> OMError override {
    input_ = std::move(input);
    if (!input_ || !input_->isValid()) return OM_IO_INVALID_STREAM;
    // Comments can make a header long; 64 KiB of them is already absurd.
    std::vector<uint8_t> head(64 * 1024);
    head.resize(input_->read(head));
    Header h;
    if (!parseHeader(head, h) || h.pfm != pfm_) return OM_FORMAT_PARSE_FAILED;
    if (!h.ascii) {
      const int64_t size = input_->size();
      if (size >= 0 && static_cast<uint64_t>(size) < h.data_offset + rasterBytes(h)) return OM_FORMAT_PARSE_FAILED;
    }
    tracks_.push_back(makeTrack(h, pfm_ ? OM_CODEC_PFM : OM_CODEC_PNM));
    return OM_SUCCESS;
  }

  auto readPacket() -> Result<Packet, OMError> override {
    if (read_) return Err(OM_FORMAT_END_OF_FILE);
    read_ = true;
    const int64_t size = input_->size();
    if (size <= 0) return Err(OM_IO_NOT_ENOUGH_DATA);
    Packet pkt;
    pkt.allocate(static_cast<size_t>(size));
    pkt.stream_index = 0;
    pkt.pos = 0;
    pkt.pts = 0;
    pkt.dts = 0;
    pkt.is_keyframe = true;
    input_->seek(0, Whence::BEG);
    const size_t got = input_->read(pkt.bytes);
    pkt.bytes = pkt.bytes.subspan(0, got);
    return Ok(std::move(pkt));
  }

  auto seek(int32_t, int64_t, SeekMode) -> OMError override {
    read_ = false;
    return OM_SUCCESS;
  }

private:
  bool pfm_;
  bool read_ = false;
};

} // namespace pnm
} // namespace openmedia
