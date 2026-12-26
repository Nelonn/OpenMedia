// Still-image decoders: BMP row order and alpha, the TIFF layouts beyond 8-bit RGB strips, JPEG
// DCT-scaled decoding and its EXIF block, and that broken files fail cleanly (run it under ASan).
// Every codec the build leaves out is skipped, so an image-only build runs it too; there, linking
// it at all is half the test.
//
// BMP and TIFF files are written here byte by byte. The others were made with
//
//   ffmpeg -f lavfi -i testsrc=size=320x240:rate=1 -frames:v 1 -q:v 8 image_320x240.jpg
//   ffmpeg -f lavfi -i color=c=red:size=6x4 -frames:v 1 -pix_fmt rgb24 image_red_6x4.png
//   ffmpeg -f lavfi -i color=c=blue:size=6x4 -frames:v 1 image_blue_6x4.gif
//
// Exit codes: 0 pass, 1 fail.

#include <openmedia/codec_api.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/codec_registry.hpp>
#include <openmedia/format_api.hpp>
#include <openmedia/format_registry.hpp>
#include <openmedia/io.hpp>
#include <openmedia/metadata_keys.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

using namespace openmedia;

namespace {

int failures = 0;

void fail(const std::string& what) {
  std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  ++failures;
}

auto readFile(const std::string& path) -> std::vector<uint8_t> {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

CodecRegistry codecs;
FormatRegistry formats;

using RGBA = std::array<int, 4>;

struct Decoded {
  OMError error = OM_SUCCESS;
  Picture picture;
  Track track;

  auto px(uint32_t x, uint32_t y) const -> RGBA {
    const uint8_t* p = picture.planes.data[0] + static_cast<size_t>(y) * picture.planes.linesize[0] + x * 4;
    return {p[0], p[1], p[2], p[3]};
  }
};

// Demuxes and decodes the one picture in `bytes`.
auto decode(OMContainerId container, const std::vector<uint8_t>& bytes, const Dictionary& extra = {}) -> Decoded {
  Decoded out;
  const auto* format = formats.getFormat(container);
  if (!format || !format->isDemuxing()) {
    out.error = OM_FORMAT_NOT_SUPPORTED;
    return out;
  }
  auto demuxer = format->demuxer_factory();
  if (const OMError err = demuxer->open(InputStream::createMemoryStream(bytes)); err != OM_SUCCESS) {
    out.error = err;
    return out;
  }
  out.track = demuxer->tracks().at(0);
  auto packet = demuxer->readPacket();
  if (packet.isErr()) {
    out.error = packet.unwrapErr();
    return out;
  }
  auto decoder = codecs.createDecoder(out.track.format.codec_id);
  if (!decoder) {
    out.error = OM_CODEC_NOT_FOUND;
    return out;
  }
  DecoderOptions options;
  options.format = out.track.format;
  options.extra = extra;
  // Deep files (16-bit TIFF) come out at their own depth unless asked: the checks here are in
  // 8-bit codes.
  if (!options.extra.contains(IMAGE_DEC_PIXEL_FORMAT)) options.extra.setInt32(IMAGE_DEC_PIXEL_FORMAT, OM_FORMAT_R8G8B8A8);
  if (const OMError err = decoder->configure(options); err != OM_SUCCESS) {
    out.error = err;
    return out;
  }
  auto frames = decoder->decode(packet.unwrap());
  if (frames.isErr()) {
    out.error = frames.unwrapErr();
    return out;
  }
  auto list = std::move(frames).unwrap();
  if (list.size() != 1 || !std::holds_alternative<Picture>(list[0].data)) {
    out.error = OM_CODEC_DECODE_FAILED;
    return out;
  }
  out.picture = std::get<Picture>(std::move(list[0].data));
  if (out.picture.format != OM_FORMAT_R8G8B8A8) out.error = OM_CODEC_NOT_SUPPORTED;
  return out;
}

auto str(const RGBA& c) -> std::string {
  return "(" + std::to_string(c[0]) + "," + std::to_string(c[1]) + "," + std::to_string(c[2]) + "," +
         std::to_string(c[3]) + ")";
}

void expectSize(const std::string& name, const Decoded& d, uint32_t w, uint32_t h) {
  if (d.picture.width != w || d.picture.height != h) {
    fail(name + ": " + std::to_string(d.picture.width) + "x" + std::to_string(d.picture.height) + ", expected " +
         std::to_string(w) + "x" + std::to_string(h));
  }
}

// Checks every pixel against `expected` (row-major), within `tolerance` per channel.
void expectPixels(const std::string& name, const Decoded& d, uint32_t w, uint32_t h, const std::vector<RGBA>& expected,
                  int tolerance = 0) {
  if (d.error != OM_SUCCESS) {
    fail(name + ": decode failed with " + std::to_string(d.error));
    return;
  }
  expectSize(name, d, w, h);
  if (d.picture.width != w || d.picture.height != h) return;
  for (uint32_t y = 0; y < h; ++y) {
    for (uint32_t x = 0; x < w; ++x) {
      const RGBA got = d.px(x, y), want = expected[y * w + x];
      for (int c = 0; c < 4; ++c) {
        if (std::abs(got[c] - want[c]) > tolerance) {
          fail(name + ": pixel " + std::to_string(x) + "," + std::to_string(y) + " is " + str(got) + ", expected " + str(want));
          return;
        }
      }
    }
  }
}

void put16(std::vector<uint8_t>& v, uint32_t x) {
  v.push_back(static_cast<uint8_t>(x));
  v.push_back(static_cast<uint8_t>(x >> 8));
}

void put32(std::vector<uint8_t>& v, uint32_t x) {
  put16(v, x & 0xFFFF);
  put16(v, x >> 16);
}

// Corrupted and cut-short copies of a valid file must decode or fail, never crash.
void survivesDamage(const std::string& name, OMContainerId container, const std::vector<uint8_t>& file) {
  for (size_t size = 0; size < file.size(); size += std::max<size_t>(1, file.size() / 64)) {
    decode(container, std::vector<uint8_t>(file.begin(), file.begin() + static_cast<ptrdiff_t>(size)));
  }
  uint32_t seed = 12345;
  for (int round = 0; round < 300; ++round) {
    std::vector<uint8_t> copy = file;
    for (int i = 0; i < 4; ++i) {
      seed = seed * 1103515245 + 12345;
      copy[(seed >> 8) % copy.size()] = static_cast<uint8_t>(seed >> 24);
    }
    decode(container, copy);
  }
  std::printf("%s: survived damage\n", name.c_str());
}

// --- BMP --------------------------------------------------------------------------------------

struct BMPSpec {
  int32_t width = 0;
  int32_t height = 0;          // negative: rows stored top-down
  uint16_t bits = 24;
  uint32_t compression = 0;
  uint32_t header = 40;        // 40, 108 (V4) or 124 (V5)
  std::vector<uint32_t> masks; // R, G, B[, A]
  std::vector<uint32_t> palette;
  std::vector<uint8_t> pixels; // as stored, rows padded
};

auto bmp(const BMPSpec& s) -> std::vector<uint8_t> {
  std::vector<uint8_t> info;
  put32(info, s.header);
  put32(info, static_cast<uint32_t>(s.width));
  put32(info, static_cast<uint32_t>(s.height));
  put16(info, 1);
  put16(info, s.bits);
  put32(info, s.compression);
  put32(info, static_cast<uint32_t>(s.pixels.size()));
  put32(info, 2835);
  put32(info, 2835);
  put32(info, static_cast<uint32_t>(s.palette.size()));
  put32(info, 0);
  if (s.header > 40) {
    for (size_t i = 0; i < 4; ++i) put32(info, i < s.masks.size() ? s.masks[i] : 0);
    info.resize(s.header, 0);
  } else {
    for (uint32_t m : s.masks) put32(info, m);
  }
  for (uint32_t c : s.palette) put32(info, c);

  std::vector<uint8_t> file = {'B', 'M'};
  put32(file, static_cast<uint32_t>(14 + info.size() + s.pixels.size()));
  put32(file, 0);
  put32(file, static_cast<uint32_t>(14 + info.size()));
  file.insert(file.end(), info.begin(), info.end());
  file.insert(file.end(), s.pixels.begin(), s.pixels.end());
  return file;
}

void testBMP() {
  if (!codecs.hasDecoder(OM_CODEC_BMP)) return;
  const RGBA R = {255, 0, 0, 255}, G = {0, 255, 0, 255}, B = {0, 0, 255, 255}, W = {255, 255, 255, 255};

  // 24-bit, 2x2, top row red green, bottom row blue white. Rows padded from 6 to 8 bytes.
  const std::vector<uint8_t> top = {0, 0, 255, 0, 255, 0, 0, 0}, bottom = {255, 0, 0, 255, 255, 255, 0, 0};
  std::vector<uint8_t> bottom_up = bottom;
  bottom_up.insert(bottom_up.end(), top.begin(), top.end());
  std::vector<uint8_t> top_down = top;
  top_down.insert(top_down.end(), bottom.begin(), bottom.end());
  const auto bmp24 = bmp({.width = 2, .height = 2, .pixels = bottom_up});
  expectPixels("bmp 24-bit bottom-up", decode(OM_CONTAINER_BMP, bmp24), 2, 2, {R, G, B, W});
  expectPixels("bmp 24-bit top-down", decode(OM_CONTAINER_BMP, bmp({.width = 2, .height = -2, .pixels = top_down})), 2, 2,
               {R, G, B, W});

  // 32-bit BI_RGB whose fourth byte is unused: opaque, not transparent.
  expectPixels("bmp 32-bit zero alpha",
               decode(OM_CONTAINER_BMP, bmp({.width = 2, .height = 1, .bits = 32, .pixels = {0, 0, 255, 0, 255, 0, 0, 0}})),
               2, 1, {R, B});
  // ... but a real alpha channel is kept.
  expectPixels("bmp 32-bit alpha",
               decode(OM_CONTAINER_BMP, bmp({.width = 2, .height = 1, .bits = 32, .pixels = {0, 0, 255, 128, 255, 0, 0, 0}})),
               2, 1, {{255, 0, 0, 128}, {0, 0, 255, 0}});
  // V4 bitfields without an alpha mask: the spare byte is not alpha.
  expectPixels("bmp v4 no alpha mask",
               decode(OM_CONTAINER_BMP, bmp({.width = 1, .height = 1, .bits = 32, .compression = 3, .header = 108,
                                             .masks = {0xFF0000, 0xFF00, 0xFF, 0}, .pixels = {10, 20, 30, 0x7F}})),
               1, 1, {{30, 20, 10, 255}});
  // V5 bitfields with one, in an unusual order.
  expectPixels("bmp v5 alpha mask",
               decode(OM_CONTAINER_BMP, bmp({.width = 1, .height = 1, .bits = 32, .compression = 3, .header = 124,
                                             .masks = {0xFF, 0xFF00, 0xFF0000, 0xFF000000}, .pixels = {10, 20, 30, 40}})),
               1, 1, {{10, 20, 30, 40}});
  // 16-bit 5-6-5 through BI_BITFIELDS after a 40-byte header, width 3 (6 bytes, padded to 8).
  expectPixels("bmp 16-bit 565",
               decode(OM_CONTAINER_BMP, bmp({.width = 3, .height = 1, .bits = 16, .compression = 3,
                                             .masks = {0xF800, 0x07E0, 0x001F}, .pixels = {0x00, 0xF8, 0xE0, 0x07, 0x1F, 0x00, 0, 0}})),
               3, 1, {R, G, B});
  // 16-bit BI_RGB is 5-5-5.
  expectPixels("bmp 16-bit 555",
               decode(OM_CONTAINER_BMP, bmp({.width = 2, .height = 1, .bits = 16, .pixels = {0x00, 0x7C, 0xFF, 0x7F}})),
               2, 1, {R, W});

  const std::vector<uint32_t> palette = {0xFF0000, 0x00FF00, 0x0000FF, 0xFFFFFF};
  // 8-bit, width 3 padded to 4, two rows bottom-up.
  expectPixels("bmp 8-bit",
               decode(OM_CONTAINER_BMP, bmp({.width = 3, .height = 2, .bits = 8, .palette = palette,
                                             .pixels = {3, 3, 3, 0, 0, 1, 2, 0}})),
               3, 2, {R, G, B, W, W, W});
  // 4-bit, width 3: 2 bytes padded to 4.
  expectPixels("bmp 4-bit",
               decode(OM_CONTAINER_BMP, bmp({.width = 3, .height = 1, .bits = 4, .palette = palette, .pixels = {0x21, 0x30, 0, 0}})),
               3, 1, {B, G, W});
  // 1-bit, width 9: 2 bytes padded to 4.
  expectPixels("bmp 1-bit",
               decode(OM_CONTAINER_BMP, bmp({.width = 9, .height = 1, .bits = 1, .palette = {0x000000, 0xFFFFFF},
                                             .pixels = {0b10000000, 0b10000000, 0, 0}})),
               9, 1, {W, {0, 0, 0, 255}, {0, 0, 0, 255}, {0, 0, 0, 255}, {0, 0, 0, 255}, {0, 0, 0, 255}, {0, 0, 0, 255}, {0, 0, 0, 255}, W});
  // RLE8, bottom-up: the first stored row (bottom) is a run, the second an absolute run.
  expectPixels("bmp rle8",
               decode(OM_CONTAINER_BMP, bmp({.width = 3, .height = 2, .bits = 8, .compression = 1, .palette = palette,
                                             .pixels = {3, 1, 0, 0, 0, 3, 0, 1, 2, 0, 0, 1}})),
               3, 2, {R, G, B, G, G, G});

  // Pixel data cut short.
  std::vector<uint8_t> cut = bmp24;
  cut.resize(cut.size() - 3);
  if (decode(OM_CONTAINER_BMP, cut).error == OM_SUCCESS) fail("bmp truncated: decoded");
  survivesDamage("bmp 24-bit", OM_CONTAINER_BMP, bmp24);
  survivesDamage("bmp rle8", OM_CONTAINER_BMP,
                 bmp({.width = 3, .height = 2, .bits = 8, .compression = 1, .palette = palette,
                      .pixels = {3, 1, 0, 0, 0, 3, 0, 1, 2, 0, 0, 1}}));
}

// --- TIFF -------------------------------------------------------------------------------------

constexpr uint16_t SHORT = 3, LONG = 4;

struct Tag {
  uint16_t tag;
  uint16_t type;
  std::vector<uint32_t> values;
};

// Little-endian, uncompressed, IFD first so that cutting the file short cuts pixel data. `chunks`
// are the strips (or tiles); their offsets and byte counts are filled in here.
auto tiff(uint32_t width, uint32_t height, std::vector<Tag> tags, const std::vector<std::vector<uint8_t>>& chunks,
          bool tiled = false) -> std::vector<uint8_t> {
  tags.push_back({256, LONG, {width}});
  tags.push_back({257, LONG, {height}});
  tags.push_back({259, SHORT, {1}});
  std::vector<uint32_t> offsets, counts;
  for (const auto& chunk : chunks) counts.push_back(static_cast<uint32_t>(chunk.size()));
  tags.push_back({static_cast<uint16_t>(tiled ? 324 : 273), LONG, {}});
  tags.push_back({static_cast<uint16_t>(tiled ? 325 : 279), LONG, counts});
  std::sort(tags.begin(), tags.end(), [](const Tag& a, const Tag& b) { return a.tag < b.tag; });

  const auto bytes = [](const Tag& t) { return t.values.size() * (t.type == SHORT ? 2 : 4); };
  const auto offsets_tag = std::find_if(tags.begin(), tags.end(), [&](const Tag& t) { return t.tag == (tiled ? 324 : 273); });
  offsets_tag->values.assign(chunks.size(), 0);

  // header, IFD, out-of-line values, chunks
  size_t position = 8 + 2 + tags.size() * 12 + 4;
  for (const Tag& t : tags) {
    if (bytes(t) > 4) position += (bytes(t) + 1) & ~size_t {1};
  }
  for (size_t i = 0; i < chunks.size(); ++i) {
    offsets_tag->values[i] = static_cast<uint32_t>(position);
    position += (chunks[i].size() + 1) & ~size_t {1};
  }

  std::vector<uint8_t> file = {'I', 'I', 42, 0};
  put32(file, 8);
  put16(file, static_cast<uint32_t>(tags.size()));
  std::vector<uint8_t> extra;
  const size_t extra_start = 8 + 2 + tags.size() * 12 + 4;
  for (const Tag& t : tags) {
    put16(file, t.tag);
    put16(file, t.type);
    put32(file, static_cast<uint32_t>(t.values.size()));
    std::vector<uint8_t> data;
    for (uint32_t v : t.values) (t.type == SHORT ? put16 : put32)(data, v);
    if (data.size() > 4) {
      put32(file, static_cast<uint32_t>(extra_start + extra.size()));
      extra.insert(extra.end(), data.begin(), data.end());
      if (extra.size() & 1) extra.push_back(0);
    } else {
      data.resize(4, 0);
      file.insert(file.end(), data.begin(), data.end());
    }
  }
  put32(file, 0);
  file.insert(file.end(), extra.begin(), extra.end());
  for (const auto& chunk : chunks) {
    file.insert(file.end(), chunk.begin(), chunk.end());
    if (chunk.size() & 1) file.push_back(0);
  }
  return file;
}

auto strip16(const std::vector<uint16_t>& samples) -> std::vector<uint8_t> {
  std::vector<uint8_t> out;
  for (uint16_t s : samples) put16(out, s);
  return out;
}

void testTIFF() {
  if (!codecs.hasDecoder(OM_CODEC_TIFF)) return;
  constexpr uint16_t BITS = 258, PHOTOMETRIC = 262, SPP = 277, ROWS = 278, PLANAR = 284, COLORMAP = 320, EXTRA = 338;
  constexpr uint16_t SAMPLEFORMAT = 339, SUBSAMPLING = 530;

  // Gray + unassociated alpha, width 5: the layout that overflowed the old decoder.
  expectPixels("tiff gray+alpha",
               decode(OM_CONTAINER_TIFF, tiff(5, 1, {{BITS, SHORT, {8, 8}}, {PHOTOMETRIC, SHORT, {1}}, {SPP, SHORT, {2}}, {EXTRA, SHORT, {2}}},
                                              {{0, 255, 50, 128, 100, 0, 200, 64, 255, 255}})),
               5, 1, {{0, 0, 0, 255}, {50, 50, 50, 128}, {100, 100, 100, 0}, {200, 200, 200, 64}, {255, 255, 255, 255}});

  // RGBA, unassociated and associated (premultiplied: 100,50,0 at alpha 128 is 199,100,0).
  const auto rgba = [&](uint32_t extra) {
    return tiff(2, 1, {{BITS, SHORT, {8, 8, 8, 8}}, {PHOTOMETRIC, SHORT, {2}}, {SPP, SHORT, {4}}, {EXTRA, SHORT, {extra}}},
                {{100, 50, 0, 128, 10, 20, 30, 255}});
  };
  expectPixels("tiff rgba unassociated", decode(OM_CONTAINER_TIFF, rgba(2)), 2, 1, {{100, 50, 0, 128}, {10, 20, 30, 255}});
  expectPixels("tiff rgba associated", decode(OM_CONTAINER_TIFF, rgba(1)), 2, 1, {{199, 100, 0, 128}, {10, 20, 30, 255}}, 1);

  // Palette: 4-bit, width 3 (rows padded to 2 bytes), 16-bit colormap entries.
  std::vector<uint32_t> colormap(48, 0);
  colormap[1] = 0xFFFF;           // index 1: red
  colormap[16 + 2] = 0xFFFF;      // index 2: green
  colormap[32 + 3] = 0x8080;      // index 3: half blue
  expectPixels("tiff palette 4-bit",
               decode(OM_CONTAINER_TIFF, tiff(3, 2, {{BITS, SHORT, {4}}, {PHOTOMETRIC, SHORT, {3}}, {SPP, SHORT, {1}}, {COLORMAP, SHORT, colormap}},
                                              {{0x12, 0x30, 0x00, 0x10}})),
               3, 2, {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 128, 255}, {0, 0, 0, 255}, {0, 0, 0, 255}, {255, 0, 0, 255}});
  std::vector<uint32_t> colormap8(768, 0);
  colormap8[200] = 0xFFFF;
  colormap8[256 + 200] = 0x4000;
  expectPixels("tiff palette 8-bit",
               decode(OM_CONTAINER_TIFF, tiff(2, 1, {{BITS, SHORT, {8}}, {PHOTOMETRIC, SHORT, {3}}, {SPP, SHORT, {1}}, {COLORMAP, SHORT, colormap8}},
                                              {{200, 0}})),
               2, 1, {{255, 64, 0, 255}, {0, 0, 0, 255}});

  // Bilevel, width 10 (2 bytes a row): WhiteIsZero and BlackIsZero.
  const RGBA K = {0, 0, 0, 255}, Wh = {255, 255, 255, 255};
  expectPixels("tiff bilevel white-is-zero",
               decode(OM_CONTAINER_TIFF, tiff(10, 1, {{BITS, SHORT, {1}}, {PHOTOMETRIC, SHORT, {0}}}, {{0b10100000, 0b01000000}})),
               10, 1, {K, Wh, K, Wh, Wh, Wh, Wh, Wh, Wh, K});
  expectPixels("tiff bilevel black-is-zero",
               decode(OM_CONTAINER_TIFF, tiff(10, 1, {{BITS, SHORT, {1}}, {PHOTOMETRIC, SHORT, {1}}}, {{0b10100000, 0b01000000}})),
               10, 1, {Wh, K, Wh, K, K, K, K, K, K, Wh});

  // 16-bit samples scaled to 8.
  expectPixels("tiff rgb 16-bit",
               decode(OM_CONTAINER_TIFF, tiff(2, 1, {{BITS, SHORT, {16, 16, 16}}, {PHOTOMETRIC, SHORT, {2}}, {SPP, SHORT, {3}}},
                                              {strip16({0xFFFF, 0x8000, 0x0000, 0x0101, 0x4040, 0xFEFE})})),
               2, 1, {{255, 128, 0, 255}, {1, 64, 254, 255}}, 1);
  expectPixels("tiff gray 16-bit",
               decode(OM_CONTAINER_TIFF, tiff(2, 1, {{BITS, SHORT, {16}}, {PHOTOMETRIC, SHORT, {1}}}, {strip16({0xFFFF, 0x2020})})),
               2, 1, {Wh, {32, 32, 32, 255}}, 1);

  // Several strips; planar RGB.
  expectPixels("tiff strips",
               decode(OM_CONTAINER_TIFF, tiff(1, 3, {{BITS, SHORT, {8}}, {PHOTOMETRIC, SHORT, {1}}, {ROWS, SHORT, {2}}}, {{10, 20}, {30}})),
               1, 3, {{10, 10, 10, 255}, {20, 20, 20, 255}, {30, 30, 30, 255}});
  expectPixels("tiff planar rgb",
               decode(OM_CONTAINER_TIFF, tiff(2, 1, {{BITS, SHORT, {8, 8, 8}}, {PHOTOMETRIC, SHORT, {2}}, {SPP, SHORT, {3}}, {PLANAR, SHORT, {2}}},
                                              {{1, 2}, {3, 4}, {5, 6}})),
               2, 1, {{1, 3, 5, 255}, {2, 4, 6, 255}});

  // Tiles: 20x18 gray in 16x16 tiles, pixel value x + 10 * y.
  {
    std::vector<std::vector<uint8_t>> tiles;
    for (uint32_t ty = 0; ty < 18; ty += 16) {
      for (uint32_t tx = 0; tx < 20; tx += 16) {
        std::vector<uint8_t> tile(16 * 16, 0);
        for (uint32_t y = 0; y < 16; ++y) {
          for (uint32_t x = 0; x < 16; ++x) tile[y * 16 + x] = static_cast<uint8_t>((tx + x) + 10 * (ty + y));
        }
        tiles.push_back(tile);
      }
    }
    std::vector<RGBA> expected;
    for (int y = 0; y < 18; ++y) {
      for (int x = 0; x < 20; ++x) {
        const int v = (x + 10 * y) & 0xFF;
        expected.push_back({v, v, v, 255});
      }
    }
    const auto tiled = tiff(20, 18, {{BITS, SHORT, {8}}, {PHOTOMETRIC, SHORT, {1}}, {322, LONG, {16}}, {323, LONG, {16}}}, tiles, true);
    expectPixels("tiff tiles", decode(OM_CONTAINER_TIFF, tiled), 20, 18, expected);
    survivesDamage("tiff tiles", OM_CONTAINER_TIFF, tiled);
  }

  // YCbCr 4:2:0 goes through libtiff's RGBA converter: mid gray stays mid gray.
  expectPixels("tiff ycbcr 4:2:0",
               decode(OM_CONTAINER_TIFF, tiff(2, 2, {{BITS, SHORT, {8, 8, 8}}, {PHOTOMETRIC, SHORT, {6}}, {SPP, SHORT, {3}}, {SUBSAMPLING, SHORT, {2, 2}}},
                                              {{128, 128, 128, 128, 128, 128}})),
               2, 2, {{128, 128, 128, 255}, {128, 128, 128, 255}, {128, 128, 128, 255}, {128, 128, 128, 255}}, 3);

  // Floating-point samples (1.0f), asked for in 8 bits (tiff_codec checks the float output).
  expectPixels("tiff float",
               decode(OM_CONTAINER_TIFF, tiff(1, 1, {{BITS, SHORT, {32}}, {PHOTOMETRIC, SHORT, {1}}, {SAMPLEFORMAT, SHORT, {3}}}, {{0, 0, 0x80, 0x3F}})),
               1, 1, {Wh});

  // Strip data cut short must fail; so must a strip that claims more than the file holds.
  const auto rgb = tiff(4, 4, {{BITS, SHORT, {8, 8, 8}}, {PHOTOMETRIC, SHORT, {2}}, {SPP, SHORT, {3}}}, {std::vector<uint8_t>(48, 77)});
  std::vector<uint8_t> cut = rgb;
  cut.resize(cut.size() - 10);
  if (decode(OM_CONTAINER_TIFF, cut).error == OM_SUCCESS) fail("tiff truncated: decoded");
  survivesDamage("tiff rgb", OM_CONTAINER_TIFF, rgb);
  survivesDamage("tiff gray+alpha", OM_CONTAINER_TIFF,
                 tiff(5, 3, {{BITS, SHORT, {8, 8}}, {PHOTOMETRIC, SHORT, {1}}, {SPP, SHORT, {2}}, {EXTRA, SHORT, {2}}},
                      {std::vector<uint8_t>(30, 99)}));
  survivesDamage("tiff palette", OM_CONTAINER_TIFF,
                 tiff(3, 2, {{BITS, SHORT, {4}}, {PHOTOMETRIC, SHORT, {3}}, {SPP, SHORT, {1}}, {COLORMAP, SHORT, colormap}},
                      {{0x12, 0x30, 0x00, 0x10}}));
}

// --- JPEG -------------------------------------------------------------------------------------

void testJPEG(const std::string& dir) {
  if (!codecs.hasDecoder(OM_CODEC_JPEG)) return;
  const auto jpeg = readFile(dir + "image_320x240.jpg");

  const auto scaled = [&](int32_t w, int32_t h) {
    Dictionary extra;
    if (w) extra.setInt32(IMAGE_DEC_MIN_WIDTH, w);
    if (h) extra.setInt32(IMAGE_DEC_MIN_HEIGHT, h);
    return decode(OM_CONTAINER_JPEG, jpeg, extra);
  };
  const Decoded full = decode(OM_CONTAINER_JPEG, jpeg);
  if (full.error != OM_SUCCESS) fail("jpeg: decode failed");
  expectSize("jpeg full", full, 320, 240);
  expectSize("jpeg min 40x30", scaled(40, 30), 40, 30);
  expectSize("jpeg min 1x1", scaled(1, 1), 40, 30);
  expectSize("jpeg min width 41", scaled(41, 0), 80, 60);
  expectSize("jpeg min height 61", scaled(0, 61), 160, 120);
  expectSize("jpeg min 161x10", scaled(161, 10), 320, 240);
  expectSize("jpeg min larger than image", scaled(1000, 1000), 320, 240);
  // A scaled picture is the same picture: each pixel of the 1/8 decode is close to the mean of the
  // 8x8 block it stands for, on average over the whole image.
  const Decoded eighth = scaled(40, 30);
  if (eighth.error == OM_SUCCESS && full.error == OM_SUCCESS && eighth.picture.width == 40) {
    long error = 0;
    for (uint32_t y = 0; y < 30; ++y) {
      for (uint32_t x = 0; x < 40; ++x) {
        for (int c = 0; c < 3; ++c) {
          int sum = 0;
          for (uint32_t i = 0; i < 64; ++i) sum += full.px(x * 8 + i % 8, y * 8 + i / 8)[c];
          error += std::abs(eighth.px(x, y)[c] - sum / 64);
        }
      }
    }
    if (error / (40 * 30 * 3) > 6) fail("jpeg 1/8: mean error " + std::to_string(error / (40 * 30 * 3)));
  }

  // APP1 Exif in front of everything else: the TIFF block after "Exif\0\0" is the track's EXIF.
  const std::vector<uint8_t> block = {'I', 'I', 42, 0, 8, 0, 0, 0, 1, 0, 0x12, 0x01, 3, 0, 1, 0, 0, 0, 6, 0, 0, 0, 0, 0, 0, 0};
  std::vector<uint8_t> app1 = {0xFF, 0xE1, 0, static_cast<uint8_t>(2 + 6 + block.size()), 'E', 'x', 'i', 'f', 0, 0};
  app1.insert(app1.end(), block.begin(), block.end());
  std::vector<uint8_t> with_exif = jpeg;
  with_exif.insert(with_exif.begin() + 2, app1.begin(), app1.end());
  const Decoded exif = decode(OM_CONTAINER_JPEG, with_exif);
  const Value* value = exif.track.metadata.get(EXIF);
  const auto binary = value ? value->getBinary() : std::nullopt;
  if (!binary || !std::equal(binary->begin(), binary->end(), block.begin(), block.end())) fail("jpeg: EXIF block missing");
  expectSize("jpeg with exif", exif, 320, 240);

  survivesDamage("jpeg", OM_CONTAINER_JPEG, jpeg);
}

// --- PNG and GIF: present in the image-only build -----------------------------------------------

void testPNGAndGIF(const std::string& dir) {
  if (codecs.hasDecoder(OM_CODEC_PNG)) {
    const Decoded png = decode(OM_CONTAINER_PNG, readFile(dir + "image_red_6x4.png"));
    std::vector<RGBA> red(24, RGBA {255, 0, 0, 255});
    expectPixels("png", png, 6, 4, red, 8);
  }
  if (codecs.hasDecoder(OM_CODEC_GIF)) {
    const Decoded gif = decode(OM_CONTAINER_GIF, readFile(dir + "image_blue_6x4.gif"));
    if (gif.error != OM_SUCCESS) {
      fail("gif: decode failed");
    } else {
      expectSize("gif", gif, 6, 4);
      const RGBA p = gif.px(3, 2);
      if (p[0] > 40 || p[1] > 40 || p[2] < 128 || p[3] != 255) fail("gif: pixel is " + str(p));
    }
  }
}

} // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s tests/data\n", argv[0]);
    return 1;
  }
  const std::string dir = std::string(argv[1]) + "/";
  registerBuiltInCodecs(&codecs);
  registerBuiltInFormats(&formats);

  testBMP();
  testTIFF();
  testJPEG(dir);
  testPNGAndGIF(dir);

  if (failures) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::printf("ok\n");
  return 0;
}
