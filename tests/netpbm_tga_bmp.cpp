// Netpbm (PGM, PPM), PFM, TGA and BMP written by OpenMedia's encoders and muxers and read back by
// its demuxers and decoders: every layout, depth, byte order and compression, alpha, detection by
// content (and TGA's by extension), the formats found by extension, and damaged input failing
// cleanly (run it under ASan). Pictures are made here; nothing comes from tests/data.
//
// Exit codes: 0 pass, 1 fail.

#include <openmedia/codec_api.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/codec_registry.hpp>
#include <openmedia/format_api.hpp>
#include <openmedia/format_detector.hpp>
#include <openmedia/format_registry.hpp>
#include <openmedia/io.hpp>
#include <openmedia/metadata_keys.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace openmedia;

namespace {

int failures = 0;

void fail(const std::string& what) {
  std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  ++failures;
}

void check(bool ok, const std::string& what) {
  if (!ok) fail(what);
}

CodecRegistry codecs;
FormatRegistry formats;
FormatDetector detector;

// Collects what a muxer writes.
class MemoryOutput final : public OutputStream {
public:
  std::vector<uint8_t>* out;
  int64_t pos = 0;
  explicit MemoryOutput(std::vector<uint8_t>* o)
      : out(o) {}
  auto write(std::span<const uint8_t> data) -> size_t override {
    if (out->size() < static_cast<size_t>(pos) + data.size()) out->resize(static_cast<size_t>(pos) + data.size());
    std::memcpy(out->data() + pos, data.data(), data.size());
    pos += static_cast<int64_t>(data.size());
    return data.size();
  }
  auto tell() const -> int64_t override { return pos; }
  auto isValid() const -> bool override { return true; }
  auto canSeek() const -> bool override { return true; }
  auto seek(int64_t p, Whence whence) -> bool override {
    pos = whence == Whence::BEG ? p : whence == Whence::CUR ? pos + p : static_cast<int64_t>(out->size()) + p;
    return true;
  }
  auto flush() -> bool override { return true; }
};

// A test picture of floats (RGBA), stored as `format`.
struct Image {
  uint32_t w = 0, h = 0;
  std::vector<float> px; // RGBA

  auto at(uint32_t x, uint32_t y) const -> const float* { return &px[(static_cast<size_t>(y) * w + x) * 4]; }
};

auto pattern(uint32_t w, uint32_t h, bool alpha, bool hdr = false) -> Image {
  Image img;
  img.w = w;
  img.h = h;
  img.px.resize(static_cast<size_t>(w) * h * 4);
  for (uint32_t y = 0; y < h; ++y) {
    for (uint32_t x = 0; x < w; ++x) {
      float* p = &img.px[(static_cast<size_t>(y) * w + x) * 4];
      p[0] = static_cast<float>(x) / static_cast<float>(w - 1);
      p[1] = static_cast<float>(y) / static_cast<float>(h - 1);
      p[2] = static_cast<float>((x * 7 + y * 3) % 11) / 10.0f;
      p[3] = alpha ? static_cast<float>((x + y) % 5) / 4.0f : 1.0f;
      if (hdr) {
        p[0] *= 6.5f;         // above 1
        p[2] = p[2] - 0.25f;  // below 0
      }
      // Runs for RLE: the right half of every other row is one colour.
      if ((y % 2) == 0 && x >= w / 2) {
        p[0] = 0.2f, p[1] = 0.4f, p[2] = 0.6f;
        if (alpha) p[3] = 0.5f;
      }
    }
  }
  return img;
}

auto quant(float v, float max) -> uint32_t {
  if (!(v > 0.0f)) return 0;
  if (v >= 1.0f) return static_cast<uint32_t>(max);
  return static_cast<uint32_t>(v * max + 0.5f);
}

auto toPicture(const Image& img, OMPixelFormat format) -> Picture {
  Picture pic(format, img.w, img.h);
  for (uint32_t y = 0; y < img.h; ++y) {
    uint8_t* row = pic.planes.data[0] + static_cast<size_t>(y) * pic.planes.linesize[0];
    for (uint32_t x = 0; x < img.w; ++x) {
      const float* p = img.at(x, y);
      for (int c = 0; c < 4; ++c) {
        if (format == OM_FORMAT_R8G8B8A8) {
          row[x * 4 + c] = static_cast<uint8_t>(quant(p[c], 255.0f));
        } else if (format == OM_FORMAT_RGBA64) {
          const auto v = static_cast<uint16_t>(quant(p[c], 65535.0f));
          std::memcpy(row + (x * 4 + c) * 2, &v, 2);
        } else if (format == OM_FORMAT_RGBA_F32) {
          std::memcpy(row + (x * 4 + c) * 4, &p[c], 4);
        }
      }
    }
  }
  return pic;
}

// Encodes one picture with the codec and muxes it into its container.
auto write(OMCodecId codec, OMContainerId container, const Picture& pic, const Dictionary& extra,
           OMError* error = nullptr) -> std::vector<uint8_t> {
  std::vector<uint8_t> file;
  auto encoder = codecs.createEncoder(codec);
  if (!encoder) {
    fail("no encoder");
    return file;
  }
  EncoderOptions o;
  o.format.type = OM_MEDIA_IMAGE;
  o.format.codec_id = codec;
  o.video_format = {};
  o.video_format.format = pic.format;
  o.video_format.width = pic.width;
  o.video_format.height = pic.height;
  o.extra = extra;
  if (OMError e = encoder->configure(o); e != OM_SUCCESS) {
    if (error) *error = e;
    else fail("encoder refused its settings");
    return file;
  }
  Frame frame;
  frame.data = pic;
  auto packets = encoder->encode(frame);
  if (packets.isErr() || packets.unwrap().size() != 1) {
    if (error) *error = packets.isErr() ? packets.unwrapErr() : OM_CODEC_ENCODE_FAILED;
    else fail("encode failed");
    return file;
  }
  auto muxer = formats.createEncoder(container);
  if (!muxer) {
    fail("no muxer");
    return file;
  }
  muxer->open(std::make_unique<MemoryOutput>(&file));
  Track track;
  track.format = o.format;
  track.format.video.width = pic.width;
  track.format.video.height = pic.height;
  check(muxer->addTrack(track) == 0, "addTrack");
  check(muxer->writePacket(packets.unwrap()[0]) == OM_SUCCESS, "writePacket");
  check(muxer->finalize() == OM_SUCCESS, "finalize");
  return file;
}

struct Decoded {
  OMError error = OM_SUCCESS;
  Picture picture;
  Track track;
  std::vector<float> rgba; // the picture's samples as floats
};

auto read(OMContainerId container, const std::vector<uint8_t>& bytes, OMPixelFormat ask = OM_FORMAT_UNKNOWN)
    -> Decoded {
  Decoded out;
  const auto* format = formats.getFormat(container);
  if (!format) {
    out.error = OM_FORMAT_NOT_SUPPORTED;
    return out;
  }
  auto demuxer = format->demuxer_factory();
  if (OMError err = demuxer->open(InputStream::createMemoryStream(bytes)); err != OM_SUCCESS) {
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
  DecoderOptions options;
  options.format = out.track.format;
  if (ask != OM_FORMAT_UNKNOWN) options.extra.setInt32(IMAGE_DEC_PIXEL_FORMAT, static_cast<int32_t>(ask));
  if (OMError err = decoder->configure(options); err != OM_SUCCESS) {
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
  const Picture& p = out.picture;
  out.rgba.resize(static_cast<size_t>(p.width) * p.height * 4);
  for (uint32_t y = 0; y < p.height; ++y) {
    const uint8_t* row = p.planes.data[0] + static_cast<size_t>(y) * p.planes.linesize[0];
    for (size_t i = 0; i < static_cast<size_t>(p.width) * 4; ++i) {
      float v = 0.0f;
      if (p.format == OM_FORMAT_R8G8B8A8) {
        v = static_cast<float>(row[i]) / 255.0f;
      } else if (p.format == OM_FORMAT_RGBA64) {
        uint16_t s;
        std::memcpy(&s, row + i * 2, 2);
        v = static_cast<float>(s) / 65535.0f;
      } else if (p.format == OM_FORMAT_RGBA_F32) {
        std::memcpy(&v, row + i * 4, 4);
      } else {
        out.error = OM_CODEC_NOT_SUPPORTED;
      }
      out.rgba[static_cast<size_t>(y) * p.width * 4 + i] = v;
    }
  }
  return out;
}

auto luma(const float* p) -> float {
  return 0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2];
}

// Compares decoded samples with what the source should have become: `expect(src, c)` gives channel
// c of the pixel; within `tol`.
template <class F>
void expectImage(const std::string& name, const Decoded& d, const Image& src, F expect, float tol) {
  if (d.error != OM_SUCCESS) {
    fail(name + ": read failed with " + std::to_string(d.error));
    return;
  }
  if (d.picture.width != src.w || d.picture.height != src.h) {
    fail(name + ": wrong size");
    return;
  }
  for (uint32_t y = 0; y < src.h; ++y) {
    for (uint32_t x = 0; x < src.w; ++x) {
      for (int c = 0; c < 4; ++c) {
        const float want = expect(src.at(x, y), c);
        const float got = d.rgba[(static_cast<size_t>(y) * src.w + x) * 4 + c];
        if (!(std::fabs(got - want) <= tol)) {
          fail(name + ": pixel " + std::to_string(x) + "," + std::to_string(y) + " channel " + std::to_string(c) +
               " is " + std::to_string(got) + ", expected " + std::to_string(want));
          return;
        }
      }
    }
  }
}

auto exact8 = [](float v) { return static_cast<float>(quant(v, 255.0f)) / 255.0f; };
auto exact16 = [](float v) { return static_cast<float>(quant(v, 65535.0f)) / 65535.0f; };

// Cut-short and corrupted copies must decode or fail, never crash.
void survivesDamage(const std::string& name, OMContainerId container, const std::vector<uint8_t>& file) {
  for (size_t size = 0; size < file.size(); size += std::max<size_t>(1, file.size() / 64)) {
    const Decoded d = read(container, std::vector<uint8_t>(file.begin(), file.begin() + static_cast<ptrdiff_t>(size)));
    if (size + 1 < file.size() / 2 && d.error == OM_SUCCESS) fail(name + ": a file cut to " + std::to_string(size) + " bytes decoded");
  }
  uint32_t seed = 4242;
  for (int round = 0; round < 300; ++round) {
    std::vector<uint8_t> copy = file;
    for (int i = 0; i < 4; ++i) {
      seed = seed * 1103515245 + 12345;
      copy[(seed >> 8) % copy.size()] = static_cast<uint8_t>(seed >> 24);
    }
    read(container, copy);
  }
}

auto text(const std::vector<uint8_t>& file, size_t n) -> std::string {
  return std::string(file.begin(), file.begin() + static_cast<ptrdiff_t>(std::min(n, file.size())));
}

// --- PNM ------------------------------------------------------------------------------------------

void netpbm() {
  const Image img = pattern(13, 7, false);
  const Picture p8 = toPicture(img, OM_FORMAT_R8G8B8A8);
  const Picture p16 = toPicture(img, OM_FORMAT_RGBA64);

  // 8-bit PPM from an 8-bit picture (the default depth), binary.
  auto ppm = write(OM_CODEC_PNM, OM_CONTAINER_PNM, p8, {});
  check(text(ppm, 3) == "P6\n", "PPM: P6 header");
  check(detector.detect(ppm).container == OM_CONTAINER_PNM, "PPM detected by content");
  Decoded d = read(OM_CONTAINER_PNM, ppm);
  check(d.picture.format == OM_FORMAT_R8G8B8A8, "PPM 8-bit decodes R8G8B8A8");
  check(d.track.metadata.getInt32(IMAGE_CHANNELS) == 3 && d.track.metadata.getInt32(IMAGE_BIT_DEPTH) == 8, "PPM metadata");
  expectImage("PPM 8", d, img, [](const float* s, int c) { return c == 3 ? 1.0f : exact8(s[c]); }, 1e-6f);

  // 16-bit from a deep picture (the default), and asked for explicitly.
  auto ppm16 = write(OM_CODEC_PNM, OM_CONTAINER_PNM, p16, {});
  d = read(OM_CONTAINER_PNM, ppm16);
  check(d.picture.format == OM_FORMAT_RGBA64, "PPM 16-bit decodes RGBA64");
  check(d.track.metadata.getInt32(IMAGE_BIT_DEPTH) == 16, "PPM 16 metadata");
  expectImage("PPM 16", d, img, [](const float* s, int c) { return c == 3 ? 1.0f : exact16(s[c]); }, 1e-6f);
  Dictionary bits8;
  bits8.setInt32(IMAGE_ENC_BIT_DEPTH, 8);
  check(text(write(OM_CODEC_PNM, OM_CONTAINER_PNM, p16, bits8), 13).find("255") != std::string::npos, "PPM: bit_depth 8 writes maxval 255");

  // Asked for floats.
  d = read(OM_CONTAINER_PNM, ppm16, OM_FORMAT_RGBA_F32);
  check(d.picture.format == OM_FORMAT_RGBA_F32, "PPM: IMAGE_DEC_PIXEL_FORMAT F32 honoured");
  expectImage("PPM 16 as float", d, img, [](const float* s, int c) { return c == 3 ? 1.0f : exact16(s[c]); }, 1e-6f);

  // ASCII.
  Dictionary ascii;
  ascii.setBool(PNM_ENC_ASCII, true);
  auto p3 = write(OM_CODEC_PNM, OM_CONTAINER_PNM, p16, ascii);
  check(text(p3, 3) == "P3\n", "PPM: P3 header");
  expectImage("PPM ascii", read(OM_CONTAINER_PNM, p3), img, [](const float* s, int c) { return c == 3 ? 1.0f : exact16(s[c]); },
              1e-6f);

  // PGM: Rec. 709 luma.
  Dictionary grey;
  grey.setInt32(IMAGE_ENC_CHANNELS, 1);
  auto pgm = write(OM_CODEC_PNM, OM_CONTAINER_PNM, p16, grey);
  check(text(pgm, 3) == "P5\n", "PGM: P5 header");
  d = read(OM_CONTAINER_PNM, pgm);
  check(d.track.metadata.getInt32(IMAGE_CHANNELS) == 1, "PGM channels");
  // The luma of the 16-bit codes, quantised again.
  expectImage("PGM luma", d, img,
              [](const float* s, int c) {
                const float q[3] = {exact16(s[0]), exact16(s[1]), exact16(s[2])};
                return c == 3 ? 1.0f : exact16(luma(q));
              },
              1.5f / 65535.0f);
  grey.setBool(PNM_ENC_ASCII, true);
  check(text(write(OM_CODEC_PNM, OM_CONTAINER_PNM, p8, grey), 3) == "P2\n", "PGM: P2 header");

  // A hand-made file: comments, an odd maxval, ASCII grey.
  const std::string hand = "P2\n# a comment\n3 2 # inline\n1000\n0 500 1000\n1000 250\n  0\n";
  d = read(OM_CONTAINER_PNM, std::vector<uint8_t>(hand.begin(), hand.end()));
  check(d.error == OM_SUCCESS && d.picture.format == OM_FORMAT_RGBA64, "hand PGM, maxval 1000");
  if (d.error == OM_SUCCESS) {
    check(std::fabs(d.rgba[4] - 0.5f) < 1e-4f && std::fabs(d.rgba[4 * 4] - 0.25f) < 1e-4f, "hand PGM samples");
    check(d.track.metadata.getInt32(IMAGE_BIT_DEPTH) == 10, "maxval 1000 is 10 bits");
  }
  const std::string bad = "P2\n3 2\n255\n0 1 2\n3 4 300\n";
  check(read(OM_CONTAINER_PNM, std::vector<uint8_t>(bad.begin(), bad.end())).error != OM_SUCCESS, "sample above maxval refused");

  survivesDamage("PPM", OM_CONTAINER_PNM, ppm16);
  survivesDamage("PGM ascii", OM_CONTAINER_PNM, p3);
  std::printf("PNM: ok\n");
}

// --- PFM ------------------------------------------------------------------------------------------

void pfm() {
  const Image img = pattern(9, 6, false, true);
  const Picture pf = toPicture(img, OM_FORMAT_RGBA_F32);
  for (bool big : {false, true}) {
    Dictionary e;
    if (big) e.setBool(IMAGE_ENC_BIG_ENDIAN, true);
    auto file = write(OM_CODEC_PFM, OM_CONTAINER_PFM, pf, e);
    const std::string name = big ? "PFM big-endian" : "PFM little-endian";
    check(text(file, 3) == "PF\n", name + ": PF header");
    check(text(file, 20).find(big ? "\n1.0\n" : "\n-1.0\n") != std::string::npos, name + ": scale sign");
    check(detector.detect(file).container == OM_CONTAINER_PFM, name + ": detected by content");
    Decoded d = read(OM_CONTAINER_PFM, file);
    check(d.picture.format == OM_FORMAT_RGBA_F32, name + ": RGBA_F32");
    check(d.track.metadata.getBool(IMAGE_FLOAT) && d.track.metadata.getBool(IMAGE_BIG_ENDIAN) == big, name + ": metadata");
    check(d.track.format.video.transfer_char == OM_TRANSFER_LINEAR, name + ": linear");
    expectImage(name, d, img, [](const float* s, int c) { return c == 3 ? 1.0f : s[c]; }, 0.0f);
    survivesDamage(name, OM_CONTAINER_PFM, file);
  }
  Dictionary grey;
  grey.setInt32(IMAGE_ENC_CHANNELS, 1);
  auto pfg = write(OM_CODEC_PFM, OM_CONTAINER_PFM, pf, grey);
  check(text(pfg, 3) == "Pf\n", "PFM grey: Pf header");
  expectImage("PFM grey", read(OM_CONTAINER_PFM, pfg), img, [](const float* s, int c) { return c == 3 ? 1.0f : luma(s); }, 1e-6f);
  // Asked for halves: values above 1 survive.
  Decoded h = read(OM_CONTAINER_PFM, pfg, OM_FORMAT_RGBA_F16);
  check(h.picture.format == OM_FORMAT_RGBA_F16 && h.picture.width == img.w, "PFM as RGBA_F16");
  std::printf("PFM: ok\n");
}

// --- TGA ------------------------------------------------------------------------------------------

void tga() {
  const Image opaque = pattern(37, 9, false);
  const Image alpha = pattern(37, 9, true);
  for (bool rle : {true, false}) {
    Dictionary e;
    if (!rle) e.setBool(IMAGE_ENC_COMPRESS, false);
    const std::string kind = rle ? "RLE" : "raw";

    // Alpha decides the default layout.
    auto f32 = write(OM_CODEC_TGA, OM_CONTAINER_TGA, toPicture(alpha, OM_FORMAT_R8G8B8A8), e);
    check(f32.size() > 18 && f32[2] == (rle ? 10 : 2) && f32[16] == 32 && f32[17] == (8 | 0x20), "TGA " + kind + " 32: header");
    check(text(std::vector<uint8_t>(f32.end() - 18, f32.end()), 17) == "TRUEVISION-XFILE.", "TGA footer");
    Decoded d = read(OM_CONTAINER_TGA, f32);
    check(d.track.metadata.getInt32(IMAGE_CHANNELS) == 4, "TGA 32 channels");
    expectImage("TGA " + kind + " 32", d, alpha, [](const float* s, int c) { return exact8(s[c]); }, 1e-6f);

    auto f24 = write(OM_CODEC_TGA, OM_CONTAINER_TGA, toPicture(opaque, OM_FORMAT_RGBA64), e);
    check(f24.size() > 18 && f24[16] == 24, "TGA " + kind + " 24: header");
    expectImage("TGA " + kind + " 24", read(OM_CONTAINER_TGA, f24), opaque,
                [](const float* s, int c) { return c == 3 ? 1.0f : exact8(exact16(s[c])); }, 1e-6f);

    // Asked for 3 channels from a transparent picture: alpha dropped.
    Dictionary three = e;
    three.setInt32(IMAGE_ENC_CHANNELS, 3);
    expectImage("TGA " + kind + " 3 of 4", read(OM_CONTAINER_TGA, write(OM_CODEC_TGA, OM_CONTAINER_TGA, toPicture(alpha, OM_FORMAT_R8G8B8A8), three)),
                alpha, [](const float* s, int c) { return c == 3 ? 1.0f : exact8(s[c]); }, 1e-6f);

    Dictionary grey = e;
    grey.setInt32(IMAGE_ENC_CHANNELS, 1);
    auto f8 = write(OM_CODEC_TGA, OM_CONTAINER_TGA, toPicture(opaque, OM_FORMAT_R8G8B8A8), grey);
    check(f8.size() > 18 && f8[2] == (rle ? 11 : 3) && f8[16] == 8, "TGA " + kind + " grey: header");
    expectImage("TGA " + kind + " grey", read(OM_CONTAINER_TGA, f8), opaque,
                [](const float* s, int c) {
                  const float q[3] = {exact8(s[0]), exact8(s[1]), exact8(s[2])};
                  return c == 3 ? 1.0f : exact8(luma(q));
                },
                1.5f / 255.0f);
    survivesDamage("TGA " + kind, OM_CONTAINER_TGA, f32);
  }

  // No signature: found by extension only, and only when the header is plausible.
  auto file = write(OM_CODEC_TGA, OM_CONTAINER_TGA, toPicture(alpha, OM_FORMAT_R8G8B8A8), {});
  check(detector.detect(file).isUnknown(), "TGA not detected by content");
  check(detector.detect(file, "/a/b/shot.0001.TGA").container == OM_CONTAINER_TGA, "TGA detected by extension");
  check(detector.detect(file, "shot.dat").isUnknown(), "TGA not taken under another extension");
  std::vector<uint8_t> junk(64, 0x55);
  check(detector.detect(junk, "junk.tga").isUnknown(), "an implausible .tga is not a TGA");

  // A bottom-up, colour-mapped file made by hand (2x2, 16-bit map entries).
  std::vector<uint8_t> cm = {0, 1, 1, 0, 0, 2, 0, 24, 0, 0, 0, 0, 2, 0, 2, 0, 8, 0};
  const uint8_t map[6] = {0, 0, 255, 255, 0, 0}; // BGR: red, blue
  cm.insert(cm.end(), map, map + 6);
  const uint8_t idx[4] = {0, 1, 1, 0}; // bottom row first
  cm.insert(cm.end(), idx, idx + 4);
  Decoded d = read(OM_CONTAINER_TGA, cm);
  check(d.error == OM_SUCCESS, "hand TGA colour map decodes");
  if (d.error == OM_SUCCESS) {
    // Top row is the file's second row: blue, red.
    check(d.rgba[2] == 1.0f && d.rgba[4] == 1.0f && d.rgba[8] == 1.0f, "hand TGA colour map, bottom-up");
  }
  std::printf("TGA: ok\n");
}

// --- BMP ------------------------------------------------------------------------------------------

void bmp() {
  const Image opaque = pattern(11, 5, false);
  const Image alpha = pattern(11, 5, true);
  auto f24 = write(OM_CODEC_BMP, OM_CONTAINER_BMP, toPicture(opaque, OM_FORMAT_RGBA_F32), {});
  check(f24.size() > 30 && f24[28] == 24, "BMP 24: header");
  check(detector.detect(f24).container == OM_CONTAINER_BMP, "BMP detected");
  Decoded d = read(OM_CONTAINER_BMP, f24);
  expectImage("BMP 24", d, opaque, [](const float* s, int c) { return c == 3 ? 1.0f : exact8(s[c]); }, 1e-6f);
  check(std::fabs(d.track.metadata.getFloat(IMAGE_DPI) - 72.0f) < 0.1f, "BMP default 72 dpi");

  Dictionary dpi;
  dpi.setFloat(IMAGE_DPI, 300.0f);
  auto f32 = write(OM_CODEC_BMP, OM_CONTAINER_BMP, toPicture(alpha, OM_FORMAT_R8G8B8A8), dpi);
  check(f32.size() > 30 && f32[28] == 32 && f32[14] == 108, "BMP 32: V4 header");
  d = read(OM_CONTAINER_BMP, f32);
  expectImage("BMP 32 alpha", d, alpha, [](const float* s, int c) { return exact8(s[c]); }, 1e-6f);
  check(std::fabs(d.track.metadata.getFloat(IMAGE_DPI) - 300.0f) < 0.1f, "BMP 300 dpi");
  survivesDamage("BMP 32", OM_CONTAINER_BMP, f32);
  std::printf("BMP: ok\n");
}

void byExtension() {
  const struct {
    const char* path;
    OMContainerId want;
  } cases[] = {{"a.ppm", OM_CONTAINER_PNM}, {"A.PGM", OM_CONTAINER_PNM}, {".pnm", OM_CONTAINER_PNM},
               {"x/y.pfm", OM_CONTAINER_PFM}, {"t.tga", OM_CONTAINER_TGA}, {"t.targa", OM_CONTAINER_TGA},
               {"b.bmp", OM_CONTAINER_BMP}, {"b.dib", OM_CONTAINER_BMP}};
  for (const auto& c : cases) {
    const FormatDescriptor* f = formats.getFormatByExtension(c.path);
    check(f != nullptr && f->container_id == c.want && f->isMuxing(), std::string("by extension: ") + c.path);
  }
  check(formats.getFormatByExtension("nothing.xyz") == nullptr, "unknown extension");
}

} // namespace

auto main() -> int {
  registerBuiltInCodecs(&codecs);
  registerBuiltInFormats(&formats);
  detector.addAllStandard();
  if (!codecs.hasEncoder(OM_CODEC_PNM) || !formats.hasMuxer(OM_CONTAINER_PNM)) {
    std::printf("SKIP: this build has no PNM\n");
  } else {
    netpbm();
    pfm();
  }
  if (codecs.hasEncoder(OM_CODEC_TGA)) tga();
  if (codecs.hasEncoder(OM_CODEC_BMP)) bmp();
  if (codecs.hasEncoder(OM_CODEC_PNM) && codecs.hasEncoder(OM_CODEC_TGA) && codecs.hasEncoder(OM_CODEC_BMP)) byExtension();
  if (failures != 0) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::printf("all passed\n");
  return 0;
}
