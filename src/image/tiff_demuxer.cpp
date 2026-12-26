#include <util/demuxer_base.hpp>
#include <util/io_util.hpp>
#include <openmedia/format_api.hpp>
#include <openmedia/packet.hpp>
#include <openmedia/track.hpp>
#include <tiffio.h>
#include <cstdarg>
#include <cstdio>
#include <openmedia/log.hpp>
#include <openmedia/metadata_keys.hpp>
#include <util/still_image_muxer.hpp>

namespace openmedia {

class TIFFDemuxer final : public BaseDemuxer {
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  uint16_t bits_per_sample_ = 0;
  uint16_t samples_per_pixel_ = 0;
  uint16_t photometric_ = 0;
  uint16_t planar_config_ = 0;
  uint16_t extra_samples_ = 0;
  bool packet_read_ = false;

  // TIFF memory read callbacks
  static tmsize_t tiff_read(thandle_t client_data, void* buf, tmsize_t size) {
    auto* input = static_cast<InputStream*>(client_data);
    if (!input || !input->isValid()) {
      return -1;
    }
    size_t bytes_read = input->read(std::span(static_cast<uint8_t*>(buf), static_cast<size_t>(size)));
    return static_cast<tmsize_t>(bytes_read);
  }

  static tmsize_t tiff_write(thandle_t /*client_data*/, void* /*buf*/, tmsize_t /*size*/) {
    return -1; // Read-only
  }

  static toff_t tiff_seek(thandle_t client_data, toff_t offset, int whence) {
    auto* input = static_cast<InputStream*>(client_data);
    if (!input || !input->isValid()) {
      return -1;
    }

    int64_t new_pos;
    switch (whence) {
      case SEEK_SET: new_pos = offset; break;
      case SEEK_CUR: new_pos = input->tell() + offset; break;
      case SEEK_END: new_pos = input->size() + offset; break;
      default: return -1;
    }

    if (new_pos < 0 || new_pos > input->size()) {
      return -1;
    }

    input->seek(new_pos, Whence::BEG);
    return static_cast<toff_t>(new_pos);
  }

  static int tiff_close(thandle_t /*client_data*/) {
    return 0; // Don't close - input is managed elsewhere
  }

  static toff_t tiff_size(thandle_t client_data) {
    auto* input = static_cast<InputStream*>(client_data);
    if (!input || !input->isValid()) {
      return 0;
    }
    return static_cast<toff_t>(input->size());
  }

  static int tiff_map_file(thandle_t /*client_data*/, void** /*base*/, toff_t* /*size*/) {
    return 0; // No memory mapping
  }

  static void tiff_unmap_file(thandle_t /*client_data*/, void* /*base*/, toff_t /*size*/) {
    // Nothing to do
  }

  // libtiff prints to stderr by default; route it to the log instead.
  static int tiff_message(TIFF* /*tiff*/, void* user_data, const char* module, const char* fmt, va_list ap) {
    char message[512];
    std::vsnprintf(message, sizeof(message), fmt, ap);
    log(OM_CATEGORY_DEMUXER, user_data ? OM_LEVEL_WARNING : OM_LEVEL_DEBUG, "libtiff {}: {}", module ? module : "", message);
    return 1;
  }

  auto tiff_open() -> TIFF* {
#if TIFFLIB_VERSION >= 20221213 // 4.5.0: per-handle handlers
    TIFFOpenOptions* opts = TIFFOpenOptionsAlloc();
    if (!opts) return nullptr;
    static int error_tag;
    TIFFOpenOptionsSetErrorHandlerExtR(opts, tiff_message, &error_tag);
    TIFFOpenOptionsSetWarningHandlerExtR(opts, tiff_message, nullptr);
    TIFF* tiff = TIFFClientOpenExt("memory", "r", reinterpret_cast<thandle_t>(input_.get()), tiff_read, tiff_write,
                                   tiff_seek, tiff_close, tiff_size, tiff_map_file, tiff_unmap_file, opts);
    TIFFOpenOptionsFree(opts);
    return tiff;
#else
    return TIFFClientOpen("memory", "r", reinterpret_cast<thandle_t>(input_.get()), tiff_read, tiff_write, tiff_seek,
                          tiff_close, tiff_size, tiff_map_file, tiff_unmap_file);
#endif
  }

public:
  auto open(std::unique_ptr<InputStream> input) -> OMError override {
    input_ = std::move(input);
    if (!input_ || !input_->isValid()) {
      return OM_IO_INVALID_STREAM;
    }

    uint8_t header[8];
    if (input_->read(header) < 8) {
      return OM_IO_NOT_ENOUGH_DATA;
    }

    bool is_tiff = false;
    if (header[0] == 'I' && header[1] == 'I' && header[2] == 0x2A && header[3] == 0x00) {
      is_tiff = true; // Little-endian TIFF
    } else if (header[0] == 'M' && header[1] == 'M' && header[2] == 0x00 && header[3] == 0x2A) {
      is_tiff = true; // Big-endian TIFF
    } else if (header[0] == 0x43 && header[1] == 0x52 && header[2] == 0x41 && header[3] == 0x57) {
      is_tiff = true; // BigTIFF little-endian
    } else if (header[0] == 0x57 && header[1] == 0x41 && header[2] == 0x52 && header[3] == 0x43) {
      is_tiff = true; // BigTIFF big-endian
    }

    if (!is_tiff) {
      return OM_FORMAT_PARSE_FAILED;
    }

    const bool big_endian = header[0] == 'M';
    input_->seek(0, Whence::BEG);
    TIFF* tiff = tiff_open();

    if (!tiff) {
      return OM_FORMAT_PARSE_FAILED;
    }

    TIFFGetField(tiff, TIFFTAG_IMAGEWIDTH, &width_);
    TIFFGetField(tiff, TIFFTAG_IMAGELENGTH, &height_);
    TIFFGetFieldDefaulted(tiff, TIFFTAG_BITSPERSAMPLE, &bits_per_sample_);
    TIFFGetFieldDefaulted(tiff, TIFFTAG_SAMPLESPERPIXEL, &samples_per_pixel_);
    TIFFGetField(tiff, TIFFTAG_PHOTOMETRIC, &photometric_);
    TIFFGetFieldDefaulted(tiff, TIFFTAG_PLANARCONFIG, &planar_config_);
    uint16_t* extra_types = nullptr; // libtiff writes this pointer, so it must not be null
    TIFFGetField(tiff, TIFFTAG_EXTRASAMPLES, &extra_samples_, &extra_types);
    const bool associated = extra_samples_ >= 1 && extra_types != nullptr && extra_types[0] == EXTRASAMPLE_ASSOCALPHA;
    uint16_t sample_format = SAMPLEFORMAT_UINT;
    TIFFGetFieldDefaulted(tiff, TIFFTAG_SAMPLEFORMAT, &sample_format);
    uint16_t compression = COMPRESSION_NONE;
    TIFFGetFieldDefaulted(tiff, TIFFTAG_COMPRESSION, &compression);
    const char* description = nullptr;
    TIFFGetField(tiff, TIFFTAG_IMAGEDESCRIPTION, &description);
    const char* software = nullptr;
    TIFFGetField(tiff, TIFFTAG_SOFTWARE, &software);
    float x_resolution = 0.0f;
    uint16_t resolution_unit = RESUNIT_INCH;
    const bool has_resolution = TIFFGetField(tiff, TIFFTAG_XRESOLUTION, &x_resolution) != 0;
    TIFFGetFieldDefaulted(tiff, TIFFTAG_RESOLUTIONUNIT, &resolution_unit);
    // The strings belong to the handle: copied before it closes.
    Dictionary metadata;
    if (description != nullptr && *description != '\0') metadata.setString(DESCRIPTION, std::string_view(description));
    if (software != nullptr && *software != '\0') metadata.setString(ENCODER, std::string_view(software));

    TIFFClose(tiff);

    if (width_ == 0 || height_ == 0) {
      return OM_FORMAT_PARSE_FAILED;
    }

    const bool floats = sample_format == SAMPLEFORMAT_IEEEFP;
    metadata.setInt32(IMAGE_BIT_DEPTH, bits_per_sample_);
    metadata.setInt32(IMAGE_CHANNELS, samples_per_pixel_);
    metadata.setBool(IMAGE_FLOAT, floats);
    metadata.setBool(IMAGE_BIG_ENDIAN, big_endian);
    if (associated) metadata.setBool(IMAGE_PREMULTIPLIED_ALPHA, true);
    const char* scheme = nullptr;
    switch (compression) {
      case COMPRESSION_NONE: scheme = "none"; break;
      case COMPRESSION_LZW: scheme = "lzw"; break;
      case COMPRESSION_PACKBITS: scheme = "packbits"; break;
      case COMPRESSION_ADOBE_DEFLATE:
      case COMPRESSION_DEFLATE: scheme = "deflate"; break;
      case COMPRESSION_JPEG:
      case COMPRESSION_OJPEG: scheme = "jpeg"; break;
      case COMPRESSION_CCITTRLE:
      case COMPRESSION_CCITTFAX3:
      case COMPRESSION_CCITTFAX4: scheme = "ccitt"; break;
      default: break;
    }
    if (scheme != nullptr) metadata.setString(IMAGE_COMPRESSION, std::string_view(scheme));
    if (has_resolution && x_resolution > 0.0f && resolution_unit != RESUNIT_NONE) {
      metadata.setFloat(IMAGE_DPI, resolution_unit == RESUNIT_CENTIMETER ? x_resolution * 2.54f : x_resolution);
    }

    Track track;
    track.index = 0;
    track.format.type = OM_MEDIA_IMAGE;
    track.format.codec_id = OM_CODEC_TIFF;
    track.time_base = {1, 1};
    track.duration = 1;
    track.metadata = std::move(metadata);

    track.format.video.width = width_;
    track.format.video.height = height_;
    // The depth the decoder hands out by default (codec_extra.hpp, IMAGE_DEC_PIXEL_FORMAT).
    if (photometric_ == PHOTOMETRIC_PALETTE || (!floats && bits_per_sample_ <= 8)) {
      track.format.video.format = OM_FORMAT_R8G8B8A8;
    } else if (floats) {
      track.format.video.format = bits_per_sample_ == 16 ? OM_FORMAT_RGBA_F16 : OM_FORMAT_RGBA_F32;
    } else {
      track.format.video.format = bits_per_sample_ <= 16 ? OM_FORMAT_RGBA64 : OM_FORMAT_RGBA_F32;
    }
    if (floats) track.format.video.transfer_char = OM_TRANSFER_LINEAR;

    tracks_.push_back(track);

    return OM_SUCCESS;
  }

  auto readPacket() -> Result<Packet, OMError> override {
    if (packet_read_) {
      return Err(OM_FORMAT_END_OF_FILE);
    }
    packet_read_ = true;

    Packet pkt;
    size_t size = static_cast<size_t>(input_->size());
    pkt.allocate(size);
    pkt.stream_index = 0;
    pkt.pos = 0;
    pkt.pts = 0;
    pkt.dts = 0;
    pkt.is_keyframe = true;

    input_->seek(0, Whence::BEG);
    size_t bytes_read = input_->read(pkt.bytes);
    pkt.bytes = pkt.bytes.subspan(0, bytes_read);

    return Ok(std::move(pkt));
  }

  auto seek(int32_t stream_idx, int64_t timestamp, SeekMode mode) -> OMError override {
    return OM_SUCCESS; // Single image, no seeking needed
  }
};

const FormatDescriptor FORMAT_TIFF = {
    .container_id = OM_CONTAINER_TIFF,
    .name = "tiff",
    .long_name = "TIFF (Tagged Image File Format)",
    .demuxer_factory = [] { return std::make_unique<TIFFDemuxer>(); },
    .muxer_factory = [] { return std::make_unique<StillImageMuxer>(OM_CODEC_TIFF); },
    .extensions = "tif,tiff",
};

} // namespace openmedia
