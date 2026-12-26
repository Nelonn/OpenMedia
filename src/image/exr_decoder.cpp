#include <zlib.h>
#include <algorithm>
#include <codecs.hpp>
#include <cstring>
#include <image/exr_common.hpp>
#include <image/image_samples.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/log.hpp>
#include <openmedia/video.hpp>
#include <vector>

namespace openmedia {

auto createEXREncoder() -> std::unique_ptr<Encoder>;

namespace {

auto loadU32(const uint8_t* p) -> uint32_t {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

auto loadF32(const uint8_t* p) -> float {
  const uint32_t bits = loadU32(p);
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}

// One compressed block (a group of scanlines, or a tile) back to its raw bytes: per line, a plane
// per channel in header order. Blocks that compression did not shrink are stored raw, recognised
// by their size.
auto decompressBlock(std::span<const uint8_t> payload, size_t expected, int compression, std::vector<uint8_t>& out,
                     std::string& error) -> bool {
  if (payload.size() == expected) {
    out.assign(payload.begin(), payload.end());
    return true;
  }
  if (compression == exr::NONE) {
    error = "uncompressed block of the wrong size";
    return false;
  }
  std::vector<uint8_t> unpacked;
  if (compression == exr::RLE) {
    if (!exr::rleDecode(payload, expected, unpacked)) {
      error = "bad RLE block";
      return false;
    }
  } else {
    unpacked.resize(expected);
    uLongf length = static_cast<uLongf>(expected);
    if (uncompress(unpacked.data(), &length, payload.data(), static_cast<uLong>(payload.size())) != Z_OK ||
        length != expected) {
      error = "bad ZIP block";
      return false;
    }
  }
  out.resize(expected);
  exr::unpredictAndDeinterleave(unpacked.data(), expected, out.data());
  return true;
}

// Every line of the data window decompressed into `scan` (bytes_per_line apart). False with
// `error` for a damaged or truncated file.
auto readScanlines(std::span<const uint8_t> data, const exr::Header& h, size_t bytes_per_line, std::vector<uint8_t>& scan,
                   std::string& error) -> bool {
  const int64_t height = h.height();
  const int block_lines = exr::linesPerBlock(h.compression);
  const auto chunks = static_cast<size_t>((height + block_lines - 1) / block_lines);
  exr::Reader r(data);
  r.seek(h.header_end);
  std::vector<uint64_t> offsets(chunks);
  for (auto& o : offsets) o = r.u64();
  if (!r.ok()) {
    error = "offset table truncated";
    return false;
  }
  // A damaged offset table: the chunks are found by walking them.
  bool valid = true;
  for (uint64_t o : offsets) valid = valid && o >= r.position() && o <= data.size() - 8;
  if (!valid) {
    size_t pos = r.position();
    for (auto& o : offsets) {
      if (pos + 8 > data.size()) {
        error = "chunk data truncated";
        return false;
      }
      o = pos;
      pos += 8 + static_cast<size_t>(loadU32(&data[pos + 4]));
    }
  }
  std::vector<uint8_t> block;
  for (uint64_t offset : offsets) {
    const auto at = static_cast<size_t>(offset);
    const auto y = static_cast<int32_t>(loadU32(&data[at]));
    const uint32_t size = loadU32(&data[at + 4]);
    if (at + 8 + static_cast<size_t>(size) > data.size()) {
      error = "chunk data truncated";
      return false;
    }
    const int64_t first = static_cast<int64_t>(y) - h.data_window[1];
    if (first < 0 || first >= height || first % block_lines != 0) {
      error = "chunk with a bad line number";
      return false;
    }
    const auto lines = static_cast<size_t>(std::min<int64_t>(block_lines, height - first));
    const size_t expected = lines * bytes_per_line;
    if (!decompressBlock(data.subspan(at + 8, size), expected, h.compression, block, error)) return false;
    std::memcpy(scan.data() + static_cast<size_t>(first) * bytes_per_line, block.data(), expected);
  }
  return true;
}

// Level 0 of a tiled file into `scan`, laid out as scanlines are. Mipmap and ripmap levels past
// the first are not read (their tiles follow level 0's in the offset table).
auto readTiles(std::span<const uint8_t> data, const exr::Header& h, size_t bytes_per_line, std::vector<uint8_t>& scan,
               std::string& error) -> bool {
  const int64_t width = h.width();
  const int64_t height = h.height();
  const int64_t tw = h.tile_width, th = h.tile_height;
  const int64_t tiles_x = (width + tw - 1) / tw;
  const int64_t tiles_y = (height + th - 1) / th;
  const auto level0 = static_cast<size_t>(tiles_x * tiles_y);

  // The offset table holds every level's tiles; only level 0's count matters here, but the table
  // has to be skipped as a whole for the walk below, so count them all.
  size_t total = 0;
  {
    const auto levels = [&](int64_t size, int64_t tile) {
      int64_t n = 1;
      if (h.level_mode != 0) {
        int64_t s = size;
        while (s > 1) {
          s = h.rounding_mode == 1 ? (s + 1) / 2 : s / 2;
          ++n;
        }
      }
      (void) tile;
      return n;
    };
    const auto levelSize = [&](int64_t size, int64_t level) {
      int64_t s = size;
      for (int64_t i = 0; i < level; ++i) s = std::max<int64_t>(1, h.rounding_mode == 1 ? (s + 1) / 2 : s / 2);
      return s;
    };
    const int64_t lx = levels(width, tw), ly = levels(height, th);
    if (h.level_mode == 0) {
      total = level0;
    } else if (h.level_mode == 1) {
      for (int64_t l = 0; l < std::max(lx, ly); ++l) {
        total += static_cast<size_t>(((levelSize(width, l) + tw - 1) / tw) * ((levelSize(height, l) + th - 1) / th));
      }
    } else {
      for (int64_t y = 0; y < ly; ++y) {
        for (int64_t x = 0; x < lx; ++x) {
          total += static_cast<size_t>(((levelSize(width, x) + tw - 1) / tw) * ((levelSize(height, y) + th - 1) / th));
        }
      }
    }
  }
  if (total > data.size() / 8) {
    error = "offset table truncated";
    return false;
  }

  exr::Reader r(data);
  r.seek(h.header_end);
  std::vector<uint64_t> offsets(total);
  for (auto& o : offsets) o = r.u64();
  if (!r.ok()) {
    error = "offset table truncated";
    return false;
  }
  bool valid = true;
  for (size_t i = 0; i < level0; ++i) valid = valid && offsets[i] >= r.position() && data.size() >= 20 && offsets[i] <= data.size() - 20;
  if (!valid) {
    size_t pos = r.position();
    for (size_t i = 0; i < level0; ++i) {
      if (pos + 20 > data.size()) {
        error = "tile data truncated";
        return false;
      }
      offsets[i] = pos;
      pos += 20 + static_cast<size_t>(loadU32(&data[pos + 16]));
    }
  }

  // Bytes of one tile line, per channel, for a tile `cols` wide.
  std::vector<uint8_t> block;
  std::vector<uint8_t> done(level0, 0);
  for (size_t i = 0; i < level0; ++i) {
    const auto at = static_cast<size_t>(offsets[i]);
    const auto tx = static_cast<int32_t>(loadU32(&data[at]));
    const auto ty = static_cast<int32_t>(loadU32(&data[at + 4]));
    const auto lx = static_cast<int32_t>(loadU32(&data[at + 8]));
    const auto ly = static_cast<int32_t>(loadU32(&data[at + 12]));
    const uint32_t size = loadU32(&data[at + 16]);
    if (at + 20 + static_cast<size_t>(size) > data.size()) {
      error = "tile data truncated";
      return false;
    }
    if (lx != 0 || ly != 0 || tx < 0 || ty < 0 || tx >= tiles_x || ty >= tiles_y) {
      error = "tile with bad coordinates";
      return false;
    }
    const int64_t x0 = static_cast<int64_t>(tx) * tw, y0 = static_cast<int64_t>(ty) * th;
    const auto cols = static_cast<size_t>(std::min<int64_t>(tw, width - x0));
    const auto rows = static_cast<size_t>(std::min<int64_t>(th, height - y0));
    size_t tile_line = 0;
    for (const auto& c : h.channels) tile_line += exr::pixelSize(c.type) * cols;
    if (!decompressBlock(data.subspan(at + 20, size), tile_line * rows, h.compression, block, error)) return false;
    // Each tile line: channel planes `cols` wide; into the scanline's planes, `width` wide.
    for (size_t row = 0; row < rows; ++row) {
      const uint8_t* src = block.data() + row * tile_line;
      uint8_t* line = scan.data() + static_cast<size_t>(y0 + static_cast<int64_t>(row)) * bytes_per_line;
      size_t plane = 0;
      for (const auto& c : h.channels) {
        const size_t ps = exr::pixelSize(c.type);
        std::memcpy(line + plane + static_cast<size_t>(x0) * ps, src, cols * ps);
        src += cols * ps;
        plane += ps * static_cast<size_t>(width);
      }
    }
    done[static_cast<size_t>(ty * tiles_x + tx)] = 1;
  }
  if (std::find(done.begin(), done.end(), 0) != done.end()) {
    error = "tiles missing";
    return false;
  }
  return true;
}

} // namespace

class EXRDecoder final : public Decoder {
  Dictionary extra_;
  bool initialized_ = false;
  uint32_t width_ = 0, height_ = 0;
  OMPixelFormat format_ = OM_FORMAT_RGBA_F16;

public:
  auto configure(const DecoderOptions& options) -> OMError override {
    if (options.format.codec_id != OM_CODEC_EXR) {
      return OM_CODEC_INVALID_PARAMS;
    }
    extra_ = options.extra;
    width_ = options.format.video.width;
    height_ = options.format.video.height;
    const OMPixelFormat native =
        options.format.video.format == OM_FORMAT_RGBA_F32 ? OM_FORMAT_RGBA_F32 : OM_FORMAT_RGBA_F16;
    format_ = image::outputFormat(extra_, native);
    initialized_ = true;
    return OM_SUCCESS;
  }

  auto getInfo() -> std::optional<DecodingInfo> override {
    if (!initialized_) return std::nullopt;
    DecodingInfo info;
    info.media_type = OM_MEDIA_IMAGE;
    info.video_format = {format_, width_, height_};
    info.video_format.transfer_char = OM_TRANSFER_LINEAR;
    info.video_format.color_space = OM_COLOR_SPACE_RGB;
    info.video_format.color_range = OM_COLOR_RANGE_FULL;
    info.video_format.color_primaries = OM_PRIMARIES_BT709;
    return info;
  }

  void flush() override {}

  auto decode(const Packet& packet) -> Result<std::vector<Frame>, OMError> override {
    std::vector<Frame> frames;
    if (packet.bytes.empty()) {
      return Ok(std::move(frames)); // nothing buffered: draining gives nothing
    }
    std::span<const uint8_t> data(packet.bytes.data(), packet.bytes.size());
    exr::Header h;
    std::string error;
    if (!exr::parseHeader(data, h, error)) {
      log(OM_CATEGORY_DECODER, OM_LEVEL_WARNING, "OpenEXR: {}", error);
      return Err(OM_CODEC_DECODE_FAILED);
    }
    const auto width = static_cast<uint32_t>(h.width());
    const auto height = static_cast<uint32_t>(h.height());

    // Which channel fills which output component (the last one named for it wins); a file of
    // luma only fills R, G and B with it; one with neither colour nor luma shows its first
    // channel as grey.
    bool has_color = false, has_luma = false, all_half = true;
    for (const auto& c : h.channels) {
      has_color |= c.target >= 0 && c.target < 3;
      has_luma |= c.target == 4;
    }
    std::vector<exr::Channel> channels = h.channels;
    if (!has_color && !has_luma) channels[0].target = 4;
    size_t bytes_per_line = 0;
    std::vector<size_t> plane_offset;
    for (const auto& c : channels) {
      plane_offset.push_back(bytes_per_line);
      bytes_per_line += exr::pixelSize(c.type) * width;
      if (c.target >= 0 && c.type != exr::HALF) all_half = false;
    }
    if (static_cast<uint64_t>(bytes_per_line) * height > 0x7FFFFFFFull) {
      log(OM_CATEGORY_DECODER, OM_LEVEL_WARNING, "OpenEXR: image too large");
      return Err(OM_CODEC_DECODE_FAILED);
    }

    // The offset table has to fit in the file before a picture its header claims is allocated.
    const uint64_t blocks = h.tiled ? ((h.width() + h.tile_width - 1) / h.tile_width) * ((h.height() + h.tile_height - 1) / h.tile_height)
                                    : (h.height() + exr::linesPerBlock(h.compression) - 1) / exr::linesPerBlock(h.compression);
    if (blocks > (data.size() - h.header_end) / 8) {
      log(OM_CATEGORY_DECODER, OM_LEVEL_WARNING, "OpenEXR: offset table truncated");
      return Err(OM_CODEC_DECODE_FAILED);
    }
    std::vector<uint8_t> scan(bytes_per_line * height);
    const bool ok = h.tiled ? readTiles(data, h, bytes_per_line, scan, error)
                            : readScanlines(data, h, bytes_per_line, scan, error);
    if (!ok) {
      log(OM_CATEGORY_DECODER, OM_LEVEL_WARNING, "OpenEXR: {}", error);
      return Err(OM_CODEC_DECODE_FAILED);
    }

    // The configured format, unless the track did not say what the file holds and the caller
    // did not ask: then the file's own depth.
    OMPixelFormat format = format_;
    if (!extra_.contains(IMAGE_DEC_PIXEL_FORMAT) || !image::isRgbaOutput(format)) {
      format = all_half ? OM_FORMAT_RGBA_F16 : OM_FORMAT_RGBA_F32;
    }

    image::RgbaPictureWriter writer(format, width, height);
    for (uint32_t y = 0; y < height; ++y) {
      float* row = writer.row();
      for (uint32_t x = 0; x < width; ++x) {
        row[x * 4 + 0] = row[x * 4 + 1] = row[x * 4 + 2] = 0.0f;
        row[x * 4 + 3] = 1.0f;
      }
      const uint8_t* line = scan.data() + static_cast<size_t>(y) * bytes_per_line;
      for (size_t i = 0; i < channels.size(); ++i) {
        const exr::Channel& c = channels[i];
        if (c.target < 0 || (c.target == 4 && has_color)) continue;
        const uint8_t* plane = line + plane_offset[i];
        for (uint32_t x = 0; x < width; ++x) {
          float v;
          switch (c.type) {
            case exr::HALF: {
              const uint16_t bits = static_cast<uint16_t>(plane[static_cast<size_t>(x) * 2] | (plane[static_cast<size_t>(x) * 2 + 1] << 8));
              v = image::halfToFloat(bits);
              break;
            }
            case exr::FLOAT: v = loadF32(plane + static_cast<size_t>(x) * 4); break;
            default: v = static_cast<float>(loadU32(plane + static_cast<size_t>(x) * 4)); break;
          }
          if (c.target == 4) {
            row[x * 4 + 0] = row[x * 4 + 1] = row[x * 4 + 2] = v;
          } else {
            row[x * 4 + static_cast<size_t>(c.target)] = v;
          }
        }
      }
      writer.store(y);
    }

    Picture& pic = writer.picture();
    pic.is_keyframe = true;
    pic.transfer_char = OM_TRANSFER_LINEAR;
    pic.color_space = OM_COLOR_SPACE_RGB;
    pic.color_range = OM_COLOR_RANGE_FULL;
    pic.color_primaries = OM_PRIMARIES_BT709;
    Frame frame;
    frame.pts = packet.pts;
    frame.dts = packet.dts;
    frame.data = std::move(pic);
    frames.push_back(std::move(frame));
    return Ok(std::move(frames));
  }
};

const CodecDescriptor CODEC_EXR = {
    .codec_id = OM_CODEC_EXR,
    .type = OM_MEDIA_IMAGE,
    .name = "exr",
    .long_name = "OpenEXR (scanline and tiled; NONE, RLE, ZIPS, ZIP)",
    .vendor = "OpenMedia",
    .flags = NONE,
    .caps = CodecCaps {
        .video = VideoCodecCaps {
            .pix_fmts = {OM_FORMAT_RGBA_F16, OM_FORMAT_RGBA_F32, OM_FORMAT_RGBA64, OM_FORMAT_R8G8B8A8},
        },
    },
    .options = {
        IMAGE_DEC_PIXEL_FORMAT,
        IMAGE_ENC_CHANNELS,
        IMAGE_ENC_BIT_DEPTH,
        IMAGE_ENC_COMPRESS,
        EXR_ENC_COMPRESSION,
    },
    .decoder_factory = [] { return std::make_unique<EXRDecoder>(); },
    .encoder_factory = [] { return createEXREncoder(); },
};

} // namespace openmedia
