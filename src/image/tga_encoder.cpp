#include <cstring>
#include <image/image_samples.hpp>
#include <image/tga_common.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/video.hpp>
#include <vector>

namespace openmedia {

// Truevision TGA: 8-bit grey (IMAGE_ENC_CHANNELS 1, Rec. 709 luma), 24-bit BGR or 32-bit BGRA
// with straight alpha, run-length encoded unless IMAGE_ENC_COMPRESS is false (packets never cross
// a scanline), top-left origin, with the TGA 2.0 footer.
class TGAEncoder final : public Encoder {
  image::EncodeSettings settings_;
  bool initialized_ = false;

public:
  auto configure(const EncoderOptions& options) -> OMError override {
    initialized_ = false;
    if (options.format.codec_id != OM_CODEC_TGA) return OM_CODEC_INVALID_PARAMS;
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
    if (pic->width > 65535 || pic->height > 65535) return Err(OM_CODEC_INVALID_PARAMS);

    const int channels = image::resolveChannels(settings_.channels, *pic, {4, 3, 1});
    const bool rle = settings_.compress;
    const auto n = static_cast<size_t>(channels);
    const uint32_t width = pic->width;

    std::vector<uint8_t> out = {
        0,                                                              // no image ID
        0,                                                              // no colour map
        static_cast<uint8_t>((channels == 1 ? 3 : 2) + (rle ? 8 : 0)), // image type
        0, 0, 0, 0, 0,                                                  // colour map specification
        0, 0, 0, 0,                                                     // origin
        static_cast<uint8_t>(width), static_cast<uint8_t>(width >> 8),
        static_cast<uint8_t>(pic->height), static_cast<uint8_t>(pic->height >> 8),
        static_cast<uint8_t>(channels * 8),
        static_cast<uint8_t>((channels == 4 ? 8 : 0) | 0x20), // alpha bits, top-left origin
    };

    std::vector<float> rgba(static_cast<size_t>(width) * 4);
    std::vector<uint8_t> row(static_cast<size_t>(width) * n);
    for (uint32_t y = 0; y < pic->height; ++y) {
      image::loadRow(*pic, y, rgba.data());
      for (uint32_t x = 0; x < width; ++x) {
        const float* p = &rgba[x * 4];
        uint8_t* q = &row[x * n];
        if (channels == 1) {
          q[0] = static_cast<uint8_t>(image::quantize(image::luma709(p[0], p[1], p[2]), 255.0f));
        } else {
          q[0] = static_cast<uint8_t>(image::quantize(p[2], 255.0f));
          q[1] = static_cast<uint8_t>(image::quantize(p[1], 255.0f));
          q[2] = static_cast<uint8_t>(image::quantize(p[0], 255.0f));
          if (channels == 4) q[3] = static_cast<uint8_t>(image::quantize(p[3], 255.0f));
        }
      }
      if (!rle) {
        out.insert(out.end(), row.begin(), row.end());
        continue;
      }
      const auto same = [&](uint32_t a, uint32_t b) { return std::memcmp(&row[a * n], &row[b * n], n) == 0; };
      uint32_t x = 0;
      while (x < width) {
        uint32_t run = 1;
        while (x + run < width && run < 128 && same(x, x + run)) ++run;
        if (run > 1) {
          out.push_back(static_cast<uint8_t>(0x80 | (run - 1)));
          out.insert(out.end(), row.data() + x * n, row.data() + x * n + n);
          x += run;
          continue;
        }
        uint32_t end = x;
        while (end < width && end - x < 128 && !(end + 1 < width && same(end, end + 1))) ++end;
        out.push_back(static_cast<uint8_t>(end - x - 1));
        out.insert(out.end(), row.data() + x * n, row.data() + end * n);
        x = end;
      }
    }
    // TGA 2.0 footer: no extension or developer area.
    out.insert(out.end(), 8, 0);
    static constexpr char SIGNATURE[18] = "TRUEVISION-XFILE.";
    out.insert(out.end(), SIGNATURE, SIGNATURE + 18);

    Packet packet;
    packet.allocate(out.size());
    std::memcpy(packet.bytes.data(), out.data(), out.size());
    packet.pts = frame.pts;
    packet.dts = frame.dts;
    packet.is_keyframe = true;
    packets.push_back(std::move(packet));
    return Ok(std::move(packets));
  }

  auto updateBitrate(const RateControlParams&) -> OMError override { return OM_COMMON_NOT_SUPPORTED; }

  auto requestKeyframe() -> OMError override { return initialized_ ? OM_SUCCESS : OM_COMMON_NOT_INITIALIZED; }
};

auto createTGAEncoder() -> std::unique_ptr<Encoder> {
  return std::make_unique<TGAEncoder>();
}

} // namespace openmedia
