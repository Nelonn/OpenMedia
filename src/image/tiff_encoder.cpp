// TIFF writing through libtiff, into memory: strips of 8- or 16-bit integers or 16/32-bit floats,
// grey, grey + alpha, RGB or RGBA (alpha unassociated), uncompressed, LZW, Deflate or PackBits,
// with the horizontal or floating-point predictor, in either byte order.

#include <tiffio.h>
#include <algorithm>
#include <codecs.hpp>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <image/image_samples.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/log.hpp>
#include <openmedia/metadata_keys.hpp>
#include <openmedia/video.hpp>
#include <vector>

namespace openmedia {

namespace {

// A growing byte buffer libtiff writes into (and reads back from when it rewrites a directory).
struct MemoryFile {
  std::vector<uint8_t> bytes;
  size_t offset = 0;
};

tmsize_t memRead(thandle_t handle, void* buf, tmsize_t size) {
  auto* m = static_cast<MemoryFile*>(handle);
  if (size < 0 || m->offset >= m->bytes.size()) return 0;
  const size_t n = std::min(static_cast<size_t>(size), m->bytes.size() - m->offset);
  std::memcpy(buf, m->bytes.data() + m->offset, n);
  m->offset += n;
  return static_cast<tmsize_t>(n);
}

tmsize_t memWrite(thandle_t handle, void* buf, tmsize_t size) {
  auto* m = static_cast<MemoryFile*>(handle);
  if (size < 0) return -1;
  const size_t n = static_cast<size_t>(size);
  if (m->offset + n > m->bytes.size()) m->bytes.resize(m->offset + n);
  std::memcpy(m->bytes.data() + m->offset, buf, n);
  m->offset += n;
  return size;
}

toff_t memSeek(thandle_t handle, toff_t offset, int whence) {
  auto* m = static_cast<MemoryFile*>(handle);
  uint64_t pos;
  switch (whence) {
    case SEEK_SET: pos = offset; break;
    case SEEK_CUR: pos = m->offset + offset; break;
    case SEEK_END: pos = m->bytes.size() + offset; break;
    default: return static_cast<toff_t>(-1);
  }
  if (pos > (uint64_t {1} << 32) * 4) return static_cast<toff_t>(-1);
  m->offset = static_cast<size_t>(pos); // past the end: the next write fills the gap with zeros
  return pos;
}

int memClose(thandle_t) { return 0; }

toff_t memSize(thandle_t handle) { return static_cast<MemoryFile*>(handle)->bytes.size(); }

int memMap(thandle_t, void**, toff_t*) { return 0; }

void memUnmap(thandle_t, void*, toff_t) {}

int tiffMessage(TIFF*, void* user_data, const char* module, const char* fmt, va_list ap) {
  char message[512];
  std::vsnprintf(message, sizeof(message), fmt, ap);
  log(OM_CATEGORY_ENCODER, user_data != nullptr ? OM_LEVEL_WARNING : OM_LEVEL_DEBUG, "libtiff {}: {}",
      module ? module : "", message);
  return 1;
}

auto openForWrite(MemoryFile* file, bool big_endian) -> TIFF* {
  const char* mode = big_endian ? "wb" : "wl";
#if TIFFLIB_VERSION >= 20221213 // 4.5.0: per-handle handlers
  TIFFOpenOptions* opts = TIFFOpenOptionsAlloc();
  if (!opts) return nullptr;
  static int error_tag;
  TIFFOpenOptionsSetErrorHandlerExtR(opts, tiffMessage, &error_tag);
  TIFFOpenOptionsSetWarningHandlerExtR(opts, tiffMessage, nullptr);
  TIFF* tiff = TIFFClientOpenExt("memory", mode, reinterpret_cast<thandle_t>(file), memRead, memWrite, memSeek,
                                 memClose, memSize, memMap, memUnmap, opts);
  TIFFOpenOptionsFree(opts);
  return tiff;
#else
  return TIFFClientOpen("memory", mode, reinterpret_cast<thandle_t>(file), memRead, memWrite, memSeek, memClose,
                        memSize, memMap, memUnmap);
#endif
}

struct TIFFCloser {
  TIFF* tiff = nullptr;
  ~TIFFCloser() {
    if (tiff) TIFFClose(tiff);
  }
};

auto is8Bit(OMPixelFormat format) -> bool {
  return format == OM_FORMAT_R8G8B8A8 || format == OM_FORMAT_B8G8R8A8 || format == OM_FORMAT_GRAY8;
}

} // namespace

class TIFFEncoder final : public Encoder {
  image::EncodeSettings settings_;
  std::optional<uint16_t> compression_;
  bool predictor_ = true;
  uint32_t rows_per_strip_ = 0;
  std::string description_;
  std::string software_;
  float dpi_ = 0.0f;
  bool initialized_ = false;

public:
  auto configure(const EncoderOptions& options) -> OMError override {
    initialized_ = false;
    if (options.format.codec_id != OM_CODEC_TIFF) return OM_CODEC_INVALID_PARAMS;
    if (options.video_format.format != OM_FORMAT_UNKNOWN && !image::canLoad(options.video_format.format)) {
      return OM_CODEC_NOT_SUPPORTED;
    }
    const Dictionary& extra = options.extra;
    settings_ = image::readEncodeSettings(extra);
    if (settings_.channels < 0 || settings_.channels > 4) return OM_CODEC_INVALID_PARAMS;
    if (settings_.bit_depth != 0 && settings_.bit_depth != 8 && settings_.bit_depth != 16 && settings_.bit_depth != 32) {
      return OM_CODEC_INVALID_PARAMS;
    }
    if (settings_.floating_point && settings_.bit_depth == 8) return OM_CODEC_INVALID_PARAMS;
    compression_.reset();
    if (extra.contains(TIFF_ENC_COMPRESSION)) {
      const int c = extra.getInt32(TIFF_ENC_COMPRESSION);
      if (c != COMPRESSION_NONE && c != COMPRESSION_LZW && c != COMPRESSION_ADOBE_DEFLATE && c != COMPRESSION_PACKBITS) {
        return OM_CODEC_INVALID_PARAMS;
      }
      compression_ = static_cast<uint16_t>(c);
    }
    const uint16_t scheme = compression_.value_or(settings_.compress ? COMPRESSION_LZW : COMPRESSION_NONE);
    if (!TIFFIsCODECConfigured(scheme)) return OM_CODEC_NOT_SUPPORTED;
    predictor_ = extra.getBool(TIFF_ENC_PREDICTOR, true);
    const int rows = extra.getInt32(TIFF_ENC_ROWS_PER_STRIP, 0);
    if (rows < 0) return OM_CODEC_INVALID_PARAMS;
    rows_per_strip_ = static_cast<uint32_t>(rows);
    description_ = image::stringOf(extra, DESCRIPTION);
    software_ = image::stringOf(extra, ENCODER);
    dpi_ = extra.getFloat(IMAGE_DPI, 0.0f);
    initialized_ = true;
    return OM_SUCCESS;
  }

  auto getInfo() -> EncodingInfo override { return {}; }

  auto encode(const Frame& frame) -> Result<std::vector<Packet>, OMError> override {
    if (!initialized_) return Err(OM_COMMON_NOT_INITIALIZED);
    std::vector<Packet> packets;
    if (!std::holds_alternative<Picture>(frame.data)) return Ok(std::move(packets));
    const auto& pic = std::get<Picture>(frame.data);
    if (pic.width == 0 || pic.height == 0) return Ok(std::move(packets));
    if (!image::canLoad(pic.format)) return Err(OM_CODEC_NOT_SUPPORTED);
    if (pic.planes.data[0] == nullptr) return Err(OM_CODEC_INVALID_PARAMS);

    const int channels = image::resolveChannels(settings_.channels, pic, {1, 2, 3, 4});
    const bool floats = settings_.floating_point || settings_.bit_depth == 32;
    const int bits = settings_.bit_depth != 0 ? settings_.bit_depth : floats ? 32 : is8Bit(pic.format) ? 8 : 16;
    const int bytes_per_sample = bits / 8;
    const uint16_t scheme = compression_.value_or(settings_.compress ? COMPRESSION_LZW : COMPRESSION_NONE);
    const bool big_endian = settings_.big_endian.value_or(false);

    MemoryFile file;
    TIFFCloser handle;
    handle.tiff = openForWrite(&file, big_endian);
    TIFF* tiff = handle.tiff;
    if (tiff == nullptr) return Err(OM_CODEC_ENCODE_FAILED);

    const size_t row_bytes = static_cast<size_t>(pic.width) * channels * bytes_per_sample;
    uint32_t rows_per_strip = rows_per_strip_;
    if (rows_per_strip == 0) {
      rows_per_strip = static_cast<uint32_t>(std::max<size_t>(1, (64 * 1024) / std::max<size_t>(1, row_bytes)));
    }
    rows_per_strip = std::min(rows_per_strip, pic.height);

    TIFFSetField(tiff, TIFFTAG_IMAGEWIDTH, pic.width);
    TIFFSetField(tiff, TIFFTAG_IMAGELENGTH, pic.height);
    TIFFSetField(tiff, TIFFTAG_BITSPERSAMPLE, static_cast<uint16_t>(bits));
    TIFFSetField(tiff, TIFFTAG_SAMPLESPERPIXEL, static_cast<uint16_t>(channels));
    TIFFSetField(tiff, TIFFTAG_SAMPLEFORMAT, static_cast<uint16_t>(floats ? SAMPLEFORMAT_IEEEFP : SAMPLEFORMAT_UINT));
    TIFFSetField(tiff, TIFFTAG_PHOTOMETRIC, static_cast<uint16_t>(channels >= 3 ? PHOTOMETRIC_RGB : PHOTOMETRIC_MINISBLACK));
    TIFFSetField(tiff, TIFFTAG_PLANARCONFIG, static_cast<uint16_t>(PLANARCONFIG_CONTIG));
    TIFFSetField(tiff, TIFFTAG_ORIENTATION, static_cast<uint16_t>(ORIENTATION_TOPLEFT));
    TIFFSetField(tiff, TIFFTAG_ROWSPERSTRIP, rows_per_strip);
    TIFFSetField(tiff, TIFFTAG_COMPRESSION, scheme);
    if (predictor_ && (scheme == COMPRESSION_LZW || scheme == COMPRESSION_ADOBE_DEFLATE)) {
      TIFFSetField(tiff, TIFFTAG_PREDICTOR, static_cast<uint16_t>(floats ? PREDICTOR_FLOATINGPOINT : PREDICTOR_HORIZONTAL));
    }
    if (channels == 2 || channels == 4) {
      const uint16_t extra_type = EXTRASAMPLE_UNASSALPHA;
      TIFFSetField(tiff, TIFFTAG_EXTRASAMPLES, static_cast<uint16_t>(1), &extra_type);
    }
    if (!description_.empty()) TIFFSetField(tiff, TIFFTAG_IMAGEDESCRIPTION, description_.c_str());
    if (!software_.empty()) TIFFSetField(tiff, TIFFTAG_SOFTWARE, software_.c_str());
    if (dpi_ > 0.0f) {
      TIFFSetField(tiff, TIFFTAG_XRESOLUTION, dpi_);
      TIFFSetField(tiff, TIFFTAG_YRESOLUTION, dpi_);
      TIFFSetField(tiff, TIFFTAG_RESOLUTIONUNIT, static_cast<uint16_t>(RESUNIT_INCH));
    }

    std::vector<float> rgba(static_cast<size_t>(pic.width) * 4);
    std::vector<uint8_t> row(row_bytes);
    for (uint32_t y = 0; y < pic.height; ++y) {
      image::loadRow(pic, y, rgba.data());
      size_t at = 0;
      const auto put = [&](float v) {
        // Host order: libtiff swaps to the file's.
        if (floats && bits == 32) {
          std::memcpy(row.data() + at, &v, 4);
        } else if (floats) {
          const uint16_t h = image::floatToHalf(v);
          std::memcpy(row.data() + at, &h, 2);
        } else if (bits == 16) {
          const auto s = static_cast<uint16_t>(image::quantize(v, 65535.0f));
          std::memcpy(row.data() + at, &s, 2);
        } else {
          row[at] = static_cast<uint8_t>(image::quantize(v, 255.0f));
        }
        at += static_cast<size_t>(bytes_per_sample);
      };
      for (uint32_t x = 0; x < pic.width; ++x) {
        const float* px = rgba.data() + static_cast<size_t>(x) * 4;
        if (channels >= 3) {
          put(px[0]);
          put(px[1]);
          put(px[2]);
        } else {
          put(image::luma709(px[0], px[1], px[2]));
        }
        if (channels == 2 || channels == 4) put(px[3]);
      }
      if (TIFFWriteScanline(tiff, row.data(), y, 0) < 0) return Err(OM_CODEC_ENCODE_FAILED);
    }
    if (!TIFFFlush(tiff)) return Err(OM_CODEC_ENCODE_FAILED);
    TIFFClose(tiff);
    handle.tiff = nullptr;

    Packet packet;
    packet.allocate(file.bytes.size());
    std::memcpy(packet.bytes.data(), file.bytes.data(), file.bytes.size());
    packet.pts = frame.pts;
    packet.dts = frame.dts;
    packet.is_keyframe = true;
    packets.push_back(std::move(packet));
    return Ok(std::move(packets));
  }

  auto updateBitrate(const RateControlParams&) -> OMError override { return OM_COMMON_NOT_SUPPORTED; }

  auto requestKeyframe() -> OMError override { return initialized_ ? OM_SUCCESS : OM_COMMON_NOT_INITIALIZED; }
};

auto createTIFFEncoder() -> std::unique_ptr<Encoder> {
  return std::make_unique<TIFFEncoder>();
}

} // namespace openmedia
