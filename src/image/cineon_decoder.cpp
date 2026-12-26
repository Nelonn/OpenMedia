#include <codecs.hpp>
#include <image/dpx_common.hpp>
#include <image/image_samples.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/video.hpp>

namespace openmedia {

// Kodak Cineon: 1 or 3 pixel-interleaved channels of 8, 10 or 16 bits (packings 0, 5 and 6),
// either byte order. Codes are divided by their largest code and stay printing density: turning
// Cineon log into light is the caller's colour pipeline.
class CineonDecoder final : public Decoder {
  Dictionary extra_;
  bool initialized_ = false;
  uint32_t width_ = 0, height_ = 0;

public:
  auto configure(const DecoderOptions& options) -> OMError override {
    if (options.format.codec_id != OM_CODEC_CINEON) return OM_CODEC_INVALID_PARAMS;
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
    info.video_format = {image::outputFormat(extra_, OM_FORMAT_RGBA64), width_, height_};
    return info;
  }

  void flush() override {}

  auto decode(const Packet& packet) -> Result<std::vector<Frame>, OMError> override {
    std::vector<Frame> frames;
    if (packet.bytes.empty()) return Ok(std::move(frames));
    film::cineon::Info info;
    if (!film::cineon::parse(packet.bytes, info)) return Err(OM_CODEC_DECODE_FAILED);

    const OMPixelFormat format = image::outputFormat(extra_, image::nativeFormat(info.bits, false));
    image::RgbaPictureWriter out(format, info.width, info.height);
    const size_t count = static_cast<size_t>(info.width) * static_cast<size_t>(info.channels);
    std::vector<uint32_t> codes(count);
    const float scale = 1.0f / static_cast<float>((1u << info.bits) - 1u);
    const bool flip_x = info.orientation == 1 || info.orientation == 3;
    const bool flip_y = info.orientation == 2 || info.orientation == 3;
    for (uint32_t y = 0; y < info.height; ++y) {
      const uint32_t file_row = flip_y ? info.height - 1 - y : y;
      film::unpackRow(packet.bytes.data() + info.data_offset + file_row * info.row_bytes, count, info.bits, info.packing,
                      info.big, false, codes.data());
      float* row = out.row();
      for (uint32_t x = 0; x < info.width; ++x) {
        const uint32_t fx = flip_x ? info.width - 1 - x : x;
        const uint32_t* px = codes.data() + static_cast<size_t>(fx) * info.channels;
        float* o = row + static_cast<size_t>(x) * 4;
        if (info.channels == 1) {
          o[0] = o[1] = o[2] = static_cast<float>(px[0]) * scale;
        } else {
          for (int c = 0; c < 3; ++c) o[c] = static_cast<float>(px[c]) * scale;
        }
        o[3] = 1.0f;
      }
      out.store(y);
    }
    Picture& pic = out.picture();
    pic.color_space = OM_COLOR_SPACE_RGB;
    pic.color_range = OM_COLOR_RANGE_FULL;
    pic.transfer_char = OM_TRANSFER_UNKNOWN; // printing density
    pic.color_primaries = OM_PRIMARIES_UNKNOWN;
    pic.is_keyframe = true;
    Frame frame;
    frame.pts = packet.pts;
    frame.dts = packet.dts;
    frame.data = std::move(pic);
    frames.push_back(std::move(frame));
    return Ok(std::move(frames));
  }
};

const CodecDescriptor CODEC_CINEON = {
    .codec_id = OM_CODEC_CINEON,
    .type = OM_MEDIA_IMAGE,
    .name = "cineon",
    .long_name = "Kodak Cineon image decoder and encoder",
    .vendor = "OpenMedia",
    .flags = NONE,
    .caps = CodecCaps {.video = VideoCodecCaps {.pix_fmts = {OM_FORMAT_R8G8B8A8, OM_FORMAT_RGBA64, OM_FORMAT_RGBA_F16,
                                                             OM_FORMAT_RGBA_F32}}},
    .options = {IMAGE_DEC_PIXEL_FORMAT, IMAGE_ENC_CHANNELS, IMAGE_ENC_BIT_DEPTH},
    .decoder_factory = [] { return std::make_unique<CineonDecoder>(); },
    .encoder_factory = [] { return createCineonEncoder(); },
};

} // namespace openmedia
