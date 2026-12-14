// H.265 pictures whose height is not a multiple of 16 must decode on VA-API exactly as they do in
// software, and the same again after a flush.
//
// The VA-API decoder used to round the context and surfaces up to a multiple of 16 lines. Mesa's
// VCN takes the picture size from the context, so the lines between the coded height and the
// rounded one, which no slice writes, became part of every reference picture: motion vectors that
// point below the picture read whatever those lines held instead of the replicated bottom edge.
// The bottom of every inter picture went wrong and the error spread upwards through the GOP; since
// what those lines hold depends on what the surfaces were used for before, it also changed after a
// seek. The clip scrolls upwards so that its motion vectors point below the picture:
//
//   ffmpeg -f lavfi -i "testsrc2=size=320x184:rate=30,scroll=vertical=0.006" -frames:v 24 \
//     -c:v libx265 -pix_fmt yuv420p -x265-params "keyint=24:bframes=3:wpp=1" h265_320x184_scroll.mkv
//
// Exit codes: 0 pass, 1 fail, 77 skipped (no VA-API H.265 decoder or no software one to compare).

#include <openmedia/codec_api.hpp>
#include <openmedia/codec_registry.hpp>
#include <openmedia/format_api.hpp>
#include <openmedia/format_detector.hpp>
#include <openmedia/format_registry.hpp>
#include <openmedia/io.hpp>

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace openmedia;

namespace {

constexpr int kSkip = 77;

struct Plane {
  uint32_t width_bytes = 0;
  uint32_t height = 0;
  std::vector<uint8_t> bytes;
};

struct Image {
  int64_t pts = 0;
  OMPixelFormat format = OM_FORMAT_NV12;
  uint32_t width = 0;
  uint32_t height = 0;
  std::vector<Plane> planes;
};

auto capture(const Frame& frame, Image& out) -> bool {
  const auto* pic = std::get_if<Picture>(&frame.data);
  if (!pic || !std::holds_alternative<HostPicture>(pic->buffer)) return false;
  out.pts = frame.pts;
  out.format = pic->format;
  out.width = pic->width;
  out.height = pic->height;
  out.planes.clear();
  for (uint32_t p = 0; p < pic->planes.count; ++p) {
    const auto [w, h] = pic->getPlaneDimensions(p);
    Plane plane;
    plane.width_bytes = w * getBytesPerPixel(pic->format, static_cast<uint8_t>(p));
    plane.height = h;
    plane.bytes.resize(static_cast<size_t>(plane.width_bytes) * h);
    for (uint32_t y = 0; y < h; ++y) {
      std::memcpy(plane.bytes.data() + static_cast<size_t>(y) * plane.width_bytes,
                  pic->planes.data[p] + static_cast<size_t>(y) * pic->planes.linesize[p], plane.width_bytes);
    }
    out.planes.push_back(std::move(plane));
  }
  return true;
}

// Luma as 8-bit 4:2:0 samples regardless of layout: the software decoder hands back planar
// 4:2:0, VA-API semi-planar NV12. Chroma is compared as interleaved Cb/Cr pairs.
auto sample(const Image& image, uint32_t plane, uint32_t x, uint32_t y) -> uint8_t {
  return image.planes[plane].bytes[static_cast<size_t>(y) * image.planes[plane].width_bytes + x];
}

auto chroma(const Image& image, uint32_t x, uint32_t y, uint32_t component) -> uint8_t {
  if (image.planes.size() == 2) return sample(image, 1, 2 * x + component, y);
  return sample(image, 1 + component, x, y);
}

// The first line on which two pictures differ, or -1.
auto firstDifference(const Image& a, const Image& b) -> int {
  for (uint32_t y = 0; y < a.height; ++y) {
    for (uint32_t x = 0; x < a.width; ++x) {
      if (sample(a, 0, x, y) != sample(b, 0, x, y)) return static_cast<int>(y);
    }
  }
  for (uint32_t y = 0; y < (a.height + 1) / 2; ++y) {
    for (uint32_t x = 0; x < (a.width + 1) / 2; ++x) {
      for (uint32_t c = 0; c < 2; ++c) {
        if (chroma(a, x, y, c) != chroma(b, x, y, c)) return static_cast<int>(2 * y);
      }
    }
  }
  return -1;
}

auto openDemuxer(const std::string& path, FormatRegistry& formats, Track& video, int& video_index)
    -> std::unique_ptr<Demuxer> {
  auto input = InputStream::createFileStream(path);
  if (!input || !input->isValid()) return nullptr;
  uint8_t probe[2048];
  FormatDetector detector;
  detector.addAllStandard();
  const DetectedFormat detected = detector.detect({probe, input->read(probe)});
  input->seek(0, Whence::BEG);
  const auto* desc = detected.isContainer() ? formats.getFormat(detected.container) : nullptr;
  if (!desc || !desc->isDemuxing()) return nullptr;
  auto demuxer = desc->demuxer_factory();
  if (demuxer->open(std::move(input)) != OM_SUCCESS) return nullptr;
  for (size_t i = 0; i < demuxer->tracks().size(); ++i) {
    if (demuxer->tracks()[i].format.type == OM_MEDIA_VIDEO) {
      video = demuxer->tracks()[i];
      video_index = static_cast<int>(i);
      return demuxer;
    }
  }
  return nullptr;
}

auto makeDecoder(const CodecRegistry& codecs, const Track& track, std::string_view prefix) -> std::unique_ptr<Decoder> {
  for (const CodecDescriptor* desc : codecs.getCodecsByCodecId(track.format.codec_id)) {
    if (!desc->isDecoding() || !desc->name.starts_with(prefix)) continue;
    auto decoder = desc->decoder_factory();
    if (!decoder) continue;
    DecoderOptions options;
    options.format = track.format;
    options.time_base = track.time_base;
    options.extradata = track.extradata;
    if (decoder->configure(options) == OM_SUCCESS) return decoder;
  }
  return nullptr;
}

void receive(Decoder& decoder, std::vector<Image>& out) {
  for (;;) {
    auto result = decoder.receiveFrame();
    if (result.isErr()) return;
    auto received = std::move(result).unwrap();
    if (received.status != ReceivedFrame::Status::Frame) return;
    Image image;
    if (capture(received.frame, image)) out.push_back(std::move(image));
  }
}

// Every picture of the file, from its start.
auto decodeAll(Demuxer& demuxer, int video_index, Decoder& decoder) -> std::vector<Image> {
  std::vector<Image> images;
  demuxer.seek(-1, 0);
  for (;;) {
    auto packet = demuxer.readPacket();
    if (packet.isErr()) break;
    const Packet p = std::move(packet).unwrap();
    if (p.stream_index != video_index) continue;
    while (decoder.sendPacket(p) == OM_CODEC_NEED_MORE_DATA) receive(decoder, images);
    receive(decoder, images);
  }
  if (decoder.sendEndOfStream() == OM_SUCCESS) receive(decoder, images);
  return images;
}

auto compare(const char* pass, const std::vector<Image>& expected, const std::vector<Image>& actual) -> bool {
  if (expected.size() != actual.size()) {
    std::fprintf(stderr, "%s: %zu pictures, the software decoder gave %zu\n", pass, actual.size(), expected.size());
    return false;
  }
  bool ok = true;
  for (size_t i = 0; i < expected.size(); ++i) {
    const Image& e = expected[i];
    const Image& a = actual[i];
    if (e.width != a.width || e.height != a.height || e.pts != a.pts) {
      std::fprintf(stderr, "%s: picture %zu is %ux%u pts %lld, expected %ux%u pts %lld\n", pass, i, a.width, a.height,
                   static_cast<long long>(a.pts), e.width, e.height, static_cast<long long>(e.pts));
      ok = false;
      continue;
    }
    if (const int line = firstDifference(e, a); line >= 0) {
      std::fprintf(stderr, "%s: picture %zu (pts %lld) differs from line %d of %u\n", pass, i,
                   static_cast<long long>(a.pts), line, a.height);
      ok = false;
    }
  }
  return ok;
}

} // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s clip.mkv\n", argv[0]);
    return 1;
  }
  CodecRegistry codecs;
  FormatRegistry formats;
  registerBuiltInCodecs(&codecs);
  registerBuiltInFormats(&formats);

  Track track;
  int video_index = -1;
  auto demuxer = openDemuxer(argv[1], formats, track, video_index);
  if (!demuxer) {
    std::fprintf(stderr, "cannot open %s\n", argv[1]);
    return 1;
  }

  auto software = makeDecoder(codecs, track, "ffmpeg_");
  if (!software) {
    std::fprintf(stderr, "skipped: no software H.265 decoder to compare with\n");
    return kSkip;
  }
  auto hardware = makeDecoder(codecs, track, "vaapi_");
  if (!hardware) {
    std::fprintf(stderr, "skipped: no VA-API H.265 decoder\n");
    return kSkip;
  }

  const auto expected = decodeAll(*demuxer, video_index, *software);
  if (expected.empty()) {
    std::fprintf(stderr, "the software decoder gave no pictures\n");
    return 1;
  }
  if (expected.front().height % 16 == 0) {
    std::fprintf(stderr, "the clip must be a height that is not a multiple of 16\n");
    return 1;
  }

  bool ok = compare("first pass", expected, decodeAll(*demuxer, video_index, *hardware));
  // Again on the same decoder: its surfaces now hold the pictures of the first pass, as they hold
  // whatever was decoded before a seek.
  hardware->flush();
  ok = compare("after flush", expected, decodeAll(*demuxer, video_index, *hardware)) && ok;

  std::printf("%s: %zu pictures of %ux%u\n", ok ? "pass" : "FAIL", expected.size(), expected.front().width,
              expected.front().height);
  return ok ? 0 : 1;
}
