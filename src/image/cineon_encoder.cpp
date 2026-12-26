#include <image/dpx_common.hpp>
#include <image/image_samples.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/metadata_keys.hpp>
#include <openmedia/video.hpp>

namespace openmedia {

// Cineon 4.5: big-endian, pixel interleaved, 1 or 3 channels of 8, 10 (the usual) or 16 bits,
// samples left justified in 32-bit words (packing 5). ENCODER names the input device.
class CineonEncoder final : public Encoder {
  image::EncodeSettings settings_;
  Dictionary extra_;
  bool initialized_ = false;

public:
  auto configure(const EncoderOptions& options) -> OMError override {
    initialized_ = false;
    if (options.format.codec_id != OM_CODEC_CINEON) return OM_CODEC_INVALID_PARAMS;
    if (options.video_format.format != OM_FORMAT_UNKNOWN && !image::canLoad(options.video_format.format))
      return OM_CODEC_NOT_SUPPORTED;
    settings_ = image::readEncodeSettings(options.extra);
    if (settings_.bit_depth == 0) settings_.bit_depth = 10;
    if (settings_.bit_depth != 8 && settings_.bit_depth != 10 && settings_.bit_depth != 16) return OM_CODEC_INVALID_PARAMS;
    if (settings_.floating_point) return OM_CODEC_INVALID_PARAMS;
    extra_ = options.extra;
    initialized_ = true;
    return OM_SUCCESS;
  }

  auto getInfo() -> EncodingInfo override { return {}; }

  auto encode(const Frame& frame) -> Result<std::vector<Packet>, OMError> override {
    if (!initialized_) return Err(OM_COMMON_NOT_INITIALIZED);
    std::vector<Packet> packets;
    const auto* pic = std::get_if<Picture>(&frame.data);
    if (pic == nullptr || pic->width == 0 || pic->height == 0) return Ok(std::move(packets));
    if (!image::canLoad(pic->format) || pic->planes.data[0] == nullptr) return Err(OM_CODEC_NOT_SUPPORTED);
    namespace c = film::cineon;

    const int bits = settings_.bit_depth;
    const int channels = image::resolveChannels(settings_.channels, *pic, {3, 1});
    const size_t width = pic->width, height = pic->height;
    const size_t count = width * static_cast<size_t>(channels);
    const auto packing = bits == 10 ? film::Packing::FilledA : film::Packing::Packed; // left justified (5)
    const size_t row_bytes = film::rowBytes(count, bits, packing, true);
    const size_t file_size = c::HEADER_SIZE + row_bytes * height;
    const uint32_t max_code = (1u << bits) - 1u;
    const std::string name = image::stringOf(extra_, FILENAME);
    const std::string device = extra_.contains(ENCODER) ? image::stringOf(extra_, ENCODER) : std::string("OpenMedia");

    Packet packet;
    packet.allocate(file_size);
    std::span<uint8_t> out = packet.bytes;
    std::memset(out.data(), 0, file_size);
    film::Fields h(out.subspan(0, c::HEADER_SIZE), true);
    h.setU32(0, c::MAGIC);
    h.setU32(c::IMAGE_OFFSET, static_cast<uint32_t>(c::HEADER_SIZE));
    h.setU32(c::GENERIC_SIZE, 1024);
    h.setU32(c::INDUSTRY_SIZE, 1024);
    h.setU32(c::USER_SIZE, 0);
    h.setU32(c::FILE_SIZE, static_cast<uint32_t>(file_size));
    h.setText(c::VERSION, "V4.5", 8);
    h.setText(c::FILE_NAME, name, 100);
    h.setText(c::DATE, "", 12);
    h.setText(c::TIME, "", 12);
    h.setU8(c::ORIENTATION, 0);
    h.setU8(c::CHANNEL_COUNT, static_cast<uint8_t>(channels));
    for (int ch = 0; ch < 8; ++ch) {
      const size_t rec = c::CHANNEL + 28 * static_cast<size_t>(ch);
      if (ch >= channels) {
        std::memset(out.data() + rec, 0xFF, 28);
        continue;
      }
      h.setU8(rec + c::DESIGNATOR1, 0);
      h.setU8(rec + c::DESIGNATOR2, static_cast<uint8_t>(channels == 1 ? 0 : ch + 1));
      h.setU8(rec + c::BITS_PER_PIXEL, static_cast<uint8_t>(bits));
      h.setU32(rec + c::PIXELS_PER_LINE, static_cast<uint32_t>(width));
      h.setU32(rec + c::LINES_PER_IMAGE, static_cast<uint32_t>(height));
      h.setF32(rec + c::MIN_DATA, 0.0f);
      h.setF32(rec + c::MIN_QUANTITY, 0.0f);
      h.setF32(rec + c::MAX_DATA, static_cast<float>(max_code));
      h.setF32(rec + c::MAX_QUANTITY, 2.048f); // printing density of the largest code
    }
    for (size_t i = c::WHITE_POINT; i < c::LABEL; i += 4) h.setU32(i, c::UNDEFINED_FLOAT);
    h.setText(c::LABEL, "", 200);
    h.setU8(c::INTERLEAVE, 0);
    h.setU8(c::PACKING, 5);
    h.setU8(c::DATA_SIGNED, 0);
    h.setU8(c::IMAGE_SENSE, 0);
    h.setU32(c::EOL_PADDING, 0);
    h.setU32(c::EOC_PADDING, 0);
    h.setU32(c::X_OFFSET, 0);
    h.setU32(c::X_OFFSET + 4, 0);
    h.setText(c::SOURCE_FILE_NAME, name, 100);
    h.setText(c::SOURCE_DATE, "", 12);
    h.setText(c::SOURCE_TIME, "", 12);
    h.setText(c::INPUT_DEVICE, device, 64);
    h.setText(c::DEVICE_MODEL, "", 32);
    h.setText(c::DEVICE_SERIAL, "", 32);
    h.setU32(c::X_PITCH, c::UNDEFINED_FLOAT);
    h.setU32(c::Y_PITCH, c::UNDEFINED_FLOAT);
    h.setU32(c::GAMMA, c::UNDEFINED_FLOAT);
    std::memset(out.data() + 1024, 0xFF, 1024); // the motion-picture industry header is undefined

    std::vector<float> rgba(width * 4);
    std::vector<uint32_t> codes(count);
    for (size_t y = 0; y < height; ++y) {
      image::loadRow(*pic, static_cast<uint32_t>(y), rgba.data());
      for (size_t x = 0; x < width; ++x) {
        const float* p = rgba.data() + x * 4;
        if (channels == 1) {
          codes[x] = image::quantize(image::luma709(p[0], p[1], p[2]), static_cast<float>(max_code));
        } else {
          for (size_t k = 0; k < 3; ++k) codes[x * 3 + k] = image::quantize(p[k], static_cast<float>(max_code));
        }
      }
      film::packRow(codes.data(), count, bits, packing, true, false, out.data() + c::HEADER_SIZE + y * row_bytes);
    }

    packet.pts = frame.pts;
    packet.dts = frame.dts;
    packet.is_keyframe = true;
    packets.push_back(std::move(packet));
    return Ok(std::move(packets));
  }

  auto updateBitrate(const RateControlParams&) -> OMError override { return OM_COMMON_NOT_SUPPORTED; }
  auto requestKeyframe() -> OMError override { return initialized_ ? OM_SUCCESS : OM_COMMON_NOT_INITIALIZED; }
};

auto createCineonEncoder() -> std::unique_ptr<Encoder> {
  return std::make_unique<CineonEncoder>();
}

} // namespace openmedia
