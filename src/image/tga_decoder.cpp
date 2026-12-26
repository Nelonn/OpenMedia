#include <codecs.hpp>
#include <cstring>
#include <image/tga_common.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/video.hpp>
#include <vector>

namespace openmedia {

namespace {

// 5-bit channel to 8 bits, rounded.
auto expand5(uint32_t v) -> uint8_t {
  return static_cast<uint8_t>((v * 255 + 15) / 31);
}

// One 15/16/24/32-bit colour (BGR order, little-endian words) to straight RGBA.
void decodeColor(const uint8_t* p, int bits, bool use_alpha, uint8_t* rgba) {
  if (bits == 15 || bits == 16) {
    const uint32_t v = p[0] | (p[1] << 8);
    rgba[0] = expand5((v >> 10) & 31);
    rgba[1] = expand5((v >> 5) & 31);
    rgba[2] = expand5(v & 31);
    rgba[3] = use_alpha && bits == 16 ? ((v >> 15) != 0 ? 255 : 0) : 255;
    return;
  }
  rgba[0] = p[2];
  rgba[1] = p[1];
  rgba[2] = p[0];
  rgba[3] = bits == 32 && use_alpha ? p[3] : 255;
}

} // namespace

// Truevision TGA: colour-mapped, true-colour and grey images, raw or run-length encoded (types 1,
// 2, 3, 9, 10, 11), 8/15/16/24/32 bits, any origin corner. Out as R8G8B8A8, straight alpha; the
// alpha channel is read when the descriptor gives it bits (else alpha is 255).
class TGADecoder final : public Decoder {
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  bool initialized_ = false;

public:
  auto configure(const DecoderOptions& options) -> OMError override {
    if (options.format.codec_id != OM_CODEC_TGA) return OM_CODEC_INVALID_PARAMS;
    width_ = options.format.video.width;
    height_ = options.format.video.height;
    initialized_ = true;
    return OM_SUCCESS;
  }

  auto getInfo() -> std::optional<DecodingInfo> override {
    if (!initialized_) return std::nullopt;
    DecodingInfo info = {};
    info.media_type = OM_MEDIA_IMAGE;
    info.video_format = {OM_FORMAT_R8G8B8A8, width_, height_};
    return info;
  }

  void flush() override {}

  auto decode(const Packet& packet) -> Result<std::vector<Frame>, OMError> override {
    std::vector<Frame> frames;
    if (packet.bytes.empty()) return Ok(std::move(frames));
    const std::span<const uint8_t> d = packet.bytes;
    tga::Header h;
    if (!tga::parseHeader(d, h)) return Err(OM_CODEC_DECODE_FAILED);

    size_t pos = 18 + static_cast<size_t>(h.id_length);
    const bool use_alpha = h.alphaBits() != 0;
    std::vector<uint8_t> palette; // RGBA entries
    if (h.color_map_type == 1) {
      const size_t entry_bytes = (h.map_entry_bits + 7) / 8;
      const size_t map_bytes = static_cast<size_t>(h.map_length) * entry_bytes;
      if (pos + map_bytes > d.size()) return Err(OM_CODEC_DECODE_FAILED);
      palette.resize(static_cast<size_t>(h.map_length) * 4);
      for (size_t i = 0; i < h.map_length; ++i) {
        decodeColor(&d[pos + i * entry_bytes], h.map_entry_bits, use_alpha || h.map_entry_bits == 32, &palette[i * 4]);
      }
      pos += map_bytes;
    }

    // The samples as one stream: run-length packets may cross scanlines (TGA 1.0 allowed it).
    const size_t pixel_bytes = (h.depth + 7) / 8;
    const size_t count = static_cast<size_t>(h.width) * h.height;
    const size_t raw_size = count * pixel_bytes;
    std::vector<uint8_t> raw;
    if (!h.rle()) {
      if (pos + raw_size > d.size()) return Err(OM_CODEC_DECODE_FAILED);
      raw.assign(d.begin() + static_cast<std::ptrdiff_t>(pos), d.begin() + static_cast<std::ptrdiff_t>(pos + raw_size));
    } else {
      raw.reserve(raw_size);
      while (raw.size() < raw_size) {
        if (pos >= d.size()) return Err(OM_CODEC_DECODE_FAILED);
        const uint8_t header = d[pos++];
        const size_t n = static_cast<size_t>(header & 0x7F) + 1;
        if ((header & 0x80) != 0) {
          if (pos + pixel_bytes > d.size()) return Err(OM_CODEC_DECODE_FAILED);
          for (size_t k = 0; k < n; ++k) raw.insert(raw.end(), &d[pos], &d[pos] + pixel_bytes);
          pos += pixel_bytes;
        } else {
          const size_t bytes = n * pixel_bytes;
          if (pos + bytes > d.size()) return Err(OM_CODEC_DECODE_FAILED);
          raw.insert(raw.end(), &d[pos], &d[pos] + bytes);
          pos += bytes;
        }
      }
      raw.resize(raw_size);
    }

    Picture pic(OM_FORMAT_R8G8B8A8, h.width, h.height);
    const bool bottom_up = (h.descriptor & 0x20) == 0;
    const bool right_to_left = (h.descriptor & 0x10) != 0;
    const int type = h.type();
    for (uint32_t row = 0; row < h.height; ++row) {
      const uint32_t y = bottom_up ? h.height - 1 - row : row;
      uint8_t* dst = pic.planes.data[0] + static_cast<size_t>(y) * pic.planes.linesize[0];
      for (uint32_t col = 0; col < h.width; ++col) {
        const uint32_t x = right_to_left ? h.width - 1 - col : col;
        const uint8_t* s = &raw[(static_cast<size_t>(row) * h.width + col) * pixel_bytes];
        uint8_t* o = dst + static_cast<size_t>(x) * 4;
        if (type == 1) {
          const uint32_t index = h.depth == 16 ? (s[0] | (s[1] << 8)) : s[0];
          if (index < h.map_first || index - h.map_first >= h.map_length) return Err(OM_CODEC_DECODE_FAILED);
          std::memcpy(o, &palette[static_cast<size_t>(index - h.map_first) * 4], 4);
        } else if (type == 2) {
          decodeColor(s, h.depth, use_alpha, o);
        } else {
          o[0] = o[1] = o[2] = s[0];
          o[3] = h.depth == 16 ? s[1] : 255;
        }
      }
    }
    pic.color_space = OM_COLOR_SPACE_RGB;
    pic.color_range = OM_COLOR_RANGE_FULL;

    Frame frame;
    frame.pts = packet.pts;
    frame.dts = packet.dts;
    frame.data = std::move(pic);
    frames.push_back(std::move(frame));
    return Ok(std::move(frames));
  }
};

const CodecDescriptor CODEC_TGA = {
    .codec_id = OM_CODEC_TGA,
    .type = OM_MEDIA_IMAGE,
    .name = "tga",
    .long_name = "Truevision TGA",
    .vendor = "OpenMedia",
    .flags = NONE,
    .options = {IMAGE_ENC_CHANNELS, IMAGE_ENC_COMPRESS},
    .decoder_factory = [] { return std::make_unique<TGADecoder>(); },
    .encoder_factory = [] { return createTGAEncoder(); },
};

} // namespace openmedia
