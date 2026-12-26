#include <codecs.hpp>
#include <image/image_samples.hpp>
#include <image/pnm_common.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/video.hpp>

namespace openmedia {

// The Portable Float Map: "Pf" grey or "PF" colour, 32-bit floats in the byte order the scale's
// sign says (negative: little-endian), rows bottom to top. Samples come out as stored (the scale's
// magnitude is not applied); grey fills R = G = B; alpha is 1.
class PFMDecoder final : public Decoder {
  Dictionary extra_;
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  bool initialized_ = false;

public:
  auto configure(const DecoderOptions& options) -> OMError override {
    if (options.format.codec_id != OM_CODEC_PFM) return OM_CODEC_INVALID_PARAMS;
    extra_ = options.extra;
    width_ = options.format.video.width;
    height_ = options.format.video.height;
    initialized_ = true;
    return OM_SUCCESS;
  }

  auto getInfo() -> std::optional<DecodingInfo> override {
    if (!initialized_) return std::nullopt;
    DecodingInfo info;
    info.media_type = OM_MEDIA_IMAGE;
    info.video_format = {image::outputFormat(extra_, OM_FORMAT_RGBA_F32), width_, height_};
    return info;
  }

  void flush() override {}

  auto decode(const Packet& packet) -> Result<std::vector<Frame>, OMError> override {
    std::vector<Frame> frames;
    if (packet.bytes.empty()) return Ok(std::move(frames));
    pnm::Header h;
    if (!pnm::parseHeader(packet.bytes, h) || !h.pfm) return Err(OM_CODEC_DECODE_FAILED);
    if (packet.bytes.size() < h.data_offset + pnm::rasterBytes(h)) return Err(OM_CODEC_DECODE_FAILED);

    image::RgbaPictureWriter out(image::outputFormat(extra_, OM_FORMAT_RGBA_F32), h.width, h.height);
    const auto channels = static_cast<size_t>(h.channels);
    const size_t row_bytes = static_cast<size_t>(h.width) * channels * 4;
    const uint8_t* raster = packet.bytes.data() + h.data_offset;
    for (uint32_t y = 0; y < h.height; ++y) {
      const uint8_t* src = raster + static_cast<size_t>(h.height - 1 - y) * row_bytes; // bottom-up
      float* row = out.row();
      for (uint32_t x = 0; x < h.width; ++x) {
        float s[3];
        for (size_t c = 0; c < channels; ++c) {
          const uint8_t* p = src + (x * channels + c) * 4;
          const uint32_t bits = h.big_endian
                                    ? (static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 |
                                       static_cast<uint32_t>(p[2]) << 8 | p[3])
                                    : (static_cast<uint32_t>(p[3]) << 24 | static_cast<uint32_t>(p[2]) << 16 |
                                       static_cast<uint32_t>(p[1]) << 8 | p[0]);
          std::memcpy(&s[c], &bits, 4);
        }
        row[x * 4 + 0] = s[0];
        row[x * 4 + 1] = channels == 3 ? s[1] : s[0];
        row[x * 4 + 2] = channels == 3 ? s[2] : s[0];
        row[x * 4 + 3] = 1.0f;
      }
      out.store(y);
    }

    Picture& pic = out.picture();
    pic.color_space = OM_COLOR_SPACE_RGB;
    pic.color_range = OM_COLOR_RANGE_FULL;
    pic.transfer_char = OM_TRANSFER_LINEAR;
    Frame frame;
    frame.pts = packet.pts;
    frame.dts = packet.dts;
    frame.data = std::move(pic);
    frames.push_back(std::move(frame));
    return Ok(std::move(frames));
  }
};

const CodecDescriptor CODEC_PFM = {
    .codec_id = OM_CODEC_PFM,
    .type = OM_MEDIA_IMAGE,
    .name = "pfm",
    .long_name = "Portable Float Map",
    .vendor = "OpenMedia",
    .flags = NONE,
    .caps = CodecCaps {.video = VideoCodecCaps {.pix_fmts = {OM_FORMAT_R8G8B8A8, OM_FORMAT_B8G8R8A8, OM_FORMAT_RGBA64, OM_FORMAT_RGBA_F16,
                                                             OM_FORMAT_RGBA_F32, OM_FORMAT_GRAY8, OM_FORMAT_GRAY16}}},
    .options = {IMAGE_DEC_PIXEL_FORMAT, IMAGE_ENC_CHANNELS, IMAGE_ENC_BIG_ENDIAN},
    .decoder_factory = [] { return std::make_unique<PFMDecoder>(); },
    .encoder_factory = [] { return createPFMEncoder(); },
};

} // namespace openmedia
