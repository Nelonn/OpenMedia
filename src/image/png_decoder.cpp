#include <png.h>
#include <algorithm>
#include <cstring>
#include <codecs.hpp>
#include <image/png_common.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/video.hpp>
#include <vector>
#include <util/io_util.hpp>

namespace openmedia {

static void png_warning_handler(png_structp png, png_const_charp message) {}

struct PNGReadStruct {
  const uint8_t* data = nullptr;
  size_t size = 0;
  size_t offset = 0;
};

class PNGDecoder final : public Decoder {
  png_structp png_ptr_ = nullptr;
  png_infop info_ptr_ = nullptr;
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  png_byte bit_depth_ = 0;
  png_byte color_type_ = 0;
  bool initialized_ = false;

  static void png_read_callback(png_structp png_ptr, png_bytep data, png_size_t length) {
    auto* read_struct = static_cast<PNGReadStruct*>(png_get_io_ptr(png_ptr));
    if (read_struct->offset + length > read_struct->size) {
      png_error(png_ptr, "Read error");
    }
    memcpy(data, read_struct->data + read_struct->offset, length);
    read_struct->offset += length;
  }

  // The decoded layout after the transforms set up in decode(): gray stays one channel, anything
  // else becomes RGBA; 16-bit samples stay 16-bit (native byte order), the rest is 8-bit.
  static auto get_pixel_format(png_byte bit_depth, bool gray) -> OMPixelFormat {
    if (bit_depth == 16) return gray ? OM_FORMAT_GRAY16 : OM_FORMAT_RGBA64;
    return gray ? OM_FORMAT_GRAY8 : OM_FORMAT_R8G8B8A8;
  }

public:
  PNGDecoder() {
    png_ptr_ = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, png_warning_handler);
    if (png_ptr_) {
      info_ptr_ = png_create_info_struct(png_ptr_);
    }
  }

  ~PNGDecoder() override {
    if (info_ptr_) {
      png_free_data(png_ptr_, info_ptr_, PNG_FREE_ALL, -1);
      png_destroy_info_struct(png_ptr_, &info_ptr_);
    }
    if (png_ptr_) {
      png_destroy_read_struct(&png_ptr_, nullptr, nullptr);
    }
  }

  auto configure(const DecoderOptions& options) -> OMError override {
    if (options.format.codec_id != OM_CODEC_PNG) {
      return OM_CODEC_INVALID_PARAMS;
    }
    initialized_ = true;
    width_ = options.format.video.width;
    height_ = options.format.video.height;
    return OM_SUCCESS;
  }

  auto getInfo() -> std::optional<DecodingInfo> override {
    if (!initialized_) return std::nullopt;

    DecodingInfo info = {};
    info.media_type = OM_MEDIA_IMAGE;
    info.video_format = {OM_FORMAT_R8G8B8A8, width_, height_};
    return info;
  }

  auto decode(const Packet& packet) -> Result<std::vector<Frame>, OMError> override {
    std::vector<Frame> frames;

    if (!png_ptr_ || !info_ptr_) {
      return Err(OM_CODEC_DECODE_FAILED);
    }

    PNGReadStruct read_struct;
    read_struct.data = packet.bytes.data();
    read_struct.size = packet.bytes.size();
    read_struct.offset = 0;

    if (setjmp(png_jmpbuf(png_ptr_))) {
      return Err(OM_CODEC_DECODE_FAILED);
    }

    png_set_read_fn(png_ptr_, &read_struct, png_read_callback);
    png_read_info(png_ptr_, info_ptr_);

    width_ = png_get_image_width(png_ptr_, info_ptr_);
    height_ = png_get_image_height(png_ptr_, info_ptr_);
    bit_depth_ = png_get_bit_depth(png_ptr_, info_ptr_);
    color_type_ = png_get_color_type(png_ptr_, info_ptr_);

    // Transformations to standardize output. 16-bit samples are kept as they are: heightmaps,
    // masks and linear data lose their precision when squeezed into 8 bits. A consumer that only
    // wants 8 bits reduces them itself.
    if (color_type_ == PNG_COLOR_TYPE_PALETTE) {
      png_set_palette_to_rgb(png_ptr_);
    }
    if (color_type_ == PNG_COLOR_TYPE_GRAY && bit_depth_ < 8) {
      png_set_expand_gray_1_2_4_to_8(png_ptr_);
    }
    const bool has_trns = png_get_valid(png_ptr_, info_ptr_, PNG_INFO_tRNS) != 0;
    if (has_trns) {
      png_set_tRNS_to_alpha(png_ptr_);
    }
    const bool is_16 = bit_depth_ == 16;
    const bool has_alpha = (color_type_ & PNG_COLOR_MASK_ALPHA) != 0 || has_trns;
    bool gray = (color_type_ & PNG_COLOR_MASK_COLOR) == 0;
    if (gray && has_alpha) {
      // There is no gray+alpha pixel format: such images go out as RGBA.
      png_set_gray_to_rgb(png_ptr_);
      gray = false;
    }
    if (!gray && !has_alpha) {
      png_set_add_alpha(png_ptr_, is_16 ? 0xFFFF : 0xFF, PNG_FILLER_AFTER);
    }
    if (is_16) {
      // PNG stores samples big-endian; pictures carry them in native order.
      const uint16_t probe = 1;
      if (*reinterpret_cast<const uint8_t*>(&probe) == 1) png_set_swap(png_ptr_);
    }
    bit_depth_ = is_16 ? 16 : 8;
    color_type_ = gray ? PNG_COLOR_TYPE_GRAY : PNG_COLOR_TYPE_RGBA;

    // png_read_image walks the Adam7 passes itself, but only once the
    // transform is registered; without this it warns and falls back.
    if (png_get_interlace_type(png_ptr_, info_ptr_) != PNG_INTERLACE_NONE) {
      png_set_interlace_handling(png_ptr_);
    }

    png_read_update_info(png_ptr_, info_ptr_);

    OMPixelFormat format = get_pixel_format(bit_depth_, color_type_ == PNG_COLOR_TYPE_GRAY);
    Picture pic(format, width_, height_);

    std::vector<png_bytep> row_pointers(height_);
    for (uint32_t y = 0; y < height_; y++) {
      row_pointers[y] = pic.planes.data[0] + y * pic.planes.linesize[0];
    }

    png_read_image(png_ptr_, row_pointers.data());
    png_read_end(png_ptr_, nullptr);

    Frame frame;
    frame.pts = packet.pts;
    frame.dts = packet.dts;
    frame.data = std::move(pic);
    frames.push_back(std::move(frame));

    return Ok(std::move(frames));
  }

  void flush() override {
    if (png_ptr_) {
      if (info_ptr_) {
        png_free_data(png_ptr_, info_ptr_, PNG_FREE_ALL, -1);
        png_destroy_info_struct(png_ptr_, &info_ptr_);
      }
      png_destroy_read_struct(&png_ptr_, nullptr, nullptr);
    }

    png_ptr_ = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, png_warning_handler);
    if (png_ptr_) {
      info_ptr_ = png_create_info_struct(png_ptr_);
    }
  }
};

const CodecDescriptor CODEC_PNG = {
    .codec_id = static_cast<OMCodecId>(OM_CODEC_PNG),
    .type = OM_MEDIA_IMAGE,
    .name = "png",
    .long_name = "PNG",
    .vendor = "libpng",
    .flags = NONE,
    .caps = CodecCaps {
        .video = VideoCodecCaps {
            .pix_fmts = {OM_FORMAT_R8G8B8A8, OM_FORMAT_B8G8R8A8, OM_FORMAT_RGBA64,
                         OM_FORMAT_GRAY8, OM_FORMAT_GRAY16},
        },
    },
    .options = {
        PNG_ENC_COMPRESSION_LEVEL,
        PNG_ENC_COMPRESSION_STRATEGY,
        PNG_ENC_COMPRESSION_MEM_LEVEL,
        PNG_ENC_COMPRESSION_WINDOW_BITS,
        PNG_ENC_FILTERS,
        PNG_ENC_INTERLACE,
        PNG_ENC_STRIP_ALPHA,
        PNG_ENC_COLOR_CHUNKS,
    },
    .decoder_factory = [] { return std::make_unique<PNGDecoder>(); },
    .encoder_factory = [] { return createPNGEncoder(); },
};

} // namespace openmedia
