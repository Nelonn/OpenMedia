// TIFF writing and deep reading: round trips of 8/16-bit integers, halves and floats (above 1 and
// below 0 too) with 1 to 4 channels, every compression and predictor, both byte orders, and the
// file's description, software and DPI; hand-made deep files (16-bit planar, tiled float, signed
// integers, associated alpha); IMAGE_DEC_PIXEL_FORMAT; the PNG encoder's pHYs; Radiance HDR in
// half floats; formats found by file extension.
//
// Every picture is made here. Exit codes: 0 pass, 1 fail.

#include <openmedia/codec_api.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/codec_registry.hpp>
#include <openmedia/format_api.hpp>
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

CodecRegistry codecs;
FormatRegistry formats;

// ---- half floats, as the tests need them ---------------------------------------------------------

auto halfToFloat(uint16_t h) -> float {
  const int exponent = (h >> 10) & 0x1F;
  const int mantissa = h & 0x3FF;
  float v;
  if (exponent == 0) v = std::ldexp(static_cast<float>(mantissa), -24);
  else if (exponent == 31) v = mantissa ? NAN : INFINITY;
  else v = std::ldexp(static_cast<float>(mantissa + 1024), exponent - 25);
  return (h & 0x8000) ? -v : v;
}

// ---- pictures ------------------------------------------------------------------------------------

// A float RGBA picture whose pixel (x, y) is f(x, y, c).
template <class F>
auto floatPicture(uint32_t w, uint32_t h, F f) -> Picture {
  Picture pic(OM_FORMAT_RGBA_F32, w, h);
  for (uint32_t y = 0; y < h; ++y) {
    auto* row = reinterpret_cast<float*>(pic.planes.data[0] + static_cast<size_t>(y) * pic.planes.linesize[0]);
    for (uint32_t x = 0; x < w; ++x) {
      for (int c = 0; c < 4; ++c) row[x * 4 + c] = f(x, y, c);
    }
  }
  return pic;
}

auto toFormat(const Picture& src, OMPixelFormat format) -> Picture {
  Picture pic(format, src.width, src.height);
  for (uint32_t y = 0; y < src.height; ++y) {
    const auto* in = reinterpret_cast<const float*>(src.planes.data[0] + static_cast<size_t>(y) * src.planes.linesize[0]);
    uint8_t* out = pic.planes.data[0] + static_cast<size_t>(y) * pic.planes.linesize[0];
    for (uint32_t i = 0; i < src.width * 4; ++i) {
      const float v = std::clamp(in[i], 0.0f, 1.0f);
      if (format == OM_FORMAT_R8G8B8A8) {
        out[i] = static_cast<uint8_t>(std::lround(v * 255.0f));
      } else {
        const auto s = static_cast<uint16_t>(std::lround(v * 65535.0f));
        std::memcpy(out + i * 2, &s, 2);
      }
    }
  }
  return pic;
}

// Pixel (x, y) channel c of any RGBA picture, as a float.
auto at(const Picture& pic, uint32_t x, uint32_t y, int c) -> float {
  const uint8_t* row = pic.planes.data[0] + static_cast<size_t>(y) * pic.planes.linesize[0];
  const size_t i = static_cast<size_t>(x) * 4 + static_cast<size_t>(c);
  switch (pic.format) {
    case OM_FORMAT_R8G8B8A8: return static_cast<float>(row[i]) / 255.0f;
    case OM_FORMAT_RGBA64: {
      uint16_t v;
      std::memcpy(&v, row + i * 2, 2);
      return static_cast<float>(v) / 65535.0f;
    }
    case OM_FORMAT_RGBA_F16: {
      uint16_t v;
      std::memcpy(&v, row + i * 2, 2);
      return halfToFloat(v);
    }
    case OM_FORMAT_RGBA_F32: {
      float v;
      std::memcpy(&v, row + i * 4, 4);
      return v;
    }
    default: return NAN;
  }
}

// ---- encode, mux, demux, decode -----------------------------------------------------------------

auto encode(OMCodecId codec, const Picture& pic, const Dictionary& extra) -> std::vector<uint8_t> {
  auto encoder = codecs.createEncoder(codec);
  if (!encoder) return {};
  EncoderOptions options;
  options.format.type = OM_MEDIA_IMAGE;
  options.format.codec_id = codec;
  options.video_format = {};
  options.video_format.format = pic.format;
  options.video_format.width = pic.width;
  options.video_format.height = pic.height;
  options.extra = extra;
  if (encoder->configure(options) != OM_SUCCESS) return {};
  Frame frame;
  frame.data = pic;
  auto packets = encoder->encode(frame);
  if (packets.isErr() || packets.unwrap().size() != 1) return {};
  const auto& bytes = packets.unwrap().front().bytes;
  return {bytes.begin(), bytes.end()};
}

struct Decoded {
  OMError error = OM_SUCCESS;
  Track track;
  Picture picture;
};

auto decode(OMContainerId container, const std::vector<uint8_t>& bytes, const Dictionary& extra = {}) -> Decoded {
  Decoded out;
  const FormatDescriptor* format = formats.getFormat(container);
  if (!format) return {OM_FORMAT_NOT_SUPPORTED};
  auto demuxer = format->demuxer_factory();
  if (const OMError e = demuxer->open(InputStream::createMemoryStream(bytes)); e != OM_SUCCESS) return {e};
  out.track = demuxer->tracks().at(0);
  auto packet = demuxer->readPacket();
  if (packet.isErr()) return {packet.unwrapErr()};
  auto decoder = codecs.createDecoder(out.track.format.codec_id);
  DecoderOptions options;
  options.format = out.track.format;
  options.extra = extra;
  if (const OMError e = decoder->configure(options); e != OM_SUCCESS) return {e};
  auto frames = decoder->decode(packet.unwrap());
  if (frames.isErr()) return {frames.unwrapErr()};
  auto list = std::move(frames).unwrap();
  if (list.size() != 1) return {OM_CODEC_DECODE_FAILED};
  out.picture = std::get<Picture>(std::move(list[0].data));
  return out;
}

// The muxer writes the encoder's file as it is.
auto mux(OMContainerId container, OMCodecId codec, const std::vector<uint8_t>& file, const std::string& path) -> bool {
  const FormatDescriptor* format = formats.getFormat(container);
  if (!format || !format->isMuxing()) return false;
  auto muxer = format->muxer_factory();
  if (muxer->open(OutputStream::createFileStream(path)) != OM_SUCCESS) return false;
  Track track;
  track.format.type = OM_MEDIA_IMAGE;
  track.format.codec_id = codec;
  if (muxer->addTrack(track) != 0) return false;
  Packet packet;
  packet.allocate(file.size());
  std::memcpy(packet.bytes.data(), file.data(), file.size());
  if (muxer->writePacket(packet) != OM_SUCCESS) return false;
  return muxer->finalize() == OM_SUCCESS;
}

// Every pixel of `got` against `want` (float RGBA) through a store of `channels` channels.
void expectSame(const std::string& name, const Decoded& d, const Picture& want, int channels, float tolerance) {
  if (d.error != OM_SUCCESS) {
    fail(name + ": decode failed with " + std::to_string(d.error));
    return;
  }
  if (d.picture.width != want.width || d.picture.height != want.height) {
    fail(name + ": wrong size");
    return;
  }
  for (uint32_t y = 0; y < want.height; ++y) {
    for (uint32_t x = 0; x < want.width; ++x) {
      float w[4];
      for (int c = 0; c < 4; ++c) w[c] = at(want, x, y, c);
      if (channels <= 2) {
        const float luma = 0.2126f * w[0] + 0.7152f * w[1] + 0.0722f * w[2];
        w[0] = w[1] = w[2] = luma;
      }
      if (channels == 1 || channels == 3) w[3] = 1.0f;
      for (int c = 0; c < 4; ++c) {
        const float g = at(d.picture, x, y, c);
        if (!(std::fabs(g - w[c]) <= tolerance)) {
          fail(name + ": pixel " + std::to_string(x) + "," + std::to_string(y) + " channel " + std::to_string(c) + " is " +
               std::to_string(g) + ", expected " + std::to_string(w[c]));
          return;
        }
      }
    }
  }
}

// ---- hand-made TIFFs (little-endian, uncompressed) -----------------------------------------------

constexpr uint16_t SHORT = 3, LONG = 4;
constexpr uint16_t BITS = 258, PHOTOMETRIC = 262, SPP = 277, PLANAR = 284, EXTRA = 338, SAMPLEFORMAT = 339;

struct Tag {
  uint16_t tag;
  uint16_t type;
  std::vector<uint32_t> values;
};

void put16(std::vector<uint8_t>& b, uint32_t v) {
  b.push_back(static_cast<uint8_t>(v));
  b.push_back(static_cast<uint8_t>(v >> 8));
}

void put32(std::vector<uint8_t>& b, uint32_t v) {
  for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

auto tiff(uint32_t width, uint32_t height, std::vector<Tag> tags, const std::vector<std::vector<uint8_t>>& chunks,
          bool tiled = false) -> std::vector<uint8_t> {
  tags.push_back({256, LONG, {width}});
  tags.push_back({257, LONG, {height}});
  tags.push_back({259, SHORT, {1}});
  std::vector<uint32_t> counts;
  for (const auto& chunk : chunks) counts.push_back(static_cast<uint32_t>(chunk.size()));
  tags.push_back({static_cast<uint16_t>(tiled ? 324 : 273), LONG, std::vector<uint32_t>(chunks.size(), 0)});
  tags.push_back({static_cast<uint16_t>(tiled ? 325 : 279), LONG, counts});
  std::sort(tags.begin(), tags.end(), [](const Tag& a, const Tag& b) { return a.tag < b.tag; });
  const auto size = [](const Tag& t) { return t.values.size() * (t.type == SHORT ? 2 : 4); };
  const size_t extra_start = 8 + 2 + tags.size() * 12 + 4;
  size_t position = extra_start;
  for (const Tag& t : tags) {
    if (size(t) > 4) position += (size(t) + 1) & ~size_t {1};
  }
  auto offsets = std::find_if(tags.begin(), tags.end(), [&](const Tag& t) { return t.tag == (tiled ? 324 : 273); });
  for (size_t i = 0; i < chunks.size(); ++i) {
    offsets->values[i] = static_cast<uint32_t>(position);
    position += (chunks[i].size() + 1) & ~size_t {1};
  }
  std::vector<uint8_t> file = {'I', 'I', 42, 0};
  put32(file, 8);
  put16(file, static_cast<uint32_t>(tags.size()));
  std::vector<uint8_t> extra;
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

void expectValues(const std::string& name, const Decoded& d, OMPixelFormat format, const std::vector<float>& rgba,
                  float tolerance = 1e-6f) {
  if (d.error != OM_SUCCESS) {
    fail(name + ": decode failed with " + std::to_string(d.error));
    return;
  }
  if (d.picture.format != format) {
    fail(name + ": format " + std::to_string(d.picture.format) + ", expected " + std::to_string(format));
    return;
  }
  for (size_t i = 0; i < rgba.size(); ++i) {
    const uint32_t px = static_cast<uint32_t>(i / 4);
    const float g = at(d.picture, px % d.picture.width, px / d.picture.width, static_cast<int>(i % 4));
    if (!(std::fabs(g - rgba[i]) <= tolerance)) {
      fail(name + ": value " + std::to_string(i) + " is " + std::to_string(g) + ", expected " + std::to_string(rgba[i]));
      return;
    }
  }
}

// ---- the tests -----------------------------------------------------------------------------------

void testTiffRoundTrips() {
  const Picture hdr = floatPicture(19, 7, [](uint32_t x, uint32_t y, int c) {
    if (c == 3) return static_cast<float>((x * 13 + y * 7) % 11) / 10.0f;
    return (static_cast<float>(x) - 4.0f) * 0.37f + static_cast<float>(y) * 0.11f * static_cast<float>(c + 1);
  });
  const Picture unit = floatPicture(19, 7, [](uint32_t x, uint32_t y, int c) {
    return static_cast<float>((x * 37 + y * 101 + static_cast<uint32_t>(c) * 53) % 256) / 255.0f;
  });
  const Picture rgba8 = toFormat(unit, OM_FORMAT_R8G8B8A8);
  const Picture rgba16 = toFormat(unit, OM_FORMAT_RGBA64);

  const int schemes[] = {1, 5, 8, 32773};
  for (int scheme : schemes) {
    for (bool predictor : {true, false}) {
      for (bool big : {false, true}) {
        for (int channels = 1; channels <= 4; ++channels) {
          const std::string tag = "scheme " + std::to_string(scheme) + (predictor ? " pred" : "") + (big ? " MM" : " II") +
                                  " " + std::to_string(channels) + "ch";
          Dictionary extra;
          extra.setInt32(TIFF_ENC_COMPRESSION, scheme);
          extra.setBool(TIFF_ENC_PREDICTOR, predictor);
          extra.setBool(IMAGE_ENC_BIG_ENDIAN, big);
          extra.setInt32(IMAGE_ENC_CHANNELS, channels);

          // 8-bit: exact.
          auto file = encode(OM_CODEC_TIFF, rgba8, extra);
          if (file.empty()) {
            fail("tiff 8-bit " + tag + ": not encoded");
            continue;
          }
          Decoded d = decode(OM_CONTAINER_TIFF, file);
          if (channels >= 3) expectSame("tiff 8-bit " + tag, d, rgba8, channels, 0.0f);
          else expectSame("tiff 8-bit " + tag, d, rgba8, channels, 0.5f / 255.0f + 1e-6f);
          if (d.picture.format != OM_FORMAT_R8G8B8A8) fail("tiff 8-bit " + tag + ": not R8G8B8A8");

          // 16-bit: exact, RGBA64.
          file = encode(OM_CODEC_TIFF, rgba16, extra);
          d = decode(OM_CONTAINER_TIFF, file);
          expectSame("tiff 16-bit " + tag, d, rgba16, channels, channels >= 3 ? 0.0f : 0.5f / 65535.0f + 1e-6f);
          if (d.picture.format != OM_FORMAT_RGBA64) fail("tiff 16-bit " + tag + ": not RGBA64");
          if (d.track.metadata.getInt32(IMAGE_BIT_DEPTH) != 16) fail("tiff 16-bit " + tag + ": bit depth");
          if (d.track.metadata.getInt32(IMAGE_CHANNELS) != channels) fail("tiff 16-bit " + tag + ": channels");
          if (d.track.metadata.getBool(IMAGE_BIG_ENDIAN) != big) fail("tiff 16-bit " + tag + ": byte order");

          // Floats: 32-bit exact, halves to half precision; above 1 and below 0 survive.
          Dictionary f32 = extra;
          f32.setBool(IMAGE_ENC_FLOAT, true);
          f32.setInt32(IMAGE_ENC_BIT_DEPTH, 32);
          d = decode(OM_CONTAINER_TIFF, encode(OM_CODEC_TIFF, hdr, f32));
          expectSame("tiff float " + tag, d, hdr, channels, channels >= 3 ? 0.0f : 1e-5f);
          if (d.picture.format != OM_FORMAT_RGBA_F32) fail("tiff float " + tag + ": not RGBA_F32");
          if (!d.track.metadata.getBool(IMAGE_FLOAT)) fail("tiff float " + tag + ": not flagged float");
          Dictionary f16 = extra;
          f16.setBool(IMAGE_ENC_FLOAT, true);
          f16.setInt32(IMAGE_ENC_BIT_DEPTH, 16);
          d = decode(OM_CONTAINER_TIFF, encode(OM_CODEC_TIFF, hdr, f16));
          expectSame("tiff half " + tag, d, hdr, channels, 4e-3f);
          if (d.picture.format != OM_FORMAT_RGBA_F16) fail("tiff half " + tag + ": not RGBA_F16");
        }
      }
    }
  }

  // Defaults: 8-bit pictures stay 8 bits, deeper ones 16; LZW; RGBA only when something is
  // transparent.
  {
    Decoded d = decode(OM_CONTAINER_TIFF, encode(OM_CODEC_TIFF, rgba8, {}));
    if (d.track.metadata.getInt32(IMAGE_BIT_DEPTH) != 8 || d.track.metadata.getString(IMAGE_COMPRESSION) != "lzw" ||
        d.track.metadata.getInt32(IMAGE_CHANNELS) != 4) {
      fail("tiff defaults (8-bit)");
    }
    const Picture opaque = toFormat(floatPicture(4, 4, [](uint32_t x, uint32_t, int c) { return c == 3 ? 1.0f : x / 4.0f; }),
                                    OM_FORMAT_RGBA64);
    d = decode(OM_CONTAINER_TIFF, encode(OM_CODEC_TIFF, opaque, {}));
    if (d.track.metadata.getInt32(IMAGE_BIT_DEPTH) != 16 || d.track.metadata.getInt32(IMAGE_CHANNELS) != 3) {
      fail("tiff defaults (16-bit opaque)");
    }
  }

  // What the file says about itself.
  {
    Dictionary extra;
    extra.setString(DESCRIPTION, std::string("lumiere-master target=rec709"));
    extra.setString(ENCODER, std::string("OpenMedia test"));
    extra.setFloat(IMAGE_DPI, 300.0f);
    Decoded d = decode(OM_CONTAINER_TIFF, encode(OM_CODEC_TIFF, rgba8, extra));
    if (d.track.metadata.getString(DESCRIPTION) != "lumiere-master target=rec709") fail("tiff description");
    if (d.track.metadata.getString(ENCODER) != "OpenMedia test") fail("tiff software");
    if (std::fabs(d.track.metadata.getFloat(IMAGE_DPI) - 300.0f) > 0.01f) fail("tiff dpi");
  }

  // Through the muxer to a file, found again by its extension.
  {
    const FormatDescriptor* by_ext = formats.getFormatByExtension("shot.0001.TIFF");
    if (by_ext == nullptr || by_ext->container_id != OM_CONTAINER_TIFF || !by_ext->isMuxing()) fail("tiff by extension");
    if (formats.getFormatByExtension(".tif") != by_ext) fail("tif by extension");
    const auto file = encode(OM_CODEC_TIFF, rgba16, {});
    const std::string path = "tiff_codec_test.tif";
    if (!mux(OM_CONTAINER_TIFF, OM_CODEC_TIFF, file, path)) {
      fail("tiff mux");
    } else {
      auto in = InputStream::createFileStream(path);
      std::vector<uint8_t> back(static_cast<size_t>(in->size()));
      in->read(back);
      if (back != file) fail("tiff mux: the file differs from the encoder's");
      std::remove(path.c_str());
    }
  }

  // Asked-for output formats.
  {
    const auto file = encode(OM_CODEC_TIFF, hdr, [] {
      Dictionary e;
      e.setBool(IMAGE_ENC_FLOAT, true);
      return e;
    }());
    for (OMPixelFormat f : {OM_FORMAT_R8G8B8A8, OM_FORMAT_RGBA64, OM_FORMAT_RGBA_F16, OM_FORMAT_RGBA_F32}) {
      Dictionary want;
      want.setInt32(IMAGE_DEC_PIXEL_FORMAT, static_cast<int32_t>(f));
      Decoded d = decode(OM_CONTAINER_TIFF, file, want);
      if (d.error != OM_SUCCESS || d.picture.format != f) {
        fail("tiff pixel format " + std::to_string(f));
        continue;
      }
      const float v = hdr.width > 10 ? at(hdr, 10, 3, 1) : 0.0f;
      const float expected = f == OM_FORMAT_R8G8B8A8 || f == OM_FORMAT_RGBA64 ? std::clamp(v, 0.0f, 1.0f) : v;
      const float tolerance = f == OM_FORMAT_R8G8B8A8 ? 0.5f / 255.0f : 4e-3f;
      if (std::fabs(at(d.picture, 10, 3, 1) - expected) > tolerance) fail("tiff pixel format " + std::to_string(f) + ": value");
    }
  }
}

void testTiffHandMade() {
  auto le16 = [](std::initializer_list<int> v) {
    std::vector<uint8_t> out;
    for (int s : v) put16(out, static_cast<uint32_t>(s));
    return out;
  };
  auto le32f = [](std::initializer_list<float> v) {
    std::vector<uint8_t> out;
    for (float f : v) {
      uint32_t bits;
      std::memcpy(&bits, &f, 4);
      put32(out, bits);
    }
    return out;
  };

  // 16-bit planar RGB: each plane its own strip.
  expectValues("tiff 16-bit planar",
               decode(OM_CONTAINER_TIFF, tiff(2, 1, {{BITS, SHORT, {16, 16, 16}}, {PHOTOMETRIC, SHORT, {2}}, {SPP, SHORT, {3}}, {PLANAR, SHORT, {2}}},
                                              {le16({65535, 1000}), le16({0, 2000}), le16({32768, 3000})})),
               OM_FORMAT_RGBA64, {1.0f, 0.0f, 32768 / 65535.0f, 1.0f, 1000 / 65535.0f, 2000 / 65535.0f, 3000 / 65535.0f, 1.0f});

  // Tiled float grey: 3x2 in 16x16 tiles, values beyond 0..1.
  {
    std::vector<float> tile(16 * 16, 0.0f);
    tile[0] = -0.5f;
    tile[1] = 2.25f;
    tile[2] = 1.0f;
    tile[16] = 100.0f;
    tile[17] = 0.125f;
    tile[18] = 0.0f;
    std::vector<uint8_t> bytes(tile.size() * 4);
    std::memcpy(bytes.data(), tile.data(), bytes.size()); // the test host is little-endian
    std::vector<float> want;
    for (float v : {-0.5f, 2.25f, 1.0f, 100.0f, 0.125f, 0.0f}) want.insert(want.end(), {v, v, v, 1.0f});
    Decoded d = decode(OM_CONTAINER_TIFF,
                       tiff(3, 2, {{BITS, SHORT, {32}}, {PHOTOMETRIC, SHORT, {1}}, {SAMPLEFORMAT, SHORT, {3}}, {322, LONG, {16}}, {323, LONG, {16}}},
                            {bytes}, true));
    expectValues("tiff tiled float", d, OM_FORMAT_RGBA_F32, want);
    if (d.picture.transfer_char != OM_TRANSFER_LINEAR) fail("tiff tiled float: not linear");
  }

  // Signed 16-bit grey: negatives stay negative in float, clamp in integers.
  {
    const auto file = tiff(2, 1, {{BITS, SHORT, {16}}, {PHOTOMETRIC, SHORT, {1}}, {SAMPLEFORMAT, SHORT, {2}}},
                           {le16({32767, 0x10000 - 32767})});
    Dictionary f32;
    f32.setInt32(IMAGE_DEC_PIXEL_FORMAT, OM_FORMAT_RGBA_F32);
    expectValues("tiff signed 16", decode(OM_CONTAINER_TIFF, file, f32), OM_FORMAT_RGBA_F32,
                 {1.0f, 1.0f, 1.0f, 1.0f, -1.0f, -1.0f, -1.0f, 1.0f});
    expectValues("tiff signed 16 native", decode(OM_CONTAINER_TIFF, file), OM_FORMAT_RGBA64,
                 {1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f});
  }

  // Half floats, RGBA with associated alpha: colour divided by alpha, the file's fact reported.
  {
    // 0.25 at alpha 0.5 -> 0.5 straight.
    const auto file = tiff(1, 1,
                           {{BITS, SHORT, {16, 16, 16, 16}}, {PHOTOMETRIC, SHORT, {2}}, {SPP, SHORT, {4}}, {EXTRA, SHORT, {1}},
                            {SAMPLEFORMAT, SHORT, {3, 3, 3, 3}}},
                           {le16({0x3400, 0x3400, 0x3C00, 0x3800})});
    Decoded d = decode(OM_CONTAINER_TIFF, file);
    expectValues("tiff associated half", d, OM_FORMAT_RGBA_F16, {0.5f, 0.5f, 2.0f, 0.5f}, 1e-3f);
    if (!d.track.metadata.getBool(IMAGE_PREMULTIPLIED_ALPHA)) fail("tiff associated: not flagged");
  }

  // 32-bit unsigned grey: RGBA_F32.
  expectValues("tiff uint32",
               decode(OM_CONTAINER_TIFF, tiff(1, 1, {{BITS, SHORT, {32}}, {PHOTOMETRIC, SHORT, {1}}}, {le32f({0.0f})})),
               OM_FORMAT_RGBA_F32, {0.0f, 0.0f, 0.0f, 1.0f});
}

void testPngDpi() {
  if (!codecs.hasEncoder(OM_CODEC_PNG)) return;
  const Picture pic = toFormat(floatPicture(3, 2, [](uint32_t x, uint32_t, int) { return x / 2.0f; }), OM_FORMAT_R8G8B8A8);
  Dictionary extra;
  extra.setFloat(IMAGE_DPI, 72.0f);
  const auto file = encode(OM_CODEC_PNG, pic, extra);
  // pHYs: 2835 pixels per metre (72 dpi), unit 1.
  const uint8_t want[] = {'p', 'H', 'Y', 's', 0, 0, 0x0B, 0x13, 0, 0, 0x0B, 0x13, 1};
  if (std::search(file.begin(), file.end(), std::begin(want), std::end(want)) == file.end()) fail("png pHYs");
  if (formats.getFormatByExtension("x.PNG") == nullptr || formats.getFormatByExtension("x.jpeg") == nullptr) {
    fail("png/jpeg by extension");
  }
}

void testRadianceHalf() {
  if (!codecs.hasDecoder(OM_CODEC_RGBE)) return;
  // 2x1 flat RGBE: (128, 64, 32, e=129) = (0.5, 0.25, 0.125) * 2 = (1.0, 0.5, 0.25); then e=136: 128 * 1.
  std::string header = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 2\n";
  std::vector<uint8_t> file(header.begin(), header.end());
  for (uint8_t b : {128, 64, 32, 129, 128, 128, 128, 136}) file.push_back(b);
  Decoded d = decode(OM_CONTAINER_HDR, file);
  expectValues("hdr half", d, OM_FORMAT_RGBA_F16, {1.0f, 0.5f, 0.25f, 1.0f, 128.0f, 128.0f, 128.0f, 1.0f}, 1e-3f);
  Dictionary u16;
  u16.setInt32(IMAGE_DEC_PIXEL_FORMAT, OM_FORMAT_RGBA64);
  expectValues("hdr as RGBA64", decode(OM_CONTAINER_HDR, file, u16), OM_FORMAT_RGBA64,
               {1.0f, 0.5f, 0.25f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f}, 1e-4f);
}

} // namespace

int main() {
  registerBuiltInCodecs(&codecs);
  registerBuiltInFormats(&formats);
  if (codecs.hasEncoder(OM_CODEC_TIFF)) {
    testTiffRoundTrips();
    testTiffHandMade();
  } else {
    std::printf("SKIP tiff: not in this build\n");
  }
  testPngDpi();
  testRadianceHalf();
  if (failures != 0) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::printf("tiff_codec: all passed\n");
  return 0;
}
