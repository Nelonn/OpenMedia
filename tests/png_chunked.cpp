// The PNG encoder's chunked image data (PNG_ENC_CHUNKED, the default): bands of rows filtered and
// deflated in parallel, an IDAT chunk each. For every layout the encoder takes (RGBA8, BGRA8,
// RGBA64, grey 8 and 16, alpha stripped) and for filter and level settings: the file decodes to
// exactly the pixels libpng's own single stream (PNG_ENC_CHUNKED false) decodes to, and to the
// picture's own pixels; it is the same file whatever the thread count; it has several IDAT chunks
// and a valid zlib stream (the decoder checks the adler32).
//
// Exit codes: 0 pass, 1 fail.

#include <openmedia/codec_api.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/codec_registry.hpp>
#include <openmedia/format_api.hpp>
#include <openmedia/format_registry.hpp>
#include <openmedia/frame.hpp>
#include <openmedia/io.hpp>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace openmedia;

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
  }
}

CodecRegistry codecs;
FormatRegistry formats;

auto encode(const Picture& pic, const Dictionary& extra) -> std::vector<uint8_t> {
  auto e = codecs.createEncoder(OM_CODEC_PNG);
  if (!e) return {};
  EncoderOptions o;
  o.format.type = OM_MEDIA_VIDEO;
  o.format.codec_id = OM_CODEC_PNG;
  o.video_format = {};
  o.video_format.format = pic.format;
  o.video_format.width = pic.width;
  o.video_format.height = pic.height;
  o.extra = extra;
  if (e->configure(o) != OM_SUCCESS) return {};
  Frame f;
  f.data = pic;
  auto r = e->encode(f);
  if (!r.isOk() || r.unwrap().size() != 1) return {};
  const auto bytes = r.unwrap()[0].bytes;
  return {bytes.begin(), bytes.end()};
}

// The decoded picture's rows (at the decoder's own depth), packed.
auto decode(const std::vector<uint8_t>& bytes, OMPixelFormat& format) -> std::vector<uint8_t> {
  const auto* f = formats.getFormat(OM_CONTAINER_PNG);
  if (!f || !f->isDemuxing()) return {};
  auto demuxer = f->demuxer_factory();
  if (demuxer->open(InputStream::createMemoryStream(bytes)) != OM_SUCCESS) return {};
  const Track track = demuxer->tracks().at(0);
  auto packet = demuxer->readPacket();
  if (packet.isErr()) return {};
  auto d = codecs.createDecoder(track.format.codec_id);
  DecoderOptions options;
  options.format = track.format;
  if (!d || d->configure(options) != OM_SUCCESS) return {};
  auto frames = d->decode(packet.unwrap());
  if (frames.isErr()) return {};
  auto list = std::move(frames).unwrap();
  if (list.size() != 1 || !std::holds_alternative<Picture>(list[0].data)) return {};
  const Picture& p = std::get<Picture>(list[0].data);
  format = p.format;
  std::vector<uint8_t> out;
  const uint32_t planes = getNumPlanes(p.format);
  for (uint32_t i = 0; i < planes; ++i) {
    const auto dims = p.getPlaneDimensions(i);
    const size_t row = static_cast<size_t>(dims.first) * getBytesPerPixel(p.format, i);
    for (uint32_t y = 0; y < dims.second; ++y) {
      const uint8_t* r = p.planes.data[i] + static_cast<size_t>(y) * p.planes.linesize[i];
      out.insert(out.end(), r, r + row);
    }
  }
  return out;
}

auto idatCount(const std::vector<uint8_t>& png) -> int {
  int n = 0;
  for (size_t at = 8; at + 12 <= png.size();) {
    const uint32_t len = (uint32_t(png[at]) << 24) | (uint32_t(png[at + 1]) << 16) | (uint32_t(png[at + 2]) << 8) | png[at + 3];
    if (std::memcmp(png.data() + at + 4, "IDAT", 4) == 0) ++n;
    at += 12 + len;
  }
  return n;
}

// A picture with smooth areas, edges and noise, so every filter gets chosen somewhere.
auto picture(OMPixelFormat format, uint32_t w, uint32_t h) -> Picture {
  Picture pic(format, w, h);
  uint32_t seed = 12345;
  const uint32_t bpp = getBytesPerPixel(format, 0);
  for (uint32_t y = 0; y < h; ++y) {
    uint8_t* row = pic.planes.data[0] + static_cast<size_t>(y) * pic.planes.linesize[0];
    for (uint32_t x = 0; x < w * bpp; ++x) {
      seed = seed * 1664525u + 1013904223u;
      const uint32_t px = x / bpp;
      uint8_t v = static_cast<uint8_t>((px * 3 + y * 2 + (x % bpp) * 40) & 0xFF);
      if (px > w / 2) v = static_cast<uint8_t>(seed >> 24);
      if (y > h * 3 / 4) v = static_cast<uint8_t>(((px / 16 + y / 16) & 1) ? 230 : 20);
      row[x] = v;
    }
  }
  return pic;
}

} // namespace

int main() {
  registerBuiltInCodecs(&codecs);
  registerBuiltInFormats(&formats);
  if (!codecs.hasEncoder(OM_CODEC_PNG)) {
    std::printf("png_chunked: no PNG encoder in this build (skipped)\n");
    return 0;
  }
  struct Case {
    OMPixelFormat format;
    bool strip;
    const char* name;
  };
  const Case cases[] = {{OM_FORMAT_R8G8B8A8, false, "RGBA8"}, {OM_FORMAT_B8G8R8A8, false, "BGRA8"}, {OM_FORMAT_RGBA64, false, "RGBA64"},
                        {OM_FORMAT_GRAY8, false, "GRAY8"},    {OM_FORMAT_GRAY16, false, "GRAY16"},  {OM_FORMAT_R8G8B8A8, true, "RGB8 (alpha stripped)"},
                        {OM_FORMAT_RGBA64, true, "RGB16 (alpha stripped)"}};
  struct Setting {
    int level;   // -1: unset
    int filters; // -1: unset
    const char* name;
  };
  const Setting settings[] = {{-1, -1, "defaults"}, {1, 0x20, "level 1 + Up"}, {9, 0xF8, "level 9 + all"}, {0, 0x08, "stored + None"}};
  for (const Case& c : cases) {
    // Odd sizes: a short last band, rows that are not a multiple of anything.
    const uint32_t w = c.format == OM_FORMAT_GRAY8 ? 1201 : 613, h = 517;
    const Picture pic = picture(c.format, w, h);
    for (const Setting& st : settings) {
      Dictionary base;
      if (c.strip) base.setBool(PNG_ENC_STRIP_ALPHA, true);
      if (st.level >= 0) base.setInt32(PNG_ENC_COMPRESSION_LEVEL, st.level);
      if (st.filters >= 0) base.setInt32(PNG_ENC_FILTERS, st.filters);
      Dictionary one = base, four = base, libpng = base;
      one.setInt32(CODEC_THREADS, 1);
      four.setInt32(CODEC_THREADS, 4);
      libpng.setBool(PNG_ENC_CHUNKED, false);
      const std::string what = std::string(c.name) + ", " + st.name;
      const std::vector<uint8_t> a = encode(pic, one), b = encode(pic, four), ref = encode(pic, libpng), dflt = encode(pic, base);
      check(!a.empty() && !b.empty() && !ref.empty(), what + ": encodes");
      if (a.empty() || b.empty() || ref.empty()) continue;
      check(a == b && a == dflt, what + ": the same file on 1, 4 and the automatic thread count");
      check(idatCount(a) > 1, what + ": several IDAT chunks (" + std::to_string(idatCount(a)) + ")");
      check(idatCount(ref) >= 1, what + ": libpng's file has its IDAT");
      OMPixelFormat fa = OM_FORMAT_UNKNOWN, fr = OM_FORMAT_UNKNOWN;
      const std::vector<uint8_t> da = decode(a, fa), dr = decode(ref, fr);
      check(!da.empty() && da == dr && fa == fr, what + ": decodes to libpng's pixels");
      if (st.level == 6 || st.level < 0)
        std::printf("  %-24s %-14s chunked %7zu bytes, libpng %7zu (%+.2f%%)\n", c.name, st.name, a.size(), ref.size(),
                    100.0 * (static_cast<double>(a.size()) / static_cast<double>(ref.size()) - 1.0));
    }
    // The decoded pixels are the picture's own (8-bit RGBA: the decoder gives RGBA8 back).
    if (c.format == OM_FORMAT_R8G8B8A8 && !c.strip) {
      OMPixelFormat f = OM_FORMAT_UNKNOWN;
      const std::vector<uint8_t> d = decode(encode(pic, {}), f);
      std::vector<uint8_t> want;
      for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* r = pic.planes.data[0] + static_cast<size_t>(y) * pic.planes.linesize[0];
        want.insert(want.end(), r, r + static_cast<size_t>(w) * 4);
      }
      check(f == OM_FORMAT_R8G8B8A8 && d == want, "RGBA8: decodes to the picture's pixels");
    }
  }
  // A small picture (one band) is libpng's file as it was.
  {
    const Picture small = picture(OM_FORMAT_R8G8B8A8, 64, 48);
    Dictionary libpng;
    libpng.setBool(PNG_ENC_CHUNKED, false);
    check(encode(small, {}) == encode(small, libpng), "a one-band picture is written by libpng");
  }
  if (failures == 0) std::printf("png_chunked: pass\n");
  return failures == 0 ? 0 : 1;
}
