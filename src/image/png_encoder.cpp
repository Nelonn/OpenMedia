#include <png.h>
#include <zlib.h>
#include <algorithm>
#include <atomic>
#include <codecs.hpp>
#include <cstring>
#include <thread>
#include <image/png_common.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/metadata_keys.hpp>
#include <openmedia/video.hpp>
#include <vector>

namespace openmedia {

namespace {

struct PNGWriteBuffer {
  std::vector<uint8_t> bytes;
};

void pngWriteCallback(png_structp png_ptr, png_bytep data, png_size_t length) {
  auto* buffer = static_cast<PNGWriteBuffer*>(png_get_io_ptr(png_ptr));
  buffer->bytes.insert(buffer->bytes.end(), data, data + length);
}

void pngFlushCallback(png_structp) {}

// How a picture's pixels reach libpng: the IHDR fields plus the transforms that
// turn the host layout into PNG's own (big-endian samples, RGB order).
struct PixelLayout {
  int color_type = 0;
  int bit_depth = 0;
  bool swap_bytes = false; // 16-bit samples are little-endian in memory
  bool bgr = false;
  bool has_alpha = false;
};

auto layoutFor(OMPixelFormat format) -> std::optional<PixelLayout> {
  switch (format) {
    case OM_FORMAT_R8G8B8A8:
      return PixelLayout {PNG_COLOR_TYPE_RGBA, 8, false, false, true};
    case OM_FORMAT_B8G8R8A8:
      return PixelLayout {PNG_COLOR_TYPE_RGBA, 8, false, true, true};
    case OM_FORMAT_RGBA64:
      return PixelLayout {PNG_COLOR_TYPE_RGBA, 16, true, false, true};
    case OM_FORMAT_GRAY8:
      return PixelLayout {PNG_COLOR_TYPE_GRAY, 8, false, false, false};
    case OM_FORMAT_GRAY16:
      return PixelLayout {PNG_COLOR_TYPE_GRAY, 16, true, false, false};
    default:
      return std::nullopt;
  }
}

// sRGB covers what an ordinary PNG needs, and old decoders ignore cICP, so the
// chunk is only worth writing for a description sRGB genuinely cannot carry.
auto needsCICP(const Picture& pic) -> bool {
  switch (pic.transfer_char) {
    case OM_TRANSFER_PQ:
    case OM_TRANSFER_HLG:
      return true;
    default:
      break;
  }
  switch (pic.color_primaries) {
    case OM_PRIMARIES_BT2020:
    case OM_PRIMARIES_SMPTE431:
    case OM_PRIMARIES_SMPTE432:
      return true;
    default:
      return false;
  }
}

// --- Chunked IDAT (parallel) ----------------------------------------------------------------
//
// The image data is filtered and deflated in bands of rows, each band on its own: rows filtered
// with the previous row as it is in the picture (a band needs nothing from another band's
// filtering), each band a raw deflate stream that ends on a byte boundary (Z_SYNC_FLUSH; the last
// one Z_FINISH) primed with the last 32 KiB of the data before it, so it compresses almost as
// one stream would. The bands joined behind a zlib header, with the adler32 of the whole, are one
// valid zlib stream; each band goes into an IDAT chunk of its own. The bands depend only on the
// picture, never on the thread count, so the file is the same however many threads made it.

constexpr size_t kBandBytes = 256 * 1024; // filtered bytes of one band, about
constexpr size_t kDictionary = 32 * 1024;

// libpng's heuristic for choosing a filter: the smallest sum of the filtered bytes taken as
// signed magnitudes.
auto filterCost(const uint8_t* row, size_t n) -> uint64_t {
  uint64_t sum = 0;
  for (size_t i = 0; i < n; ++i) sum += row[i] < 128 ? row[i] : 256u - row[i];
  return sum;
}

auto paeth(int a, int b, int c) -> uint8_t {
  const int p = a + b - c;
  const int pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
  return static_cast<uint8_t>(pa <= pb && pa <= pc ? a : (pb <= pc ? b : c));
}

// One row filtered into out[0] (the filter byte) and out[1 .. n]: the cheapest of the filters
// `allowed` (PNG_FILTER_* bits; 0 means None).
void filterRow(const uint8_t* cur, const uint8_t* prev, size_t n, size_t bpp, int allowed, uint8_t* out,
               std::vector<uint8_t>& scratch) {
  if (allowed == 0) allowed = PNG_FILTER_NONE;
  scratch.resize(n);
  uint64_t best_cost = UINT64_MAX;
  const int kinds[5] = {PNG_FILTER_NONE, PNG_FILTER_SUB, PNG_FILTER_UP, PNG_FILTER_AVG, PNG_FILTER_PAETH};
  int count = 0;
  for (const int k : kinds) count += (allowed & k) != 0 ? 1 : 0;
  for (int type = 0; type < 5; ++type) {
    if ((allowed & kinds[type]) == 0) continue;
    uint8_t* f = count == 1 ? out + 1 : scratch.data();
    for (size_t i = 0; i < n; ++i) {
      const int a = i >= bpp ? cur[i - bpp] : 0;
      const int b = prev[i];
      const int c = i >= bpp ? prev[i - bpp] : 0;
      int v = cur[i];
      switch (type) {
        case 1: v -= a; break;
        case 2: v -= b; break;
        case 3: v -= (a + b) >> 1; break;
        case 4: v -= paeth(a, b, c); break;
        default: break;
      }
      f[i] = static_cast<uint8_t>(v);
    }
    if (count == 1) {
      out[0] = static_cast<uint8_t>(type);
      return;
    }
    const uint64_t cost = filterCost(f, n);
    if (cost < best_cost) {
      best_cost = cost;
      out[0] = static_cast<uint8_t>(type);
      std::memcpy(out + 1, f, n);
    }
  }
}

} // namespace

class PNGEncoder final : public Encoder {
  // libpng's own defaults stand wherever the caller said nothing, so every
  // knob starts as "unset" rather than as a guessed value.
  std::optional<int> compression_level_;
  std::optional<int> compression_strategy_;
  std::optional<int> compression_mem_level_;
  std::optional<int> compression_window_bits_;
  std::optional<int> filters_;
  bool interlace_ = false;
  bool strip_alpha_ = false;
  bool color_chunks_ = true;
  float dpi_ = 0.0f;
  bool initialized_ = false;
  int threads_ = 0;      // CODEC_THREADS: 0 automatic, 1 the caller's thread only
  bool chunked_ = true;  // PNG_ENC_CHUNKED: the image data in bands (in parallel) rather than by libpng

  // png_create_write_struct and friends are per-image: a PNG packet is a whole
  // file, and libpng has no way to rewind a write struct.
  struct WriteContext {
    png_structp png = nullptr;
    png_infop info = nullptr;

    ~WriteContext() {
      if (png != nullptr) {
        png_destroy_write_struct(&png, info != nullptr ? &info : nullptr);
      }
    }
  };

public:
  PNGEncoder() = default;
  ~PNGEncoder() override = default;

  auto configure(const EncoderOptions& options) -> OMError override {
    initialized_ = false;

    if (options.format.codec_id != OM_CODEC_PNG) {
      return OM_CODEC_INVALID_PARAMS;
    }
    if (options.video_format.format != OM_FORMAT_UNKNOWN &&
        !layoutFor(options.video_format.format).has_value()) {
      return OM_CODEC_NOT_SUPPORTED;
    }

    const auto& extra = options.extra;

    // PNG is lossless, so options.rate_control has nothing to say here: its
    // quality and bitrate targets describe trade-offs PNG does not make.
    auto read_range = [&extra](const Key& key, int lo, int hi) -> std::optional<int> {
      if (!extra.contains(key)) return std::nullopt;
      const int value = extra.getInt32(key);
      if (value < lo || value > hi) return std::nullopt;
      return value;
    };

    if (extra.contains(PNG_ENC_COMPRESSION_LEVEL)) {
      compression_level_ = read_range(PNG_ENC_COMPRESSION_LEVEL, 0, 9);
      if (!compression_level_.has_value()) return OM_CODEC_INVALID_PARAMS;
    }
    if (extra.contains(PNG_ENC_COMPRESSION_STRATEGY)) {
      compression_strategy_ = read_range(PNG_ENC_COMPRESSION_STRATEGY, 0, 4);
      if (!compression_strategy_.has_value()) return OM_CODEC_INVALID_PARAMS;
    }
    if (extra.contains(PNG_ENC_COMPRESSION_MEM_LEVEL)) {
      compression_mem_level_ = read_range(PNG_ENC_COMPRESSION_MEM_LEVEL, 1, 9);
      if (!compression_mem_level_.has_value()) return OM_CODEC_INVALID_PARAMS;
    }
    if (extra.contains(PNG_ENC_COMPRESSION_WINDOW_BITS)) {
      compression_window_bits_ = read_range(PNG_ENC_COMPRESSION_WINDOW_BITS, 8, 15);
      if (!compression_window_bits_.has_value()) return OM_CODEC_INVALID_PARAMS;
    }
    if (extra.contains(PNG_ENC_FILTERS)) {
      const int filters = extra.getInt32(PNG_ENC_FILTERS);
      if ((filters & ~PNG_ALL_FILTERS) != 0) return OM_CODEC_INVALID_PARAMS;
      filters_ = filters;
    }

    interlace_ = extra.getBool(PNG_ENC_INTERLACE, false);
    strip_alpha_ = extra.getBool(PNG_ENC_STRIP_ALPHA, false);
    // The generic image setting: 1 or 3 channels drop the alpha as well (grey stays as laid out).
    if (const int32_t channels = extra.getInt32(IMAGE_ENC_CHANNELS, 0); channels == 1 || channels == 3) strip_alpha_ = true;
    color_chunks_ = extra.getBool(PNG_ENC_COLOR_CHUNKS, true);
    dpi_ = extra.getFloat(IMAGE_DPI, 0.0f);
    threads_ = std::max(0, extra.getInt32(CODEC_THREADS, 0));
    chunked_ = extra.getBool(PNG_ENC_CHUNKED, true);

    initialized_ = true;
    return OM_SUCCESS;
  }

  auto getInfo() -> EncodingInfo override {
    // A PNG packet is a complete file: nothing is left for a container to
    // carry out of band.
    return {};
  }

  auto encode(const Frame& frame) -> Result<std::vector<Packet>, OMError> override {
    if (!initialized_) return Err(OM_COMMON_NOT_INITIALIZED);

    std::vector<Packet> packets;

    // Nothing is buffered between calls, so a drain request has no output.
    if (!std::holds_alternative<Picture>(frame.data)) {
      return Ok(std::move(packets));
    }

    const auto& pic = std::get<Picture>(frame.data);
    if (pic.width == 0 || pic.height == 0) {
      return Ok(std::move(packets));
    }

    const auto layout = layoutFor(pic.format);
    if (!layout.has_value()) {
      return Err(OM_CODEC_NOT_SUPPORTED);
    }
    if (pic.planes.data[0] == nullptr) {
      return Err(OM_CODEC_INVALID_PARAMS);
    }

    // Everything libpng's error path would otherwise skip over lives in this
    // frame, so a longjmp back into the setjmp below still unwinds it.
    WriteContext ctx;
    PNGWriteBuffer buffer;
    std::vector<png_bytep> rows(pic.height);

    ctx.png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (ctx.png == nullptr) {
      return Err(OM_COMMON_OUT_OF_MEMORY);
    }
    ctx.info = png_create_info_struct(ctx.png);
    if (ctx.info == nullptr) {
      return Err(OM_COMMON_OUT_OF_MEMORY);
    }

    for (uint32_t y = 0; y < pic.height; ++y) {
      rows[y] = pic.planes.data[0] + static_cast<size_t>(y) * pic.planes.linesize[0];
    }

    if (setjmp(png_jmpbuf(ctx.png))) {
      return Err(OM_CODEC_ENCODE_FAILED);
    }

    png_set_write_fn(ctx.png, &buffer, pngWriteCallback, pngFlushCallback);

    if (compression_level_.has_value()) png_set_compression_level(ctx.png, *compression_level_);
    if (compression_strategy_.has_value()) png_set_compression_strategy(ctx.png, *compression_strategy_);
    if (compression_mem_level_.has_value()) png_set_compression_mem_level(ctx.png, *compression_mem_level_);
    if (compression_window_bits_.has_value()) png_set_compression_window_bits(ctx.png, *compression_window_bits_);
    if (filters_.has_value()) png_set_filter(ctx.png, PNG_FILTER_TYPE_BASE, *filters_);

    const bool drop_alpha = strip_alpha_ && layout->has_alpha;
    const int color_type = drop_alpha ? PNG_COLOR_TYPE_RGB : layout->color_type;

    png_set_IHDR(ctx.png, ctx.info, pic.width, pic.height, layout->bit_depth, color_type,
                 interlace_ ? PNG_INTERLACE_ADAM7 : PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_BASE, PNG_FILTER_TYPE_BASE);

    if (color_chunks_) {
      writeColorChunks(ctx, pic, color_type);
    }
    if (dpi_ > 0.0f) {
      // pHYs counts pixels per metre.
      const auto ppm = static_cast<png_uint_32>(dpi_ / 0.0254f + 0.5f);
      png_set_pHYs(ctx.png, ctx.info, ppm, ppm, PNG_RESOLUTION_METER);
    }

    png_write_info(ctx.png, ctx.info);

    // Pictures of more than one band (and not interlaced): the image data filtered and deflated
    // here, in parallel; libpng writes the chunks.
    const int channels_in = layout->color_type == PNG_COLOR_TYPE_RGBA ? 4 : 1;
    const int channels_out = drop_alpha ? 3 : channels_in;
    const size_t sample = layout->bit_depth / 8;
    const size_t row_bytes = static_cast<size_t>(pic.width) * channels_out * sample;
    if (chunked_ && !interlace_ && (row_bytes + 1) * pic.height > 2 * kBandBytes) {
      if (!writeBands(ctx, pic, *layout, channels_in, channels_out, row_bytes)) return Err(OM_CODEC_ENCODE_FAILED);
      Packet packet;
      packet.allocate(buffer.bytes.size());
      memcpy(packet.bytes.data(), buffer.bytes.data(), buffer.bytes.size());
      packet.pts = frame.pts;
      packet.dts = frame.dts;
      packet.is_keyframe = true;
      packets.push_back(std::move(packet));
      return Ok(std::move(packets));
    }

    // Input transforms only take effect once the header is out; see the write
    // sequence in libpng's own example.c.
    if (drop_alpha) png_set_filler(ctx.png, 0, PNG_FILLER_AFTER);
    if (layout->bgr) png_set_bgr(ctx.png);
    if (layout->swap_bytes) png_set_swap(ctx.png);

    png_write_image(ctx.png, rows.data());
    png_write_end(ctx.png, nullptr);

    Packet packet;
    packet.allocate(buffer.bytes.size());
    memcpy(packet.bytes.data(), buffer.bytes.data(), buffer.bytes.size());
    packet.pts = frame.pts;
    packet.dts = frame.dts;
    packet.is_keyframe = true;

    packets.push_back(std::move(packet));
    return Ok(std::move(packets));
  }

  auto updateBitrate(const RateControlParams& rc) -> OMError override {
    (void) rc;
    // Lossless and one self-contained file per call: nothing to retarget.
    return OM_COMMON_NOT_SUPPORTED;
  }

  auto requestKeyframe() -> OMError override {
    return initialized_ ? OM_SUCCESS : OM_COMMON_NOT_INITIALIZED;
  }

private:
  // The IDAT chunks and IEND of a picture whose header libpng has written (png_write_info).
  // False when zlib fails. (libpng errors longjmp to the encoder's setjmp.)
  auto writeBands(WriteContext& ctx, const Picture& pic, const PixelLayout& layout, int channels_in, int channels_out,
                  size_t row_bytes) -> bool {
    const uint32_t height = pic.height;
    const size_t sample = layout.bit_depth / 8;
    const size_t bpp = std::max<size_t>(1, static_cast<size_t>(channels_out) * sample);
    const size_t stride = row_bytes + 1;
    const size_t rows_per_band = std::max<size_t>(1, kBandBytes / stride);
    const size_t bands = (height + rows_per_band - 1) / rows_per_band;
    // libpng's defaults where the caller said nothing: level 6, every filter for 8 bits and up,
    // the filtered strategy when filtering, 15-bit window, memory level 8.
    const int level = compression_level_.value_or(Z_DEFAULT_COMPRESSION);
    const int allowed = filters_.value_or(PNG_ALL_FILTERS);
    const int strategy = compression_strategy_.value_or(allowed == PNG_FILTER_NONE || allowed == 0 ? Z_DEFAULT_STRATEGY : Z_FILTERED);
    const int window = compression_window_bits_.value_or(15);
    const int mem_level = compression_mem_level_.value_or(8);

    // The picture's row as PNG has it: alpha dropped, red first, 16-bit samples big-endian.
    const auto rowOf = [&](uint32_t y, uint8_t* out) {
      const uint8_t* src = pic.planes.data[0] + static_cast<size_t>(y) * pic.planes.linesize[0];
      if (!layout.bgr && !layout.swap_bytes && channels_in == channels_out) {
        std::memcpy(out, src, row_bytes);
        return;
      }
      const size_t px_in = static_cast<size_t>(channels_in) * sample;
      for (uint32_t x = 0; x < pic.width; ++x) {
        const uint8_t* p = src + x * px_in;
        uint8_t* q = out + static_cast<size_t>(x) * channels_out * sample;
        for (int c = 0; c < channels_out; ++c) {
          int from = c;
          if (layout.bgr && channels_in == 4 && c != 3) from = 2 - c;
          const uint8_t* s0 = p + static_cast<size_t>(from) * sample;
          if (sample == 2 && layout.swap_bytes) {
            q[c * 2] = s0[1];
            q[c * 2 + 1] = s0[0];
          } else {
            std::memcpy(q + static_cast<size_t>(c) * sample, s0, sample);
          }
        }
      }
    };

    std::vector<uint8_t> filtered(stride * height);
    std::vector<std::vector<uint8_t>> deflated(bands);
    std::vector<uLong> adlers(bands, 0);
    std::atomic<size_t> next_filter {0}, next_deflate {0};
    std::atomic<bool> failed {false};
    const auto filterBands = [&] {
      std::vector<uint8_t> cur(row_bytes), prev(row_bytes), scratch;
      for (size_t band; (band = next_filter.fetch_add(1)) < bands;) {
        const size_t y0 = band * rows_per_band, y1 = std::min<size_t>(height, y0 + rows_per_band);
        if (y0 == 0) std::fill(prev.begin(), prev.end(), 0);
        else rowOf(static_cast<uint32_t>(y0 - 1), prev.data());
        for (size_t y = y0; y < y1; ++y) {
          rowOf(static_cast<uint32_t>(y), cur.data());
          filterRow(cur.data(), prev.data(), row_bytes, bpp, allowed, filtered.data() + y * stride, scratch);
          std::swap(cur, prev);
        }
      }
    };
    const auto deflateBands = [&] {
      for (size_t band; (band = next_deflate.fetch_add(1)) < bands;) {
        const size_t begin = band * rows_per_band * stride;
        const size_t end = std::min<size_t>(height, (band + 1) * rows_per_band) * stride;
        z_stream z = {};
        if (deflateInit2(&z, level, Z_DEFLATED, -window, mem_level, strategy) != Z_OK) {
          failed = true;
          continue;
        }
        if (band > 0) {
          const size_t dict = std::min(begin, kDictionary);
          deflateSetDictionary(&z, filtered.data() + begin - dict, static_cast<uInt>(dict));
        }
        std::vector<uint8_t>& out = deflated[band];
        out.resize(deflateBound(&z, static_cast<uLong>(end - begin)) + 16);
        z.next_in = filtered.data() + begin;
        z.avail_in = static_cast<uInt>(end - begin);
        z.next_out = out.data();
        z.avail_out = static_cast<uInt>(out.size());
        const int flush = band + 1 == bands ? Z_FINISH : Z_SYNC_FLUSH;
        int r = Z_OK;
        while (r == Z_OK || r == Z_BUF_ERROR) {
          r = deflate(&z, flush);
          if (flush == Z_FINISH ? r == Z_STREAM_END : (z.avail_in == 0 && z.avail_out > 0)) break;
          if (z.avail_out == 0) {
            const size_t done = out.size();
            out.resize(done * 2);
            z.next_out = out.data() + done;
            z.avail_out = static_cast<uInt>(out.size() - done);
            r = Z_OK;
          } else if (r != Z_OK) {
            break;
          }
        }
        if (flush == Z_FINISH ? r != Z_STREAM_END : z.avail_in != 0) failed = true;
        out.resize(out.size() - z.avail_out);
        deflateEnd(&z);
        adlers[band] = adler32(adler32(0L, Z_NULL, 0), filtered.data() + begin, static_cast<uInt>(end - begin));
      }
    };
    size_t workers = threads_ > 0 ? static_cast<size_t>(threads_) : std::max<size_t>(1, std::thread::hardware_concurrency());
    workers = std::min(workers, bands);
    const auto run = [&](const auto& work) {
      if (workers <= 1) {
        work();
        return;
      }
      std::vector<std::thread> pool;
      pool.reserve(workers - 1);
      try {
        for (size_t i = 1; i < workers; ++i) pool.emplace_back(work);
      } catch (...) {
        // (no thread to be had: the ones there and this one do it)
      }
      work();
      for (std::thread& t : pool) t.join();
    };
    run(filterBands);  // (a band's dictionary is the filtered data before it: filtering first)
    run(deflateBands);
    if (failed.load()) return false;

    // The zlib header (RFC 1950): deflate with the window, the level's FLEVEL, no dictionary.
    const int cinfo = window - 8;
    const int z_level = level == Z_DEFAULT_COMPRESSION ? 6 : level;
    const int flevel = z_level < 2 ? 0 : z_level < 6 ? 1 : z_level == 6 ? 2 : 3;
    const int cmf = (cinfo << 4) | 8;
    int flg = flevel << 6;
    flg += 31 - ((cmf * 256 + flg) % 31);
    uLong adler = adlers[0];
    for (size_t b = 1; b < bands; ++b) {
      const size_t len = (std::min<size_t>(height, (b + 1) * rows_per_band) - b * rows_per_band) * stride;
      adler = adler32_combine(adler, adlers[b], static_cast<z_off_t>(len));
    }
    for (size_t b = 0; b < bands; ++b) {
      std::vector<uint8_t>& data = deflated[b];
      if (b == 0) data.insert(data.begin(), {static_cast<uint8_t>(cmf), static_cast<uint8_t>(flg)});
      if (b + 1 == bands) {
        for (int i = 3; i >= 0; --i) data.push_back(static_cast<uint8_t>(adler >> (8 * i)));
      }
      png_write_chunk(ctx.png, reinterpret_cast<png_const_bytep>("IDAT"), data.data(), data.size());
    }
    png_write_chunk(ctx.png, reinterpret_cast<png_const_bytep>("IEND"), nullptr, 0);
    return true;
  }

  static void writeColorChunks(WriteContext& ctx, const Picture& pic, int color_type) {
    const bool is_rgb = color_type == PNG_COLOR_TYPE_RGB || color_type == PNG_COLOR_TYPE_RGBA;

#ifdef PNG_cICP_SUPPORTED
    // PNG stores RGB samples, so the cICP chunk fixes matrix coefficients at 0
    // (identity) and the range at full; only the two endpoints vary.
    if (is_rgb && needsCICP(pic)) {
      png_set_cICP(ctx.png, ctx.info,
                   static_cast<png_byte>(pic.color_primaries),
                   static_cast<png_byte>(pic.transfer_char),
                   /*matrix_coefficients=*/0, /*video_full_range_flag=*/1);
    }
#endif

#ifdef PNG_mDCV_SUPPORTED
    if (is_rgb && pic.mastering_display.has_value) {
      const auto& md = pic.mastering_display;
      // Chromaticities arrive in 1/50000 units and PNG wants 1/100000, and the
      // array is in SEI order: green, blue, red.
      auto chroma = [](uint16_t value) -> png_fixed_point {
        return static_cast<png_fixed_point>(value) * 2;
      };
      png_set_mDCV_fixed(ctx.png, ctx.info,
                         chroma(md.white_point[0]), chroma(md.white_point[1]),
                         chroma(md.display_primaries[2][0]), chroma(md.display_primaries[2][1]),
                         chroma(md.display_primaries[0][0]), chroma(md.display_primaries[0][1]),
                         chroma(md.display_primaries[1][0]), chroma(md.display_primaries[1][1]),
                         md.max_display_mastering_luminance,
                         md.min_display_mastering_luminance);
    }
#endif

#ifdef PNG_cLLI_SUPPORTED
    if (is_rgb && pic.content_light_level.has_value) {
      // Both chunks count in nits; PNG scales them by 10000.
      png_set_cLLI_fixed(ctx.png, ctx.info,
                         static_cast<png_uint_32>(pic.content_light_level.max_content_light_level) * 10000,
                         static_cast<png_uint_32>(pic.content_light_level.max_pic_average_light_level) * 10000);
    }
#endif
  }
};

auto createPNGEncoder() -> std::unique_ptr<Encoder> {
  return std::make_unique<PNGEncoder>();
}

} // namespace openmedia
