#include <image/image_samples.hpp>
#include <image/pnm_common.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/video.hpp>

namespace openmedia {

namespace {

auto is8Bit(OMPixelFormat format) -> bool {
  return format == OM_FORMAT_R8G8B8A8 || format == OM_FORMAT_B8G8R8A8 || format == OM_FORMAT_GRAY8;
}

} // namespace

// PGM (IMAGE_ENC_CHANNELS 1: Rec. 709 luma) or PPM, binary or decimal text (PNM_ENC_ASCII), 8 or
// 16 bits a sample (maxval 255 or 65535). Netpbm has no alpha: it is dropped.
class PNMEncoder final : public Encoder {
  image::EncodeSettings settings_;
  bool ascii_ = false;
  bool initialized_ = false;

public:
  auto configure(const EncoderOptions& options) -> OMError override {
    initialized_ = false;
    if (options.format.codec_id != OM_CODEC_PNM) return OM_CODEC_INVALID_PARAMS;
    if (options.video_format.format != OM_FORMAT_UNKNOWN && !image::canLoad(options.video_format.format)) {
      return OM_CODEC_NOT_SUPPORTED;
    }
    settings_ = image::readEncodeSettings(options.extra);
    if (settings_.bit_depth < 0 || settings_.bit_depth > 16) return OM_CODEC_INVALID_PARAMS;
    ascii_ = options.extra.getBool(PNM_ENC_ASCII, false);
    initialized_ = true;
    return OM_SUCCESS;
  }

  auto getInfo() -> EncodingInfo override { return {}; }

  auto encode(const Frame& frame) -> Result<std::vector<Packet>, OMError> override {
    if (!initialized_) return Err(OM_COMMON_NOT_INITIALIZED);
    std::vector<Packet> packets;
    const auto* pic = std::get_if<Picture>(&frame.data);
    if (pic == nullptr || pic->width == 0 || pic->height == 0) return Ok(std::move(packets));
    if (!image::canLoad(pic->format)) return Err(OM_CODEC_NOT_SUPPORTED);
    if (pic->planes.data[0] == nullptr) return Err(OM_CODEC_INVALID_PARAMS);

    const int channels = image::resolveChannels(settings_.channels, *pic, {3, 1});
    const int bits = settings_.bit_depth > 0 ? (settings_.bit_depth > 8 ? 16 : 8) : (is8Bit(pic->format) ? 8 : 16);
    const uint32_t max = bits == 16 ? 65535u : 255u;
    const char magic = ascii_ ? (channels == 3 ? '3' : '2') : (channels == 3 ? '6' : '5');
    const std::string header = std::string("P") + magic + "\n" + std::to_string(pic->width) + " " +
                               std::to_string(pic->height) + "\n" + std::to_string(max) + "\n";

    std::vector<uint8_t> out(header.begin(), header.end());
    const size_t per_row = static_cast<size_t>(pic->width) * static_cast<size_t>(channels);
    if (!ascii_) out.reserve(out.size() + per_row * pic->height * (bits / 8));
    std::vector<float> rgba(static_cast<size_t>(pic->width) * 4);
    std::string line;
    for (uint32_t y = 0; y < pic->height; ++y) {
      image::loadRow(*pic, y, rgba.data());
      line.clear();
      for (uint32_t x = 0; x < pic->width; ++x) {
        const float* p = &rgba[x * 4];
        float samples[3] = {p[0], p[1], p[2]};
        if (channels == 1) samples[0] = image::luma709(p[0], p[1], p[2]);
        for (int c = 0; c < channels; ++c) {
          const uint32_t code = image::quantize(samples[c], static_cast<float>(max));
          if (ascii_) {
            if (!line.empty()) line.push_back(' ');
            line += std::to_string(code);
          } else if (bits == 16) {
            out.push_back(static_cast<uint8_t>(code >> 8));
            out.push_back(static_cast<uint8_t>(code));
          } else {
            out.push_back(static_cast<uint8_t>(code));
          }
        }
      }
      if (ascii_) {
        line.push_back('\n');
        out.insert(out.end(), line.begin(), line.end());
      }
    }
    packets.push_back(pnm::packetOf(out, frame.pts, frame.dts));
    return Ok(std::move(packets));
  }

  auto updateBitrate(const RateControlParams&) -> OMError override { return OM_COMMON_NOT_SUPPORTED; }

  auto requestKeyframe() -> OMError override { return initialized_ ? OM_SUCCESS : OM_COMMON_NOT_INITIALIZED; }
};

auto createPNMEncoder() -> std::unique_ptr<Encoder> {
  return std::make_unique<PNMEncoder>();
}

} // namespace openmedia
