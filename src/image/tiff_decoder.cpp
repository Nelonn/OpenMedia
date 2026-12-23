#include <tiffio.h>
#include <algorithm>
#include <cstring>
#include <codecs.hpp>
#include <cstdarg>
#include <cstdio>
#include <openmedia/log.hpp>
#include <openmedia/video.hpp>
#include <vector>
#include <util/io_util.hpp>

namespace openmedia {

struct TIFFMemoryData {
  const uint8_t* data = nullptr;
  size_t size = 0;
  size_t offset = 0;
};

static tmsize_t tiff_decode_read(thandle_t client_data, void* buf, tmsize_t size) {
  auto* mem = static_cast<TIFFMemoryData*>(client_data);
  if (!mem || !mem->data) {
    return -1;
  }
  size_t remaining = mem->size - mem->offset;
  size_t to_read = std::min(static_cast<size_t>(size), remaining);
  if (to_read == 0) {
    return 0;
  }
  std::memcpy(buf, mem->data + mem->offset, to_read);
  mem->offset += to_read;
  return static_cast<tmsize_t>(to_read);
}

static tmsize_t tiff_decode_write(thandle_t /*client_data*/, void* /*buf*/, tmsize_t /*size*/) {
  return -1;
}

static toff_t tiff_decode_seek(thandle_t client_data, toff_t offset, int whence) {
  auto* mem = static_cast<TIFFMemoryData*>(client_data);
  if (!mem || !mem->data) {
    return -1;
  }

  size_t new_offset;
  switch (whence) {
    case SEEK_SET: new_offset = static_cast<size_t>(offset); break;
    case SEEK_CUR: new_offset = mem->offset + static_cast<size_t>(offset); break;
    case SEEK_END: new_offset = mem->size + static_cast<size_t>(offset); break;
    default: return -1;
  }

  if (new_offset > mem->size) {
    return -1;
  }

  mem->offset = new_offset;
  return static_cast<toff_t>(new_offset);
}

static int tiff_decode_close(thandle_t /*client_data*/) {
  return 0;
}

static toff_t tiff_decode_size(thandle_t client_data) {
  auto* mem = static_cast<TIFFMemoryData*>(client_data);
  if (!mem || !mem->data) {
    return 0;
  }
  return static_cast<toff_t>(mem->size);
}

static int tiff_decode_map(thandle_t /*client_data*/, void** /*base*/, toff_t* /*size*/) {
  return 0;
}

static void tiff_decode_unmap(thandle_t /*client_data*/, void* /*base*/, toff_t /*size*/) {}

// libtiff prints to stderr by default; a damaged file is the caller's business.
static int tiff_decode_message(TIFF* /*tiff*/, void* user_data, const char* module, const char* fmt, va_list ap) {
  char message[512];
  std::vsnprintf(message, sizeof(message), fmt, ap);
  const bool error = user_data != nullptr;
  log(OM_CATEGORY_DECODER, error ? OM_LEVEL_WARNING : OM_LEVEL_DEBUG, "libtiff {}: {}", module ? module : "", message);
  return 1;
}

static auto tiff_decode_open(TIFFMemoryData* mem) -> TIFF* {
#if TIFFLIB_VERSION >= 20221213 // 4.5.0: per-handle handlers
  TIFFOpenOptions* opts = TIFFOpenOptionsAlloc();
  if (!opts) return nullptr;
  static int error_tag;
  TIFFOpenOptionsSetErrorHandlerExtR(opts, tiff_decode_message, &error_tag);
  TIFFOpenOptionsSetWarningHandlerExtR(opts, tiff_decode_message, nullptr);
  TIFF* tiff = TIFFClientOpenExt("memory", "r", reinterpret_cast<thandle_t>(mem), tiff_decode_read, tiff_decode_write,
                                 tiff_decode_seek, tiff_decode_close, tiff_decode_size, tiff_decode_map,
                                 tiff_decode_unmap, opts);
  TIFFOpenOptionsFree(opts);
  return tiff;
#else
  return TIFFClientOpen("memory", "r", reinterpret_cast<thandle_t>(mem), tiff_decode_read, tiff_decode_write,
                        tiff_decode_seek, tiff_decode_close, tiff_decode_size, tiff_decode_map, tiff_decode_unmap);
#endif
}

// Largest picture the decoder agrees to allocate; the header alone decides the
// size, so a few bytes of garbage must not be able to ask for gigabytes.
static constexpr uint64_t TIFF_MAX_PIXELS = uint64_t {1} << 28;
static constexpr uint64_t TIFF_MAX_RASTER_BYTES = uint64_t {1} << 31;

struct TIFFHandle {
  TIFF* tiff = nullptr;
  ~TIFFHandle() {
    if (tiff) TIFFClose(tiff);
  }
};

// Image layout as far as the decoder needs it. Every field comes from the
// file, so nothing here is trusted until validate() has checked it.
struct TIFFLayout {
  uint32_t width = 0;
  uint32_t height = 0;
  uint16_t bits = 1;
  uint16_t samples = 1;
  uint16_t photometric = PHOTOMETRIC_MINISBLACK;
  uint16_t planar = PLANARCONFIG_CONTIG;
  uint16_t sample_format = SAMPLEFORMAT_UINT;
  uint16_t color_samples = 1; // 3 for RGB, 1 for gray and palette
  int alpha_sample = -1;      // index of the alpha sample, -1 if opaque
  bool premultiplied = false;
  const uint16_t* colormap[3] = {};
  bool colormap_8bit = false;

  // Bytes of one decoded row of one plane, as libtiff lays it out.
  auto rowBytes() const -> uint64_t {
    const uint64_t per_pixel = planar == PLANARCONFIG_CONTIG ? samples : 1;
    return (static_cast<uint64_t>(width) * per_pixel * bits + 7) / 8;
  }
  auto planes() const -> uint32_t { return planar == PLANARCONFIG_CONTIG ? 1 : samples; }
};

class TIFFDecoder final : public Decoder {
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  bool initialized_ = false;

  // Reads the tags the plain-sample path understands. False means the image
  // needs libtiff's RGBA converter (YCbCr, CMYK, CIE Lab, float samples, ...).
  static auto read_layout(TIFF* tiff, TIFFLayout& l) -> bool {
    TIFFGetFieldDefaulted(tiff, TIFFTAG_BITSPERSAMPLE, &l.bits);
    TIFFGetFieldDefaulted(tiff, TIFFTAG_SAMPLESPERPIXEL, &l.samples);
    TIFFGetFieldDefaulted(tiff, TIFFTAG_PLANARCONFIG, &l.planar);
    TIFFGetFieldDefaulted(tiff, TIFFTAG_SAMPLEFORMAT, &l.sample_format);
    if (!TIFFGetField(tiff, TIFFTAG_PHOTOMETRIC, &l.photometric)) {
      l.photometric = l.samples >= 3 ? PHOTOMETRIC_RGB : PHOTOMETRIC_MINISBLACK;
    }

    if (l.sample_format != SAMPLEFORMAT_UINT) return false;
    if (l.bits == 0 || l.bits > 16 || (l.bits > 8 && l.bits != 16)) return false;
    if (l.planar != PLANARCONFIG_CONTIG && l.planar != PLANARCONFIG_SEPARATE) return false;

    switch (l.photometric) {
      case PHOTOMETRIC_MINISWHITE:
      case PHOTOMETRIC_MINISBLACK: l.color_samples = 1; break;
      case PHOTOMETRIC_RGB: l.color_samples = 3; break;
      case PHOTOMETRIC_PALETTE: {
        l.color_samples = 1;
        if (l.bits > 8) return false;
        uint16_t *r = nullptr, *g = nullptr, *b = nullptr;
        if (!TIFFGetField(tiff, TIFFTAG_COLORMAP, &r, &g, &b) || !r || !g || !b) return false;
        l.colormap[0] = r;
        l.colormap[1] = g;
        l.colormap[2] = b;
        // Some writers store 8-bit entries in the 16-bit map; libtiff's own
        // converter detects that the same way.
        l.colormap_8bit = true;
        for (uint32_t i = 0; i < (1u << l.bits) && l.colormap_8bit; ++i) {
          if (r[i] >= 256 || g[i] >= 256 || b[i] >= 256) l.colormap_8bit = false;
        }
        break;
      }
      default: return false;
    }
    if (l.samples < l.color_samples || l.samples > 16) return false;

    uint16_t extra_count = 0;
    uint16_t* extra_types = nullptr;
    TIFFGetFieldDefaulted(tiff, TIFFTAG_EXTRASAMPLES, &extra_count, &extra_types);
    if (l.samples > l.color_samples) {
      uint16_t type = EXTRASAMPLE_UNSPECIFIED;
      if (extra_count >= 1 && extra_types) {
        type = extra_types[0];
      } else if (l.photometric == PHOTOMETRIC_RGB && l.samples == 4) {
        type = EXTRASAMPLE_ASSOCALPHA; // as libtiff: RGB + one untagged sample is alpha
      }
      if (type == EXTRASAMPLE_UNSPECIFIED && l.samples > 3) {
        type = EXTRASAMPLE_ASSOCALPHA; // as libtiff
      }
      if (type == EXTRASAMPLE_ASSOCALPHA || type == EXTRASAMPLE_UNASSALPHA) {
        l.alpha_sample = l.color_samples;
        l.premultiplied = type == EXTRASAMPLE_ASSOCALPHA;
      }
    }
    return true;
  }

  // Decodes every strip or tile into planes() planes of height rows of
  // rowBytes() each. Each write is bounded by the destination it goes to.
  static auto read_raster(TIFF* tiff, const TIFFLayout& l, std::vector<uint8_t>& raster) -> bool {
    const uint64_t row_bytes = l.rowBytes();
    const uint64_t plane_bytes = row_bytes * l.height;
    const uint64_t total = plane_bytes * l.planes();
    if (row_bytes == 0 || total > TIFF_MAX_RASTER_BYTES) return false;
    raster.assign(static_cast<size_t>(total), 0);

    if (!TIFFIsTiled(tiff)) {
      uint32_t rows_per_strip = 0;
      TIFFGetFieldDefaulted(tiff, TIFFTAG_ROWSPERSTRIP, &rows_per_strip);
      if (rows_per_strip == 0 || rows_per_strip > l.height) rows_per_strip = l.height;
      const uint32_t strips_per_plane = (l.height + rows_per_strip - 1) / rows_per_strip;
      if (TIFFNumberOfStrips(tiff) < static_cast<uint64_t>(strips_per_plane) * l.planes()) return false;
      for (uint32_t plane = 0; plane < l.planes(); ++plane) {
        for (uint32_t i = 0; i < strips_per_plane; ++i) {
          const uint32_t row = i * rows_per_strip;
          const uint32_t rows = std::min(rows_per_strip, l.height - row);
          const uint64_t want = row_bytes * rows;
          uint8_t* dst = raster.data() + plane * plane_bytes + row * row_bytes;
          const tmsize_t got = TIFFReadEncodedStrip(tiff, plane * strips_per_plane + i, dst, static_cast<tmsize_t>(want));
          if (got < 0 || static_cast<uint64_t>(got) < want) return false;
        }
      }
      return true;
    }

    uint32_t tile_w = 0, tile_h = 0;
    if (!TIFFGetField(tiff, TIFFTAG_TILEWIDTH, &tile_w) || !TIFFGetField(tiff, TIFFTAG_TILELENGTH, &tile_h) ||
        tile_w == 0 || tile_h == 0 || tile_w > 65536 || tile_h > 65536) {
      return false;
    }
    const tmsize_t tile_size = TIFFTileSize(tiff);
    const tmsize_t tile_row = TIFFTileRowSize(tiff);
    if (tile_size <= 0 || tile_row <= 0 || static_cast<uint64_t>(tile_size) > TIFF_MAX_RASTER_BYTES || static_cast<uint64_t>(tile_row) * tile_h > static_cast<uint64_t>(tile_size)) {
      return false;
    }
    const uint64_t pixel_bits = static_cast<uint64_t>(l.bits) * (l.planar == PLANARCONFIG_CONTIG ? l.samples : 1);
    if ((pixel_bits * tile_w) % 8 != 0) return false; // tile columns must start on a byte
    std::vector<uint8_t> tile(static_cast<size_t>(tile_size));
    for (uint32_t plane = 0; plane < l.planes(); ++plane) {
      for (uint32_t ty = 0; ty < l.height; ty += tile_h) {
        for (uint32_t tx = 0; tx < l.width; tx += tile_w) {
          const tmsize_t got = TIFFReadTile(tiff, tile.data(), tx, ty, 0, static_cast<uint16_t>(plane));
          if (got < tile_size) return false;
          const uint64_t dst_x = pixel_bits * tx / 8;
          const uint64_t copy = std::min<uint64_t>(static_cast<uint64_t>(tile_row), row_bytes - dst_x);
          const uint32_t rows = std::min(tile_h, l.height - ty);
          for (uint32_t r = 0; r < rows; ++r) {
            uint8_t* dst = raster.data() + plane * plane_bytes + (ty + r) * row_bytes + dst_x;
            std::memcpy(dst, tile.data() + static_cast<size_t>(r) * tile_row, static_cast<size_t>(copy));
          }
        }
      }
    }
    return true;
  }

  static auto sample(const uint8_t* row, uint64_t index, uint16_t bits) -> uint32_t {
    switch (bits) {
      case 8: return row[index];
      case 16: {
        uint16_t v;
        std::memcpy(&v, row + index * 2, 2); // libtiff already swapped to host order
        return v;
      }
      default: {
        const uint64_t bit = index * bits;
        const uint32_t byte = row[bit / 8];
        return (byte >> (8 - bits - bit % 8)) & ((1u << bits) - 1);
      }
    }
  }

  static auto to8(uint32_t v, uint16_t bits) -> uint8_t {
    if (bits == 8) return static_cast<uint8_t>(v);
    const uint32_t max = (1u << bits) - 1;
    return static_cast<uint8_t>((v * 255 + max / 2) / max);
  }

  static void convert(const TIFFLayout& l, const std::vector<uint8_t>& raster, Picture& pic) {
    const uint64_t row_bytes = l.rowBytes();
    const uint64_t plane_bytes = row_bytes * l.height;
    for (uint32_t y = 0; y < l.height; ++y) {
      uint8_t* dst = pic.planes.data[0] + static_cast<size_t>(y) * pic.planes.linesize[0];
      const uint8_t* row = raster.data() + y * row_bytes;
      // Sample s of pixel x, wherever the planar configuration put it.
      const auto get = [&](uint32_t x, uint32_t s) -> uint32_t {
        if (l.planar == PLANARCONFIG_CONTIG) return sample(row, static_cast<uint64_t>(x) * l.samples + s, l.bits);
        return sample(row + s * plane_bytes, x, l.bits);
      };
      for (uint32_t x = 0; x < l.width; ++x) {
        uint8_t r, g, b;
        if (l.photometric == PHOTOMETRIC_RGB) {
          r = to8(get(x, 0), l.bits);
          g = to8(get(x, 1), l.bits);
          b = to8(get(x, 2), l.bits);
        } else if (l.photometric == PHOTOMETRIC_PALETTE) {
          const uint32_t i = get(x, 0); // < 2^bits, the colormap's length
          const int shift = l.colormap_8bit ? 0 : 8;
          r = static_cast<uint8_t>(l.colormap[0][i] >> shift);
          g = static_cast<uint8_t>(l.colormap[1][i] >> shift);
          b = static_cast<uint8_t>(l.colormap[2][i] >> shift);
        } else {
          uint8_t v = to8(get(x, 0), l.bits);
          if (l.photometric == PHOTOMETRIC_MINISWHITE) v = 255 - v;
          r = g = b = v;
        }
        uint8_t a = 255;
        if (l.alpha_sample >= 0) {
          a = to8(get(x, static_cast<uint32_t>(l.alpha_sample)), l.bits);
          if (l.premultiplied && a != 0 && a != 255) {
            r = static_cast<uint8_t>(std::min(255, (r * 255 + a / 2) / a));
            g = static_cast<uint8_t>(std::min(255, (g * 255 + a / 2) / a));
            b = static_cast<uint8_t>(std::min(255, (b * 255 + a / 2) / a));
          }
        }
        dst[x * 4 + 0] = r;
        dst[x * 4 + 1] = g;
        dst[x * 4 + 2] = b;
        dst[x * 4 + 3] = a;
      }
    }
  }

  // Everything else libtiff can turn into RGBA: YCbCr (subsampled too), CMYK,
  // CIE Lab, LogLuv, old-style JPEG. Its output has premultiplied alpha.
  static auto decode_rgba(TIFF* tiff, uint32_t width, uint32_t height, Picture& pic) -> OMError {
    char message[1024] = {};
    if (!TIFFRGBAImageOK(tiff, message)) return OM_CODEC_NOT_SUPPORTED;
    std::vector<uint32_t> raster(static_cast<size_t>(width) * height);
    if (!TIFFReadRGBAImageOriented(tiff, width, height, raster.data(), ORIENTATION_TOPLEFT, 1)) {
      return OM_CODEC_DECODE_FAILED;
    }
    for (uint32_t y = 0; y < height; ++y) {
      uint8_t* dst = pic.planes.data[0] + static_cast<size_t>(y) * pic.planes.linesize[0];
      const uint32_t* src = raster.data() + static_cast<size_t>(y) * width;
      for (uint32_t x = 0; x < width; ++x) {
        const uint32_t p = src[x];
        const uint8_t a = static_cast<uint8_t>(TIFFGetA(p));
        uint8_t r = static_cast<uint8_t>(TIFFGetR(p)), g = static_cast<uint8_t>(TIFFGetG(p)), b = static_cast<uint8_t>(TIFFGetB(p));
        if (a != 0 && a != 255) {
          r = static_cast<uint8_t>(std::min(255, (r * 255 + a / 2) / a));
          g = static_cast<uint8_t>(std::min(255, (g * 255 + a / 2) / a));
          b = static_cast<uint8_t>(std::min(255, (b * 255 + a / 2) / a));
        }
        dst[x * 4 + 0] = r;
        dst[x * 4 + 1] = g;
        dst[x * 4 + 2] = b;
        dst[x * 4 + 3] = a;
      }
    }
    return OM_SUCCESS;
  }

public:
  TIFFDecoder() = default;
  ~TIFFDecoder() override = default;

  auto configure(const DecoderOptions& options) -> OMError override {
    if (options.format.codec_id != OM_CODEC_TIFF) {
      return OM_CODEC_INVALID_PARAMS;
    }
    initialized_ = true;
    width_ = options.format.video.width;
    height_ = options.format.video.height;
    return OM_SUCCESS;
  }

  auto getInfo() -> std::optional<DecodingInfo> override {
    if (!initialized_) return std::nullopt;

    DecodingInfo info;
    info.media_type = OM_MEDIA_IMAGE;
    info.video_format = {OM_FORMAT_R8G8B8A8, width_, height_};
    return info;
  }

  void flush() override {}

  // Always produces R8G8B8A8 with straight (unassociated) alpha.
  auto decode(const Packet& packet) -> Result<std::vector<Frame>, OMError> override {
    std::vector<Frame> frames;

    if (packet.bytes.empty()) {
      return Err(OM_CODEC_DECODE_FAILED);
    }

    TIFFMemoryData mem_data;
    mem_data.data = packet.bytes.data();
    mem_data.size = packet.bytes.size();
    mem_data.offset = 0;

    TIFFHandle handle;
    handle.tiff = tiff_decode_open(&mem_data);
    TIFF* tiff = handle.tiff;

    if (!tiff) {
      return Err(OM_CODEC_DECODE_FAILED);
    }

    TIFFLayout layout;
    if (!TIFFGetField(tiff, TIFFTAG_IMAGEWIDTH, &layout.width) ||
        !TIFFGetField(tiff, TIFFTAG_IMAGELENGTH, &layout.height) ||
        layout.width == 0 || layout.height == 0 ||
        static_cast<uint64_t>(layout.width) * layout.height > TIFF_MAX_PIXELS) {
      return Err(OM_CODEC_DECODE_FAILED);
    }

    width_ = layout.width;
    height_ = layout.height;
    Picture pic(OM_FORMAT_R8G8B8A8, layout.width, layout.height);

    if (read_layout(tiff, layout)) {
      std::vector<uint8_t> raster;
      if (!read_raster(tiff, layout, raster)) {
        return Err(OM_CODEC_DECODE_FAILED);
      }
      convert(layout, raster, pic);
    } else if (const OMError err = decode_rgba(tiff, layout.width, layout.height, pic); err != OM_SUCCESS) {
      return Err(err);
    }

    Frame frame;
    frame.pts = packet.pts;
    frame.dts = packet.dts;
    frame.data = std::move(pic);
    frames.push_back(std::move(frame));

    return Ok(std::move(frames));
  }
};

const CodecDescriptor CODEC_TIFF = {
    .codec_id = OM_CODEC_TIFF,
    .type = OM_MEDIA_IMAGE,
    .name = "tiff",
    .long_name = "TIFF image decoder",
    .vendor = "libtiff",
    .flags = NONE,
    .decoder_factory = [] { return std::make_unique<TIFFDecoder>(); },
};

} // namespace openmedia
