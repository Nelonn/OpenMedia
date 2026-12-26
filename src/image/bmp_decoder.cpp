#include <algorithm>
#include <bit>
#include <cstring>
#include <codecs.hpp>
#include <openmedia/video.hpp>
#include <vector>
#include <util/io_util.hpp>

#include <image/bmp_common.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/metadata_keys.hpp>

namespace openmedia {

// BITMAPINFOHEADER compression values
static constexpr uint32_t BMP_BI_RGB = 0;
static constexpr uint32_t BMP_BI_RLE8 = 1;
static constexpr uint32_t BMP_BI_RLE4 = 2;
static constexpr uint32_t BMP_BI_BITFIELDS = 3;
static constexpr uint32_t BMP_BI_ALPHABITFIELDS = 6;

// The header alone decides the picture size; refuse what no real BMP needs.
static constexpr uint64_t BMP_MAX_PIXELS = uint64_t {1} << 28;

// One channel of a bitfield mask, scaled to 8 bits on extraction.
struct BMPChannel {
  uint32_t mask = 0;
  uint32_t shift = 0;
  uint32_t bits = 0;

  static auto fromMask(uint32_t mask) -> BMPChannel {
    BMPChannel c;
    if (mask == 0) return c;
    c.mask = mask;
    c.shift = static_cast<uint32_t>(std::countr_zero(mask));
    c.bits = static_cast<uint32_t>(std::countr_one(mask >> c.shift));
    return c;
  }

  auto get(uint32_t pixel) const -> uint8_t {
    if (bits == 0) return 0;
    const uint32_t v = (pixel & mask) >> shift;
    if (bits >= 8) return static_cast<uint8_t>((v >> (bits - 8)) & 0xFF);
    const uint32_t max = (1u << bits) - 1;
    return static_cast<uint8_t>(((v & max) * 255 + max / 2) / max);
  }
};

class BMPDecoder final : public Decoder {
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  uint16_t bit_count_ = 0;
  uint32_t compression_ = 0;
  uint32_t data_offset_ = 0;
  bool top_down_ = false;
  BMPChannel red_, green_, blue_, alpha_;
  std::vector<uint32_t> color_table_;
  bool initialized_ = false;

  // Destination of the n-th row stored in the file: rows run bottom-up unless
  // biHeight is negative.
  auto dst_row(Picture& pic, uint32_t file_row) const -> uint8_t* {
    const uint32_t y = top_down_ ? file_row : height_ - 1 - file_row;
    return pic.planes.data[0] + static_cast<size_t>(y) * pic.planes.linesize[0];
  }

  void put_index(uint8_t* dst, uint32_t index) const {
    const uint32_t color = index < color_table_.size() ? color_table_[index] : 0;
    dst[0] = (color >> 16) & 0xFF;
    dst[1] = (color >> 8) & 0xFF;
    dst[2] = color & 0xFF;
    dst[3] = 255;
  }

  auto decode_uncompressed(const uint8_t* data, size_t data_size, Picture& pic) -> bool {
    if (data_offset_ >= data_size) {
      return false;
    }

    const uint8_t* pixel_data = data + data_offset_;
    const size_t remaining = data_size - data_offset_;

    // Rows are padded to a multiple of 4 bytes.
    const uint64_t row_size = (static_cast<uint64_t>(width_) * bit_count_ + 31) / 32 * 4;
    if (remaining / row_size < height_) {
      return false;
    }

    bool any_alpha = false;
    for (uint32_t row = 0; row < height_; row++) {
      uint8_t* dst = dst_row(pic, row);
      const uint8_t* src = pixel_data + row * row_size;

      switch (bit_count_) {
        case 32:
        case 16: {
          for (uint32_t x = 0; x < width_; x++) {
            const uint32_t pixel = bit_count_ == 32 ? load_u32_le(src + x * 4) : load_u16_le(src + x * 2);
            dst[x * 4 + 0] = red_.get(pixel);
            dst[x * 4 + 1] = green_.get(pixel);
            dst[x * 4 + 2] = blue_.get(pixel);
            const uint8_t a = alpha_.bits ? alpha_.get(pixel) : 255;
            any_alpha |= a != 0;
            dst[x * 4 + 3] = a;
          }
          break;
        }
        case 24: {
          for (uint32_t x = 0; x < width_; x++) {
            dst[x * 4 + 0] = src[x * 3 + 2];
            dst[x * 4 + 1] = src[x * 3 + 1];
            dst[x * 4 + 2] = src[x * 3 + 0];
            dst[x * 4 + 3] = 255;
          }
          break;
        }
        case 8: {
          for (uint32_t x = 0; x < width_; x++) {
            put_index(dst + x * 4, src[x]);
          }
          break;
        }
        case 4: {
          for (uint32_t x = 0; x < width_; x++) {
            put_index(dst + x * 4, (x % 2 == 0) ? (src[x / 2] >> 4) : (src[x / 2] & 0x0F));
          }
          break;
        }
        case 1: {
          for (uint32_t x = 0; x < width_; x++) {
            put_index(dst + x * 4, (src[x / 8] >> (7 - (x % 8))) & 1);
          }
          break;
        }
        default: return false;
      }
    }

    // Many writers leave the fourth byte of 32-bit pixels at zero. An image
    // transparent everywhere was meant to be opaque; browsers read it so too.
    if (alpha_.bits && !any_alpha) {
      for (uint32_t y = 0; y < height_; y++) {
        uint8_t* dst = pic.planes.data[0] + static_cast<size_t>(y) * pic.planes.linesize[0];
        for (uint32_t x = 0; x < width_; x++) dst[x * 4 + 3] = 255;
      }
    }

    return true;
  }

  auto decode_rle(const uint8_t* data, size_t data_size, Picture& pic) -> bool {
    if (data_offset_ >= data_size) {
      return false;
    }

    const uint8_t* src = data + data_offset_;
    const size_t size = data_size - data_offset_;
    const bool rle4 = compression_ == BMP_BI_RLE4;

    // Pixels the stream skips stay transparent.
    for (uint32_t y = 0; y < height_; y++) {
      memset(pic.planes.data[0] + static_cast<size_t>(y) * pic.planes.linesize[0], 0, static_cast<size_t>(width_) * 4);
    }

    uint32_t x = 0, row = 0; // row counts in file order
    const auto put = [&](uint32_t index) {
      if (x < width_ && row < height_) put_index(dst_row(pic, row) + x * 4, index);
      x++;
    };

    size_t offset = 0;
    while (offset + 1 < size && row < height_) {
      const uint8_t count = src[offset++];
      const uint8_t value = src[offset++];

      if (count > 0) {
        // Encoded run: count pixels of one index (RLE4 alternates two).
        for (uint32_t i = 0; i < count; i++) {
          put(rle4 ? ((i % 2 == 0) ? (value >> 4) : (value & 0x0F)) : value);
        }
      } else if (value == 0) { // end of line
        x = 0;
        row++;
      } else if (value == 1) { // end of bitmap
        break;
      } else if (value == 2) { // delta
        if (offset + 1 >= size) break;
        x += src[offset++];
        row += src[offset++];
      } else { // absolute run of `value` pixels, padded to 16 bits
        const uint32_t bytes = rle4 ? (value + 1u) / 2 : value;
        if (offset + bytes > size) break;
        for (uint32_t i = 0; i < value; i++) {
          put(rle4 ? ((i % 2 == 0) ? (src[offset + i / 2] >> 4) : (src[offset + i / 2] & 0x0F)) : src[offset + i]);
        }
        offset += bytes + (bytes & 1);
      }
    }

    return true;
  }

public:
  BMPDecoder() = default;
  ~BMPDecoder() override = default;

  auto configure(const DecoderOptions& options) -> OMError override {
    if (options.format.codec_id != OM_CODEC_BMP) {
      return OM_CODEC_INVALID_PARAMS;
    }
    width_ = options.format.video.width;
    height_ = options.format.video.height;
    initialized_ = true;
    return OM_SUCCESS;
  }

  auto getInfo() -> std::optional<DecodingInfo> override {
    if (!initialized_) return std::nullopt;

    DecodingInfo info;
    info.media_type = OM_MEDIA_IMAGE;
    info.video_format = {OM_FORMAT_R8G8B8A8, width_, height_};
    return info;
  }

  void flush() override {
    color_table_.clear();
  }

  // Always produces R8G8B8A8, top row first, straight alpha.
  auto decode(const Packet& packet) -> Result<std::vector<Frame>, OMError> override {
    std::vector<Frame> frames;

    const uint8_t* bytes = packet.bytes.data();
    const size_t size = packet.bytes.size();
    if (size < 54) {
      return Err(OM_CODEC_DECODE_FAILED);
    }

    data_offset_ = load_u32_le(bytes + 10);
    const uint32_t dib_size = load_u32_le(bytes + 14);
    if (dib_size < 40 || dib_size > size - 14) {
      return Err(OM_CODEC_DECODE_FAILED);
    }

    const int64_t width_signed = static_cast<int32_t>(load_u32_le(bytes + 18));
    const int64_t height_signed = static_cast<int32_t>(load_u32_le(bytes + 22));
    bit_count_ = load_u16_le(bytes + 28);
    compression_ = load_u32_le(bytes + 30);

    if (width_signed <= 0 || height_signed == 0) {
      return Err(OM_CODEC_DECODE_FAILED);
    }
    width_ = static_cast<uint32_t>(width_signed);
    height_ = static_cast<uint32_t>(height_signed < 0 ? -height_signed : height_signed);
    top_down_ = height_signed < 0;
    if (static_cast<uint64_t>(width_) * height_ > BMP_MAX_PIXELS) {
      return Err(OM_CODEC_DECODE_FAILED);
    }

    // Bitfield masks sit inside V2+ headers, or right after a 40-byte one.
    uint32_t palette_start = 14 + dib_size;
    red_ = green_ = blue_ = alpha_ = {};
    switch (compression_) {
      case BMP_BI_RGB:
        if (bit_count_ == 16) {
          red_ = BMPChannel::fromMask(0x7C00);
          green_ = BMPChannel::fromMask(0x03E0);
          blue_ = BMPChannel::fromMask(0x001F);
        } else if (bit_count_ == 32) {
          red_ = BMPChannel::fromMask(0x00FF0000);
          green_ = BMPChannel::fromMask(0x0000FF00);
          blue_ = BMPChannel::fromMask(0x000000FF);
          alpha_ = BMPChannel::fromMask(0xFF000000);
        } else if (bit_count_ != 1 && bit_count_ != 4 && bit_count_ != 8 && bit_count_ != 24) {
          return Err(OM_CODEC_NOT_SUPPORTED);
        }
        break;
      case BMP_BI_BITFIELDS:
      case BMP_BI_ALPHABITFIELDS: {
        if (bit_count_ != 16 && bit_count_ != 32) {
          return Err(OM_CODEC_NOT_SUPPORTED);
        }
        constexpr uint32_t at = 14 + 40;
        const uint32_t count = compression_ == BMP_BI_ALPHABITFIELDS || dib_size >= 56 ? 4 : 3;
        if (dib_size == 40) palette_start += count * 4;
        if (static_cast<size_t>(at) + count * 4 > size) {
          return Err(OM_CODEC_DECODE_FAILED);
        }
        red_ = BMPChannel::fromMask(load_u32_le(bytes + at));
        green_ = BMPChannel::fromMask(load_u32_le(bytes + at + 4));
        blue_ = BMPChannel::fromMask(load_u32_le(bytes + at + 8));
        if (count == 4) alpha_ = BMPChannel::fromMask(load_u32_le(bytes + at + 12));
        break;
      }
      case BMP_BI_RLE8:
        if (bit_count_ != 8) return Err(OM_CODEC_DECODE_FAILED);
        break;
      case BMP_BI_RLE4:
        if (bit_count_ != 4) return Err(OM_CODEC_DECODE_FAILED);
        break;
      default:
        return Err(OM_CODEC_NOT_SUPPORTED); // BI_JPEG, BI_PNG, CMYK variants
    }

    color_table_.clear();
    if (bit_count_ <= 8) {
      const uint32_t colors_used = load_u32_le(bytes + 46);
      uint32_t num_colors = 1u << bit_count_;
      if (colors_used != 0 && colors_used < num_colors) num_colors = colors_used;
      for (uint32_t i = 0; i < num_colors && static_cast<size_t>(palette_start) + i * 4 + 4 <= size; i++) {
        color_table_.push_back(load_u32_le(bytes + palette_start + i * 4));
      }
    }

    Picture pic(OM_FORMAT_R8G8B8A8, width_, height_);

    bool success = false;
    if (compression_ == BMP_BI_RLE8 || compression_ == BMP_BI_RLE4) {
      success = decode_rle(bytes, size, pic);
    } else {
      success = decode_uncompressed(bytes, size, pic);
    }

    if (!success) {
      return Err(OM_CODEC_DECODE_FAILED);
    }

    Frame frame;
    frame.pts = packet.pts;
    frame.dts = packet.dts;
    frame.data = std::move(pic);
    frames.push_back(std::move(frame));

    return Ok(std::move(frames));
  }
};

const CodecDescriptor CODEC_BMP = {
    .codec_id = OM_CODEC_BMP,
    .type = OM_MEDIA_IMAGE,
    .name = "bmp",
    .long_name = "BMP image decoder",
    .vendor = "OpenMedia",
    .flags = NONE,
    .options = {IMAGE_ENC_CHANNELS, IMAGE_DPI},
    .decoder_factory = [] { return std::make_unique<BMPDecoder>(); },
    .encoder_factory = [] { return createBMPEncoder(); },
};

} // namespace openmedia
