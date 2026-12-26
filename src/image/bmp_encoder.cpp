#include <cmath>
#include <cstring>
#include <image/bmp_common.hpp>
#include <image/image_samples.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/metadata_keys.hpp>
#include <openmedia/video.hpp>
#include <vector>

namespace openmedia {

namespace {

constexpr uint32_t BI_RGB = 0;
constexpr uint32_t BI_BITFIELDS = 3;

void put16(std::vector<uint8_t>& out, uint32_t v) {
  out.push_back(static_cast<uint8_t>(v));
  out.push_back(static_cast<uint8_t>(v >> 8));
}

void put32(std::vector<uint8_t>& out, uint32_t v) {
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

} // namespace

// Windows bitmaps: 24-bit BGR, or 32-bit BGRA (IMAGE_ENC_CHANNELS 4, or a picture with
// transparency) with a V4 header whose alpha mask says the fourth byte is straight alpha; rows
// bottom-up. IMAGE_DPI sets the pixels per metre (default 72 dpi).
class BMPEncoder final : public Encoder {
  image::EncodeSettings settings_;
  float dpi_ = 72.0f;
  bool initialized_ = false;

public:
  auto configure(const EncoderOptions& options) -> OMError override {
    initialized_ = false;
    if (options.format.codec_id != OM_CODEC_BMP) return OM_CODEC_INVALID_PARAMS;
    if (options.video_format.format != OM_FORMAT_UNKNOWN && !image::canLoad(options.video_format.format)) {
      return OM_CODEC_NOT_SUPPORTED;
    }
    settings_ = image::readEncodeSettings(options.extra);
    dpi_ = options.extra.getFloat(IMAGE_DPI, 72.0f);
    if (!(dpi_ > 0.0f) || !std::isfinite(dpi_)) dpi_ = 72.0f;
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
    if (pic->width > 0x7FFFFFFFu || pic->height > 0x7FFFFFFFu) return Err(OM_CODEC_INVALID_PARAMS);

    const bool alpha = image::resolveChannels(settings_.channels, *pic, {4, 3}) == 4;
    const uint32_t dib_size = alpha ? 108 : 40;
    const size_t bpp = alpha ? 4 : 3;
    const size_t row_bytes = (static_cast<size_t>(pic->width) * bpp * 8 + 31) / 32 * 4;
    const size_t image_bytes = row_bytes * pic->height;
    const uint32_t data_offset = 14 + dib_size;
    if (data_offset + image_bytes > 0xFFFFFFFFu) return Err(OM_CODEC_INVALID_PARAMS);
    const auto ppm = static_cast<uint32_t>(std::lround(dpi_ / 0.0254f));

    std::vector<uint8_t> out;
    out.reserve(data_offset + image_bytes);
    out.push_back('B');
    out.push_back('M');
    put32(out, static_cast<uint32_t>(data_offset + image_bytes));
    put32(out, 0);
    put32(out, data_offset);
    put32(out, dib_size);
    put32(out, pic->width);
    put32(out, pic->height); // positive: bottom-up
    put16(out, 1);
    put16(out, alpha ? 32 : 24);
    put32(out, alpha ? BI_BITFIELDS : BI_RGB);
    put32(out, static_cast<uint32_t>(image_bytes));
    put32(out, ppm);
    put32(out, ppm);
    put32(out, 0);
    put32(out, 0);
    if (alpha) {
      put32(out, 0x00FF0000);
      put32(out, 0x0000FF00);
      put32(out, 0x000000FF);
      put32(out, 0xFF000000);
      put32(out, 0x73524742); // 'sRGB' colour space
      out.insert(out.end(), 36 + 12, 0); // endpoints and gamma, unused with sRGB
    }

    const size_t rows_at = out.size();
    out.resize(rows_at + image_bytes, 0);
    std::vector<float> rgba(static_cast<size_t>(pic->width) * 4);
    for (uint32_t y = 0; y < pic->height; ++y) {
      image::loadRow(*pic, y, rgba.data());
      uint8_t* dst = out.data() + rows_at + static_cast<size_t>(pic->height - 1 - y) * row_bytes;
      for (uint32_t x = 0; x < pic->width; ++x) {
        const float* p = &rgba[x * 4];
        uint8_t* q = dst + x * bpp;
        q[0] = static_cast<uint8_t>(image::quantize(p[2], 255.0f));
        q[1] = static_cast<uint8_t>(image::quantize(p[1], 255.0f));
        q[2] = static_cast<uint8_t>(image::quantize(p[0], 255.0f));
        if (alpha) q[3] = static_cast<uint8_t>(image::quantize(p[3], 255.0f));
      }
    }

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

auto createBMPEncoder() -> std::unique_ptr<Encoder> {
  return std::make_unique<BMPEncoder>();
}

} // namespace openmedia
