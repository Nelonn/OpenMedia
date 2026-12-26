// DPX and Cineon: round trips through OpenMedia's encoders, muxers, demuxers and decoders at every
// depth, packing, byte order and channel count; 10- and 12-bit codes surviving RGBA64 exactly;
// 32-bit float DPX; the header metadata; hand-made files of the layouts the encoder never writes
// (ABGR, flipped orientations, MSB-first Cineon bitstreams, little-endian Cineon); detection by
// signature and extension; IMAGE_DEC_PIXEL_FORMAT; damaged files failing cleanly.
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

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace openmedia;

namespace {

int failures = 0;
int checks = 0;

void check(bool ok, const std::string& what) {
  ++checks;
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
  }
}

CodecRegistry codecs;
FormatRegistry formats;

// A memory output the muxer writes the file into.
class MemoryOutput final : public OutputStream {
public:
  std::vector<uint8_t>* bytes;
  size_t pos = 0;
  explicit MemoryOutput(std::vector<uint8_t>* b)
      : bytes(b) {}
  auto write(std::span<const uint8_t> data) -> size_t override {
    if (pos + data.size() > bytes->size()) bytes->resize(pos + data.size());
    std::memcpy(bytes->data() + pos, data.data(), data.size());
    pos += data.size();
    return data.size();
  }
  auto tell() const -> int64_t override { return static_cast<int64_t>(pos); }
  auto isValid() const -> bool override { return true; }
  auto canSeek() const -> bool override { return true; }
  auto seek(int64_t p, Whence whence) -> bool override {
    const int64_t base = whence == Whence::BEG ? 0 : whence == Whence::CUR ? static_cast<int64_t>(pos) : static_cast<int64_t>(bytes->size());
    pos = static_cast<size_t>(base + p);
    return true;
  }
  auto flush() -> bool override { return true; }
};

// Encodes `pic` with `codec` and muxes it as `container`: the file's bytes (empty on failure).
auto writeFile(OMCodecId codec, OMContainerId container, const Picture& pic, const Dictionary& extra) -> std::vector<uint8_t> {
  auto encoder = codecs.createEncoder(codec);
  if (!encoder) return {};
  EncoderOptions o;
  o.format.type = OM_MEDIA_IMAGE;
  o.format.codec_id = codec;
  o.video_format = {};
  o.video_format.format = pic.format;
  o.video_format.width = pic.width;
  o.video_format.height = pic.height;
  o.extra = extra;
  if (encoder->configure(o) != OM_SUCCESS) return {};
  Frame frame;
  frame.data = pic;
  auto packets = encoder->encode(frame);
  if (packets.isErr() || packets.unwrap().size() != 1) return {};
  std::vector<uint8_t> file;
  auto muxer = formats.createEncoder(container);
  if (!muxer || muxer->open(std::make_unique<MemoryOutput>(&file)) != OM_SUCCESS) return {};
  Track track;
  track.format = o.format;
  track.format.video.width = pic.width;
  track.format.video.height = pic.height;
  if (muxer->addTrack(track) != 0) return {};
  if (muxer->writePacket(packets.unwrap().front()) != OM_SUCCESS) return {};
  if (muxer->finalize() != OM_SUCCESS) return {};
  return file;
}

struct Decoded {
  OMError error = OM_SUCCESS;
  Track track;
  Picture picture;
};

auto readFile(const std::vector<uint8_t>& bytes, const Dictionary& extra = {}) -> Decoded {
  Decoded out;
  FormatDetector detector;
  detector.addAllStandard();
  const DetectedFormat detected = detector.detect(bytes);
  const auto* format = formats.getFormat(detected.container);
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
  DecoderOptions options;
  options.format = out.track.format;
  options.extra = extra;
  if (!decoder || decoder->configure(options) != OM_SUCCESS) {
    out.error = OM_CODEC_NOT_FOUND;
    return out;
  }
  auto frames = decoder->decode(packet.unwrap());
  if (frames.isErr()) {
    out.error = frames.unwrapErr();
    return out;
  }
  auto list = std::move(frames).unwrap();
  if (list.size() != 1) {
    out.error = OM_CODEC_DECODE_FAILED;
    return out;
  }
  out.picture = std::get<Picture>(std::move(list[0].data));
  return out;
}

auto u16At(const Picture& p, uint32_t x, uint32_t y, int c) -> uint16_t {
  uint16_t v;
  std::memcpy(&v, p.planes.data[0] + static_cast<size_t>(y) * p.planes.linesize[0] + (x * 4 + static_cast<uint32_t>(c)) * 2, 2);
  return v;
}

auto f32At(const Picture& p, uint32_t x, uint32_t y, int c) -> float {
  float v;
  std::memcpy(&v, p.planes.data[0] + static_cast<size_t>(y) * p.planes.linesize[0] + (x * 4 + static_cast<uint32_t>(c)) * 4, 4);
  return v;
}

auto u8At(const Picture& p, uint32_t x, uint32_t y, int c) -> uint8_t {
  return p.planes.data[0][static_cast<size_t>(y) * p.planes.linesize[0] + x * 4 + static_cast<uint32_t>(c)];
}

// The sample a test picture holds at (x, y, c), as a code of `bits` bits: every code of the
// depth appears across a picture of 37x23 (an odd width, so filled words end part-full).
auto codeAt(uint32_t x, uint32_t y, int c, int bits) -> uint32_t {
  const uint32_t max = (1u << bits) - 1u;
  return (x * 131u + y * 977u + static_cast<uint32_t>(c) * 4099u + (x * y) * 7u) % (max + 1u);
}

constexpr uint32_t W = 37, H = 23;

// An RGBA64 picture whose samples are exactly codes of `bits` bits (code * 65535 / max rounded,
// which every encoder maps back onto the same code).
auto codePicture(int bits, bool opaque) -> Picture {
  Picture pic(OM_FORMAT_RGBA64, W, H);
  const double max = static_cast<double>((1u << bits) - 1u);
  for (uint32_t y = 0; y < H; ++y) {
    for (uint32_t x = 0; x < W; ++x) {
      for (int c = 0; c < 4; ++c) {
        const uint32_t code = (opaque && c == 3) ? (1u << bits) - 1u : codeAt(x, y, c, bits);
        const auto v = static_cast<uint16_t>(std::lround(code * 65535.0 / max));
        std::memcpy(pic.planes.data[0] + static_cast<size_t>(y) * pic.planes.linesize[0] + (x * 4 + static_cast<uint32_t>(c)) * 2, &v, 2);
      }
    }
  }
  return pic;
}

// Whether every sample of `got` (RGBA64) holds the code of `bits` the test picture had
// (channels: 1 compares luma loosely, 3 ignores alpha which must be opaque).
void expectCodes(const std::string& name, const Decoded& d, int bits, int channels) {
  if (d.error != OM_SUCCESS) {
    check(false, name + ": decode failed " + std::to_string(d.error));
    return;
  }
  check(d.picture.width == W && d.picture.height == H, name + ": size");
  check(d.picture.format == OM_FORMAT_RGBA64 || bits == 8, name + ": native RGBA64");
  if (d.picture.width != W || d.picture.height != H) return;
  const double max = static_cast<double>((1u << bits) - 1u);
  for (uint32_t y = 0; y < H; ++y) {
    for (uint32_t x = 0; x < W; ++x) {
      for (int c = 0; c < (channels == 1 ? 1 : 4); ++c) {
        double v = d.picture.format == OM_FORMAT_R8G8B8A8 ? u8At(d.picture, x, y, c) / 255.0 : u16At(d.picture, x, y, c) / 65535.0;
        const uint32_t got = static_cast<uint32_t>(std::lround(v * max));
        uint32_t want = codeAt(x, y, c, bits);
        if (c == 3 && channels < 4) want = (1u << bits) - 1u;
        if (channels == 1) {
          // Luma of the three codes, rounded at the file's depth.
          const double l = 0.2126 * codeAt(x, y, 0, bits) + 0.7152 * codeAt(x, y, 1, bits) + 0.0722 * codeAt(x, y, 2, bits);
          if (std::abs(static_cast<double>(got) - l) > 1.0) {
            check(false, name + ": luma at " + std::to_string(x) + "," + std::to_string(y));
            return;
          }
          continue;
        }
        if (got != want) {
          check(false, name + ": sample " + std::to_string(x) + "," + std::to_string(y) + "," + std::to_string(c) + " is " +
                           std::to_string(got) + ", expected " + std::to_string(want));
          return;
        }
      }
    }
  }
  check(true, name);
}

void survivesDamage(const std::string& name, const std::vector<uint8_t>& file) {
  for (size_t size = 0; size < file.size(); size += std::max<size_t>(1, file.size() / 97)) {
    const Decoded d = readFile(std::vector<uint8_t>(file.begin(), file.begin() + static_cast<ptrdiff_t>(size)));
    (void) d;
  }
  uint32_t seed = 777;
  for (int round = 0; round < 200; ++round) {
    std::vector<uint8_t> broken = file;
    for (int k = 0; k < 8; ++k) {
      seed = seed * 1103515245u + 12345u;
      const size_t at = (seed >> 8) % std::min<size_t>(broken.size(), 2100);
      broken[at] = static_cast<uint8_t>(seed >> 3);
    }
    (void) readFile(broken);
  }
  check(true, name + ": damaged copies did not crash");
}

void dpxRoundTrips() {
  for (int bits : {8, 10, 12, 16}) {
    for (int packing : {0, 1, 2}) {
      for (bool big : {true, false}) {
        for (int channels : {1, 3, 4}) {
          if ((bits == 8 || bits == 16) && packing != 0) continue;
          Dictionary extra;
          extra.setInt32(IMAGE_ENC_BIT_DEPTH, bits);
          extra.setInt32(DPX_ENC_PACKING, packing);
          extra.setBool(IMAGE_ENC_BIG_ENDIAN, big);
          extra.setInt32(IMAGE_ENC_CHANNELS, channels);
          const std::string name = "dpx " + std::to_string(bits) + "-bit packing " + std::to_string(packing) +
                                   (big ? " BE " : " LE ") + std::to_string(channels) + "ch";
          const auto file = writeFile(OM_CODEC_DPX, OM_CONTAINER_DPX, codePicture(bits, channels != 4), extra);
          check(!file.empty(), name + ": written");
          if (file.empty()) continue;
          const Decoded d = readFile(file);
          expectCodes(name, d, bits, channels);
          check(d.track.metadata.getInt32(IMAGE_BIT_DEPTH) == bits, name + ": bit depth metadata");
          check(d.track.metadata.getInt32(IMAGE_CHANNELS) == channels, name + ": channels metadata");
          check(d.track.metadata.getBool(IMAGE_BIG_ENDIAN) == big, name + ": byte order metadata");
          const int stored_packing = (bits == 10 || bits == 12) ? packing : 0;
          check(d.track.metadata.getInt32(DPX_PACKING) == stored_packing, name + ": packing metadata");
        }
      }
    }
  }
}

void dpxFloat() {
  Picture pic(OM_FORMAT_RGBA_F32, W, H);
  for (uint32_t y = 0; y < H; ++y)
    for (uint32_t x = 0; x < W; ++x)
      for (int c = 0; c < 4; ++c) {
        const float v = (static_cast<float>(x) - 10.0f) * 0.37f + static_cast<float>(y * (c + 1)) * 1.5f;
        std::memcpy(pic.planes.data[0] + static_cast<size_t>(y) * pic.planes.linesize[0] + (x * 4 + static_cast<uint32_t>(c)) * 4, &v, 4);
      }
  for (bool big : {true, false}) {
    Dictionary extra;
    extra.setInt32(IMAGE_ENC_BIT_DEPTH, 32);
    extra.setBool(IMAGE_ENC_FLOAT, true);
    extra.setInt32(IMAGE_ENC_CHANNELS, 4);
    extra.setBool(IMAGE_ENC_BIG_ENDIAN, big);
    const auto file = writeFile(OM_CODEC_DPX, OM_CONTAINER_DPX, pic, extra);
    const Decoded d = readFile(file);
    const std::string name = std::string("dpx float ") + (big ? "BE" : "LE");
    check(d.error == OM_SUCCESS && d.picture.format == OM_FORMAT_RGBA_F32, name + ": decodes to RGBA_F32");
    if (d.error != OM_SUCCESS) continue;
    bool same = true;
    for (uint32_t y = 0; y < H && same; ++y)
      for (uint32_t x = 0; x < W && same; ++x)
        for (int c = 0; c < 4; ++c) same = same && f32At(d.picture, x, y, c) == f32At(pic, x, y, c);
    check(same, name + ": floats exact (negatives and values past 1 kept)");
    check(d.track.metadata.getBool(IMAGE_FLOAT), name + ": float metadata");
  }
}

void dpxMetadata() {
  Dictionary extra;
  extra.setInt32(IMAGE_ENC_BIT_DEPTH, 10);
  extra.setInt32(DPX_TRANSFER, 6);
  extra.setString(TIMECODE, std::string_view("01:02:03:04"));
  extra.setFloat(DPX_FRAME_RATE, 23.976f);
  extra.setString(ENCODER, std::string_view("Lumiere Studio"));
  extra.setString(DPX_PROJECT, std::string_view("lumiere-master target=rec709"));
  extra.setString("dpx.copyright", std::string_view("(c) nobody"));
  const auto file = writeFile(OM_CODEC_DPX, OM_CONTAINER_DPX, codePicture(10, true), extra);
  const Decoded d = readFile(file);
  const Dictionary& m = d.track.metadata;
  check(m.getInt32(DPX_TRANSFER) == 6, "dpx metadata: transfer");
  check(m.getInt32(DPX_COLORIMETRIC) == 6, "dpx metadata: colorimetric defaults to the transfer");
  check(m.getString(TIMECODE) == "01:02:03:04", "dpx metadata: timecode");
  check(std::abs(m.getFloat(DPX_FRAME_RATE) - 23.976f) < 1e-4f, "dpx metadata: frame rate");
  check(d.track.format.video.framerate.num == 23976 && d.track.format.video.framerate.den == 1000, "dpx metadata: track rate");
  check(m.getString(ENCODER) == "Lumiere Studio", "dpx metadata: creator");
  check(m.getString(DPX_PROJECT) == "lumiere-master target=rec709", "dpx metadata: project");
  check(m.getString("dpx.copyright") == "(c) nobody", "dpx metadata: copyright");
  // Defaults: 10-bit filled A, big-endian, printing density, creator "OpenMedia".
  const auto plain = writeFile(OM_CODEC_DPX, OM_CONTAINER_DPX, codePicture(10, true), {});
  const Decoded p = readFile(plain);
  check(p.track.metadata.getInt32(IMAGE_BIT_DEPTH) == 10 && p.track.metadata.getInt32(DPX_PACKING) == 1 &&
            p.track.metadata.getBool(IMAGE_BIG_ENDIAN) && p.track.metadata.getInt32(DPX_TRANSFER) == 1 &&
            p.track.metadata.getInt32(IMAGE_CHANNELS) == 3 && p.track.metadata.getString(ENCODER) == "OpenMedia",
        "dpx defaults: 10-bit filled A, big-endian, printing density, RGB");
  check(plain.size() == 2048 + ((W * 3 + 2) / 3) * 4 * H, "dpx file size");
  // A transparent picture without a channel count keeps its alpha.
  const Decoded t = readFile(writeFile(OM_CODEC_DPX, OM_CONTAINER_DPX, codePicture(10, false), {}));
  check(t.track.metadata.getInt32(IMAGE_CHANNELS) == 4, "dpx: transparency writes RGBA by default");
  // Bad settings are refused.
  Dictionary bad;
  bad.setInt32(IMAGE_ENC_BIT_DEPTH, 11);
  check(writeFile(OM_CODEC_DPX, OM_CONTAINER_DPX, codePicture(10, true), bad).empty(), "dpx: 11-bit refused");
  Dictionary bad_tc;
  bad_tc.setString(TIMECODE, std::string_view("1:2:3"));
  check(writeFile(OM_CODEC_DPX, OM_CONTAINER_DPX, codePicture(10, true), bad_tc).empty(), "dpx: bad timecode refused");
}

// A hand-made DPX: 2x2 ABGR 8-bit, little-endian, orientation 3 (flipped both ways).
void dpxHandMade() {
  std::vector<uint8_t> f(2048 + 16, 0);
  auto put32 = [&](size_t at, uint32_t v) {
    for (int i = 0; i < 4; ++i) f[at + static_cast<size_t>(i)] = static_cast<uint8_t>(v >> (8 * i));
  };
  auto put16 = [&](size_t at, uint16_t v) {
    f[at] = static_cast<uint8_t>(v);
    f[at + 1] = static_cast<uint8_t>(v >> 8);
  };
  put32(0, 0x53445058); // "XPDS" in the file: little-endian
  put32(4, 2048);
  put16(768, 3);
  put16(770, 1);
  put32(772, 2);
  put32(776, 2);
  f[780 + 20] = 52; // ABGR
  f[780 + 23] = 8;
  put32(780 + 28, 2048);
  // File pixels (A, B, G, R): row 0 = P0 P1, row 1 = P2 P3.
  const uint8_t px[4][4] = {{255, 1, 2, 3}, {128, 4, 5, 6}, {64, 7, 8, 9}, {0, 10, 11, 12}};
  for (int i = 0; i < 4; ++i) std::memcpy(&f[2048 + static_cast<size_t>(i) * 4], px[i], 4);
  const Decoded d = readFile(f);
  check(d.error == OM_SUCCESS && d.picture.format == OM_FORMAT_R8G8B8A8, "dpx ABGR: decodes as R8G8B8A8");
  if (d.error != OM_SUCCESS) return;
  // Flipped both ways: output (0,0) is file pixel P3.
  check(u8At(d.picture, 0, 0, 0) == 12 && u8At(d.picture, 0, 0, 1) == 11 && u8At(d.picture, 0, 0, 2) == 10 &&
            u8At(d.picture, 0, 0, 3) == 0,
        "dpx ABGR: P3 at the top left, channels reordered");
  check(u8At(d.picture, 1, 1, 0) == 3 && u8At(d.picture, 1, 1, 3) == 255, "dpx ABGR: P0 at the bottom right");
  check(!d.track.metadata.getBool(IMAGE_BIG_ENDIAN), "dpx ABGR: little-endian");
  // Run-length encoding is refused.
  std::vector<uint8_t> rle = f;
  rle[780 + 26] = 1;
  check(readFile(rle).error != OM_SUCCESS, "dpx: run-length encoding refused");
}

void cineonRoundTrips() {
  for (int bits : {8, 10, 16}) {
    for (int channels : {1, 3}) {
      Dictionary extra;
      extra.setInt32(IMAGE_ENC_BIT_DEPTH, bits);
      extra.setInt32(IMAGE_ENC_CHANNELS, channels);
      extra.setString(ENCODER, std::string_view("scanner 7"));
      const std::string name = "cineon " + std::to_string(bits) + "-bit " + std::to_string(channels) + "ch";
      const auto file = writeFile(OM_CODEC_CINEON, OM_CONTAINER_CINEON, codePicture(bits, true), extra);
      check(!file.empty(), name + ": written");
      if (file.empty()) continue;
      const Decoded d = readFile(file);
      expectCodes(name, d, bits, channels);
      check(d.track.metadata.getInt32(IMAGE_BIT_DEPTH) == bits && d.track.metadata.getInt32(IMAGE_CHANNELS) == channels,
            name + ": metadata");
      check(d.track.metadata.getString(ENCODER) == "scanner 7", name + ": input device");
    }
  }
  // Four channels are not Cineon: the alpha is dropped.
  Dictionary four;
  four.setInt32(IMAGE_ENC_CHANNELS, 4);
  const Decoded d = readFile(writeFile(OM_CODEC_CINEON, OM_CONTAINER_CINEON, codePicture(10, false), four));
  check(d.track.metadata.getInt32(IMAGE_CHANNELS) == 3, "cineon: RGBA asked, RGB written");
}

// Cineon files the encoder does not write: a 10-bit MSB-first bitstream (packing 0), little-endian,
// and right-justified words (packing 6).
void cineonHandMade() {
  const uint32_t w = 5, h = 2;
  for (int variant = 0; variant < 2; ++variant) {
    const bool big = variant == 0;
    const int packing = variant == 0 ? 0 : 6;
    std::vector<uint32_t> codes(w * h);
    for (uint32_t i = 0; i < w * h; ++i) codes[i] = (i * 97u + 13u) & 0x3FFu;
    std::vector<uint8_t> f(2048, 0);
    auto put32 = [&](size_t at, uint32_t v) {
      for (int i = 0; i < 4; ++i) f[at + static_cast<size_t>(i)] = static_cast<uint8_t>(v >> (big ? 24 - 8 * i : 8 * i));
    };
    put32(0, 0x802A5FD7);
    put32(4, 2048);
    f[193] = 1;
    f[196 + 2] = 10;
    put32(196 + 4, w);
    put32(196 + 8, h);
    f[681] = static_cast<uint8_t>(packing);
    for (uint32_t y = 0; y < h; ++y) {
      std::vector<uint32_t> words;
      if (packing == 0) {
        words.assign((w * 10 + 31) / 32, 0u);
        for (uint32_t i = 0; i < w; ++i) {
          const uint32_t code = codes[y * w + i];
          const uint32_t pos = i * 10, wi = pos / 32, off = pos % 32;
          if (off + 10 <= 32) {
            words[wi] |= code << (32 - off - 10);
          } else {
            const uint32_t low = off + 10 - 32;
            words[wi] |= code >> low;
            words[wi + 1] |= code << (32 - low);
          }
        }
      } else {
        words.assign((w + 2) / 3, 0u);
        for (uint32_t i = 0; i < w; ++i) words[i / 3] |= codes[y * w + i] << (20 - 10 * (i % 3));
      }
      for (uint32_t word : words) {
        const size_t at = f.size();
        f.resize(at + 4);
        put32(at, word);
      }
    }
    const Decoded d = readFile(f);
    const std::string name = std::string("cineon hand-made ") + (variant == 0 ? "MSB bitstream BE" : "packing 6 LE");
    check(d.error == OM_SUCCESS, name + ": decodes");
    if (d.error != OM_SUCCESS) continue;
    bool same = true;
    for (uint32_t y = 0; y < h; ++y)
      for (uint32_t x = 0; x < w; ++x)
        same = same && std::lround(u16At(d.picture, x, y, 0) / 65535.0 * 1023.0) == codes[y * w + x];
    check(same, name + ": codes");
  }
}

void detectionAndHints() {
  const auto dpx = writeFile(OM_CODEC_DPX, OM_CONTAINER_DPX, codePicture(10, true), {});
  const auto cin = writeFile(OM_CODEC_CINEON, OM_CONTAINER_CINEON, codePicture(10, true), {});
  Dictionary le;
  le.setBool(IMAGE_ENC_BIG_ENDIAN, false);
  const auto dpx_le = writeFile(OM_CODEC_DPX, OM_CONTAINER_DPX, codePicture(10, true), le);
  FormatDetector detector;
  detector.addAllStandard();
  check(detector.detect(dpx).container == OM_CONTAINER_DPX, "detect: DPX big-endian");
  check(detector.detect(dpx_le).container == OM_CONTAINER_DPX, "detect: DPX little-endian");
  check(detector.detect(cin).container == OM_CONTAINER_CINEON, "detect: Cineon");
  check(detector.detect(dpx, "x.tga").container == OM_CONTAINER_DPX, "detect: a signature beats the extension");
  const auto* by_ext = formats.getFormatByExtension("shot.0001.DPX");
  check(by_ext && by_ext->container_id == OM_CONTAINER_DPX && by_ext->isMuxing(), "extension: .DPX");
  const auto* cin_ext = formats.getFormatByExtension(".cin");
  check(cin_ext && cin_ext->container_id == OM_CONTAINER_CINEON, "extension: .cin");

  for (OMPixelFormat f : {OM_FORMAT_R8G8B8A8, OM_FORMAT_RGBA64, OM_FORMAT_RGBA_F16, OM_FORMAT_RGBA_F32}) {
    Dictionary hint;
    hint.setInt32(IMAGE_DEC_PIXEL_FORMAT, static_cast<int32_t>(f));
    const Decoded d = readFile(dpx, hint);
    check(d.error == OM_SUCCESS && d.picture.format == f, "IMAGE_DEC_PIXEL_FORMAT honoured: " + std::to_string(f));
    const Decoded c = readFile(cin, hint);
    check(c.error == OM_SUCCESS && c.picture.format == f, "cineon IMAGE_DEC_PIXEL_FORMAT honoured: " + std::to_string(f));
  }
  // A 10-bit code through float stays exact.
  Dictionary hint;
  hint.setInt32(IMAGE_DEC_PIXEL_FORMAT, static_cast<int32_t>(OM_FORMAT_RGBA_F32));
  const Decoded d = readFile(dpx, hint);
  if (d.error == OM_SUCCESS)
    check(std::lround(f32At(d.picture, 5, 7, 1) * 1023.0f) == static_cast<long>(codeAt(5, 7, 1, 10)), "float output keeps the code");

  // Every input pixel format the encoders take.
  Picture g8(OM_FORMAT_GRAY8, 4, 3), bgra(OM_FORMAT_B8G8R8A8, 4, 3);
  std::memset(g8.planes.data[0], 200, static_cast<size_t>(g8.planes.linesize[0]) * 3);
  std::memset(bgra.planes.data[0], 77, static_cast<size_t>(bgra.planes.linesize[0]) * 3);
  const Decoded grey = readFile(writeFile(OM_CODEC_DPX, OM_CONTAINER_DPX, g8, {}));
  check(grey.track.metadata.getInt32(IMAGE_CHANNELS) == 1, "dpx: a grey picture writes luma");
  check(grey.error == OM_SUCCESS && std::lround(u16At(grey.picture, 1, 1, 0) / 65535.0 * 255.0) == 200, "dpx: grey value");
  check(readFile(writeFile(OM_CODEC_CINEON, OM_CONTAINER_CINEON, bgra, {})).error == OM_SUCCESS, "cineon: BGRA input");
}

} // namespace

int main() {
  registerBuiltInCodecs(&codecs);
  registerBuiltInFormats(&formats);
  if (!codecs.hasEncoder(OM_CODEC_DPX) || !formats.hasDemuxer(OM_CONTAINER_DPX)) {
    std::printf("SKIP: this build has no DPX\n");
    return 0;
  }
  dpxRoundTrips();
  dpxFloat();
  dpxMetadata();
  dpxHandMade();
  cineonRoundTrips();
  cineonHandMade();
  detectionAndHints();
  survivesDamage("dpx", writeFile(OM_CODEC_DPX, OM_CONTAINER_DPX, codePicture(10, false), {}));
  Dictionary packed12;
  packed12.setInt32(IMAGE_ENC_BIT_DEPTH, 12);
  packed12.setInt32(DPX_ENC_PACKING, 0);
  survivesDamage("dpx 12-bit packed", writeFile(OM_CODEC_DPX, OM_CONTAINER_DPX, codePicture(12, true), packed12));
  survivesDamage("cineon", writeFile(OM_CODEC_CINEON, OM_CONTAINER_CINEON, codePicture(10, true), {}));
  std::printf("%d checks, %d failed\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
