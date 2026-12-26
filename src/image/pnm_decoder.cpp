#include <codecs.hpp>
#include <image/image_samples.hpp>
#include <image/pnm_common.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/video.hpp>

namespace openmedia {

// PGM and PPM, binary (P5, P6: big-endian 8- or 16-bit codes) or decimal text (P2, P3), any maxval
// up to 65535. Codes are divided by the maxval; grey fills R = G = B; alpha is 1.
class PNMDecoder final : public Decoder {
  Dictionary extra_;
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  bool initialized_ = false;

public:
  auto configure(const DecoderOptions& options) -> OMError override {
    if (options.format.codec_id != OM_CODEC_PNM) return OM_CODEC_INVALID_PARAMS;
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
    info.video_format = {image::outputFormat(extra_, OM_FORMAT_R8G8B8A8), width_, height_};
    return info;
  }

  void flush() override {}

  auto decode(const Packet& packet) -> Result<std::vector<Frame>, OMError> override {
    std::vector<Frame> frames;
    if (packet.bytes.empty()) return Ok(std::move(frames)); // drain: nothing is held back
    pnm::Header h;
    if (!pnm::parseHeader(packet.bytes, h) || h.pfm) return Err(OM_CODEC_DECODE_FAILED);

    const OMPixelFormat format =
        image::outputFormat(extra_, h.max_value > 255 ? OM_FORMAT_RGBA64 : OM_FORMAT_R8G8B8A8);
    image::RgbaPictureWriter out(format, h.width, h.height);
    const float scale = 1.0f / static_cast<float>(h.max_value);
    const auto channels = static_cast<size_t>(h.channels);
    std::vector<float> samples(static_cast<size_t>(h.width) * channels);

    pnm::Scanner text(packet.bytes, h.data_offset);
    const uint8_t* raster = packet.bytes.data() + h.data_offset;
    const size_t sample_bytes = h.max_value > 255 ? 2 : 1;
    if (!h.ascii && packet.bytes.size() < h.data_offset + pnm::rasterBytes(h)) return Err(OM_CODEC_DECODE_FAILED);

    for (uint32_t y = 0; y < h.height; ++y) {
      for (size_t i = 0; i < samples.size(); ++i) {
        uint32_t code;
        if (h.ascii) {
          const int64_t v = text.number();
          if (v < 0 || v > h.max_value) return Err(OM_CODEC_DECODE_FAILED);
          code = static_cast<uint32_t>(v);
        } else {
          const uint8_t* p = raster + (static_cast<size_t>(y) * samples.size() + i) * sample_bytes;
          code = sample_bytes == 2 ? (static_cast<uint32_t>(p[0]) << 8 | p[1]) : p[0];
          if (code > h.max_value) code = h.max_value;
        }
        samples[i] = static_cast<float>(code) * scale;
      }
      float* row = out.row();
      for (uint32_t x = 0; x < h.width; ++x) {
        const float* s = &samples[x * channels];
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
    Frame frame;
    frame.pts = packet.pts;
    frame.dts = packet.dts;
    frame.data = std::move(pic);
    frames.push_back(std::move(frame));
    return Ok(std::move(frames));
  }
};

const CodecDescriptor CODEC_PNM = {
    .codec_id = OM_CODEC_PNM,
    .type = OM_MEDIA_IMAGE,
    .name = "pnm",
    .long_name = "Netpbm PGM / PPM",
    .vendor = "OpenMedia",
    .flags = NONE,
    .caps = CodecCaps {.video = VideoCodecCaps {.pix_fmts = {OM_FORMAT_R8G8B8A8, OM_FORMAT_B8G8R8A8, OM_FORMAT_RGBA64, OM_FORMAT_RGBA_F16,
                                                             OM_FORMAT_RGBA_F32, OM_FORMAT_GRAY8, OM_FORMAT_GRAY16}}},
    .options = {IMAGE_DEC_PIXEL_FORMAT, IMAGE_ENC_CHANNELS, IMAGE_ENC_BIT_DEPTH, PNM_ENC_ASCII},
    .decoder_factory = [] { return std::make_unique<PNMDecoder>(); },
    .encoder_factory = [] { return createPNMEncoder(); },
};

} // namespace openmedia
