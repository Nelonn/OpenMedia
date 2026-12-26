#include <image/image_samples.hpp>
#include <image/pnm_common.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/video.hpp>

namespace openmedia {

// The Portable Float Map: "Pf" (IMAGE_ENC_CHANNELS 1: Rec. 709 luma) or "PF", 32-bit floats as the
// picture holds them, little-endian unless IMAGE_ENC_BIG_ENDIAN, rows bottom to top. No alpha.
class PFMEncoder final : public Encoder {
  image::EncodeSettings settings_;
  bool initialized_ = false;

public:
  auto configure(const EncoderOptions& options) -> OMError override {
    initialized_ = false;
    if (options.format.codec_id != OM_CODEC_PFM) return OM_CODEC_INVALID_PARAMS;
    if (options.video_format.format != OM_FORMAT_UNKNOWN && !image::canLoad(options.video_format.format)) {
      return OM_CODEC_NOT_SUPPORTED;
    }
    settings_ = image::readEncodeSettings(options.extra);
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
    const bool big = settings_.big_endian.value_or(false);
    const std::string header = std::string(channels == 3 ? "PF" : "Pf") + "\n" + std::to_string(pic->width) + " " +
                               std::to_string(pic->height) + "\n" + (big ? "1.0" : "-1.0") + "\n";
    const size_t row_bytes = static_cast<size_t>(pic->width) * static_cast<size_t>(channels) * 4;
    std::vector<uint8_t> out(header.size() + row_bytes * pic->height);
    std::memcpy(out.data(), header.data(), header.size());
    std::vector<float> rgba(static_cast<size_t>(pic->width) * 4);
    for (uint32_t y = 0; y < pic->height; ++y) {
      image::loadRow(*pic, y, rgba.data());
      uint8_t* dst = out.data() + header.size() + static_cast<size_t>(pic->height - 1 - y) * row_bytes;
      for (uint32_t x = 0; x < pic->width; ++x) {
        const float* p = &rgba[x * 4];
        const float samples[3] = {channels == 1 ? image::luma709(p[0], p[1], p[2]) : p[0], p[1], p[2]};
        for (int c = 0; c < channels; ++c) {
          uint32_t bits;
          std::memcpy(&bits, &samples[c], 4);
          uint8_t* q = dst + (static_cast<size_t>(x) * channels + c) * 4;
          for (int b = 0; b < 4; ++b) q[b] = static_cast<uint8_t>(bits >> (big ? 24 - 8 * b : 8 * b));
        }
      }
    }
    packets.push_back(pnm::packetOf(out, frame.pts, frame.dts));
    return Ok(std::move(packets));
  }

  auto updateBitrate(const RateControlParams&) -> OMError override { return OM_COMMON_NOT_SUPPORTED; }

  auto requestKeyframe() -> OMError override { return initialized_ ? OM_SUCCESS : OM_COMMON_NOT_INITIALIZED; }
};

auto createPFMEncoder() -> std::unique_ptr<Encoder> {
  return std::make_unique<PFMEncoder>();
}

} // namespace openmedia
