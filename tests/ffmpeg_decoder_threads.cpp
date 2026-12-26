// OpenMedia's FFmpeg decoders run codec threads when asked (CODEC_THREADS; CODEC_DEC_LOW_DELAY
// for slice threads only, no frames of latency): every picture of the file must come out the
// same, byte for byte and in order, as from one thread -- frame threads included.
//
// Exit codes: 0 pass, 1 fail, 77 skipped (no FFmpeg H.265 decoder, or it takes no threads).

#include <openmedia/codec_api.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/codec_registry.hpp>
#include <openmedia/format_api.hpp>
#include <openmedia/format_detector.hpp>
#include <openmedia/format_registry.hpp>
#include <openmedia/io.hpp>

#include <algorithm>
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

// The FFmpeg H.265 decoder with `threads` codec threads (-1: not asked), or null.
auto makeDecoder(const CodecRegistry& codecs, const Track& track, int threads, bool low_delay, bool& takes_threads)
    -> std::unique_ptr<Decoder> {
  for (const CodecDescriptor* desc : codecs.getCodecsByCodecId(track.format.codec_id)) {
    if (!desc->isDecoding() || !desc->name.starts_with("ffmpeg_")) continue;
    takes_threads = std::find(desc->options.begin(), desc->options.end(), CODEC_THREADS) != desc->options.end();
    auto decoder = desc->decoder_factory();
    if (!decoder) continue;
    DecoderOptions options;
    options.format = track.format;
    options.time_base = track.time_base;
    options.extradata = track.extradata;
    if (threads >= 0) {
      options.extra.setInt32(CODEC_THREADS, threads);
      options.extra.setBool(CODEC_DEC_LOW_DELAY, low_delay);
    }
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

auto same(const Image& a, const Image& b) -> bool {
  if (a.pts != b.pts || a.width != b.width || a.height != b.height || a.format != b.format || a.planes.size() != b.planes.size())
    return false;
  for (size_t p = 0; p < a.planes.size(); ++p)
    if (a.planes[p].bytes != b.planes[p].bytes) return false;
  return true;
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
  bool takes = false;
  auto one = makeDecoder(codecs, track, 1, false, takes);
  if (!one) {
    std::fprintf(stderr, "skipped: no FFmpeg H.265 decoder\n");
    return kSkip;
  }
  if (!takes) {
    std::fprintf(stderr, "skipped: the FFmpeg H.265 decoder lists no CODEC_THREADS option\n");
    return kSkip;
  }
  const auto expected = decodeAll(*demuxer, video_index, *one);
  if (expected.size() < 2) {
    std::fprintf(stderr, "the decoder gave %zu pictures\n", expected.size());
    return 1;
  }
  bool ok = true;
  struct Case {
    const char* name;
    int threads;
    bool low_delay;
  };
  for (const Case c : {Case {"frame threads x4", 4, false}, Case {"slice threads x4", 4, true}, Case {"automatic (0)", 0, false},
                       Case {"not asked", -1, false}}) {
    auto decoder = makeDecoder(codecs, track, c.threads, c.low_delay, takes);
    if (!decoder) {
      std::fprintf(stderr, "%s: the decoder did not open\n", c.name);
      ok = false;
      continue;
    }
    for (int pass = 0; pass < 2; ++pass) {  // and again after a flush (frame threads drain)
      if (pass == 1) decoder->flush();
      const auto got = decodeAll(*demuxer, video_index, *decoder);
      if (got.size() != expected.size()) {
        std::fprintf(stderr, "%s (pass %d): %zu pictures, one thread gave %zu\n", c.name, pass, got.size(), expected.size());
        ok = false;
        continue;
      }
      for (size_t i = 0; i < got.size(); ++i)
        if (!same(expected[i], got[i])) {
          std::fprintf(stderr, "%s (pass %d): picture %zu (pts %lld) differs\n", c.name, pass, i, static_cast<long long>(got[i].pts));
          ok = false;
          break;
        }
    }
  }
  std::printf("%s: %zu pictures of %ux%u\n", ok ? "pass" : "FAIL", expected.size(), expected.front().width, expected.front().height);
  return ok ? 0 : 1;
}
