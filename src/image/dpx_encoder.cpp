#include <image/dpx_common.hpp>
#include <image/image_samples.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/metadata_keys.hpp>
#include <openmedia/video.hpp>

namespace openmedia {

// DPX v2.0 with one image element: luma (6), RGB (50) or RGBA (51); 8/10/12/16-bit codes or
// 32-bit floats; filled method A (the default), method B or packed; either byte order.
class DPXEncoder final : public Encoder {
  image::EncodeSettings settings_;
  int packing_ = 1;
  Dictionary extra_;
  bool initialized_ = false;

public:
  auto configure(const EncoderOptions& options) -> OMError override {
    initialized_ = false;
    if (options.format.codec_id != OM_CODEC_DPX) return OM_CODEC_INVALID_PARAMS;
    if (options.video_format.format != OM_FORMAT_UNKNOWN && !image::canLoad(options.video_format.format))
      return OM_CODEC_NOT_SUPPORTED;
    settings_ = image::readEncodeSettings(options.extra);
    if (settings_.bit_depth == 0) settings_.bit_depth = settings_.floating_point ? 32 : 10;
    const int bits = settings_.bit_depth;
    if (bits != 8 && bits != 10 && bits != 12 && bits != 16 && bits != 32) return OM_CODEC_INVALID_PARAMS;
    if (settings_.floating_point && bits != 32) return OM_CODEC_INVALID_PARAMS;
    if (settings_.channels != 0 && settings_.channels != 1 && settings_.channels != 3 && settings_.channels != 4)
      return OM_CODEC_INVALID_PARAMS;
    packing_ = options.extra.getInt32(DPX_ENC_PACKING, 1);
    if (packing_ < 0 || packing_ > 2) return OM_CODEC_INVALID_PARAMS;
    if (options.extra.contains(TIMECODE) &&
        film::timecodeToBcd(image::stringOf(options.extra, TIMECODE)) == film::dpx::UNDEFINED)
      return OM_CODEC_INVALID_PARAMS;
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
    namespace d = film::dpx;

    const int bits = settings_.bit_depth;
    const int channels = image::resolveChannels(settings_.channels, *pic, {3, 4, 1});
    // Packing means something for 10 and 12 bits only; other depths are stored packed (0).
    const auto packing = (bits == 10 || bits == 12) ? static_cast<film::Packing>(packing_) : film::Packing::Packed;
    const bool big = settings_.big_endian.value_or(true);
    const size_t width = pic->width, height = pic->height;
    const size_t count = width * static_cast<size_t>(channels);
    const size_t row_bytes = film::rowBytes(count, bits, packing, false);
    const size_t file_size = d::HEADER_SIZE + row_bytes * height;

    Packet packet;
    packet.allocate(file_size);
    std::span<uint8_t> out = packet.bytes;
    std::memset(out.data(), 0xFF, d::HEADER_SIZE); // DPX marks unset fields with all ones
    std::memset(out.data() + d::HEADER_SIZE, 0, file_size - d::HEADER_SIZE);
    film::Fields h(out.subspan(0, d::HEADER_SIZE), big);
    h.setU32(0, d::MAGIC);
    h.setU32(d::IMAGE_OFFSET, static_cast<uint32_t>(d::HEADER_SIZE));
    h.setText(d::VERSION, "V2.0", 8);
    h.setU32(d::FILE_SIZE, static_cast<uint32_t>(file_size));
    h.setU32(d::DITTO_KEY, 1);
    h.setU32(d::GENERIC_SIZE, 1664);
    h.setU32(d::INDUSTRY_SIZE, 384);
    h.setU32(d::USER_SIZE, 0);
    h.setText(d::FILE_NAME, image::stringOf(extra_, FILENAME), 100);
    h.setText(d::TIME_STAMP, "", 24);
    const std::string creator = extra_.contains(ENCODER) ? image::stringOf(extra_, ENCODER) : std::string("OpenMedia");
    h.setText(d::CREATOR, creator, 100);
    h.setText(d::PROJECT, image::stringOf(extra_, DPX_PROJECT), 200);
    h.setText(d::COPYRIGHT, image::stringOf(extra_, "dpx.copyright"), 200);
    h.setText(d::RESERVED1, "", 104); // encryption key (660) stays undefined: not encrypted

    h.setU16(d::ORIENTATION, 0);
    h.setU16(d::ELEMENT_COUNT, 1);
    h.setU32(d::WIDTH, static_cast<uint32_t>(width));
    h.setU32(d::HEIGHT, static_cast<uint32_t>(height));
    const size_t e = d::ELEMENT;
    h.setU32(e + d::DATA_SIGN, 0);
    if (bits != 32) {
      h.setU32(e + d::REF_LOW_DATA, 0);
      h.setU32(e + d::REF_HIGH_DATA, (1u << bits) - 1u);
    }
    const int transfer = extra_.getInt32(DPX_TRANSFER, 1);
    const int colorimetric = extra_.contains(DPX_COLORIMETRIC) ? extra_.getInt32(DPX_COLORIMETRIC) : transfer;
    h.setU8(e + d::DESCRIPTOR, static_cast<uint8_t>(channels == 1 ? 6 : channels == 3 ? 50 : 51));
    h.setU8(e + d::TRANSFER, static_cast<uint8_t>(transfer));
    h.setU8(e + d::COLORIMETRIC, static_cast<uint8_t>(colorimetric));
    h.setU8(e + d::BIT_SIZE, static_cast<uint8_t>(bits));
    h.setU16(e + d::PACKING, static_cast<uint16_t>(packing));
    h.setU16(e + d::ENCODING, 0);
    h.setU32(e + d::DATA_OFFSET, static_cast<uint32_t>(d::HEADER_SIZE));
    h.setU32(e + d::EOL_PADDING, 0);
    h.setU32(e + d::EOI_PADDING, 0);
    h.setText(e + d::DESCRIPTION, "IMAGE DESCRIPTION DATA", 32);
    h.setText(d::RESERVED2, "", 52);

    h.setU32(d::SOURCE_X_OFFSET, 0);
    h.setU32(d::SOURCE_X_OFFSET + 4, 0);
    h.setU32(d::SOURCE_ORIG_WIDTH, static_cast<uint32_t>(width));
    h.setU32(d::SOURCE_ORIG_WIDTH + 4, static_cast<uint32_t>(height));
    h.setText(d::SOURCE_FILE_NAME, "", 100);
    h.setText(d::SOURCE_TIME, "", 24);
    h.setText(d::INPUT_DEVICE, "", 32);
    h.setText(d::INPUT_SERIAL, "", 32);
    for (size_t i = 0; i < 4; ++i) h.setU16(d::BORDER + 2 * i, 0);
    h.setU32(d::ASPECT, 1);
    h.setU32(d::ASPECT + 4, 1);
    h.setText(d::FILM_MAKER, "", d::FILM_FRAME_RATE - d::FILM_MAKER);
    h.setText(d::FILM_FRAME_ID, "", 32);
    h.setText(d::FILM_SLATE, "", 100);
    const float rate = extra_.getFloat(DPX_FRAME_RATE, 0.0f);
    if (rate > 0.0f) {
      h.setF32(d::FILM_FRAME_RATE, rate);
      h.setF32(d::TV_FRAME_RATE, rate);
    }
    if (extra_.contains(TIMECODE)) {
      h.setU32(d::TV_TIMECODE, film::timecodeToBcd(image::stringOf(extra_, TIMECODE)));
      h.setU32(d::TV_USER_BITS, 0);
    }
    h.setU8(d::TV_INTERLACE, 0);

    std::vector<float> rgba(width * 4);
    std::vector<uint32_t> codes(count);
    const float largest = static_cast<float>((bits == 32 ? 0u : (1u << bits) - 1u));
    for (size_t y = 0; y < height; ++y) {
      image::loadRow(*pic, static_cast<uint32_t>(y), rgba.data());
      for (size_t x = 0; x < width; ++x) {
        const float* p = rgba.data() + x * 4;
        float s[4] = {p[0], p[1], p[2], p[3]};
        if (channels == 1) s[0] = image::luma709(p[0], p[1], p[2]);
        for (int c = 0; c < channels; ++c) {
          uint32_t code;
          if (bits == 32) {
            std::memcpy(&code, &s[c], 4);
          } else {
            code = image::quantize(s[c], largest);
          }
          codes[x * static_cast<size_t>(channels) + static_cast<size_t>(c)] = code;
        }
      }
      film::packRow(codes.data(), count, bits, packing, big, true, out.data() + d::HEADER_SIZE + y * row_bytes);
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

auto createDPXEncoder() -> std::unique_ptr<Encoder> {
  return std::make_unique<DPXEncoder>();
}

} // namespace openmedia
