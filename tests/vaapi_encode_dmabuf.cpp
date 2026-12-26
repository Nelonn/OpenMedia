// A VA-API encoder says the size it codes (EncodingInfo::coded_width / coded_height: the picture
// padded to the codec's alignment), and encodes a DMA-BUF picture padded to that size: here a
// VA-API decoder's surface exported as DMA-BUFs (the clip of vaapi_h265_bottom_edge, 320x184,
// coded 320x192 by H.264). The same picture encoded twice from the same buffers gives the same
// packets (the import is cached by the buffer's identity, so the second encode reuses it).
//
// Exit codes: 0 pass, 1 fail, 77 skipped (no VA-API, no H.264 VA-API encoder, no HEVC VA-API
// decoder, or no DMA-BUF export).

#include <openmedia/codec_api.hpp>
#include <openmedia/codec_registry.hpp>
#include <openmedia/format_api.hpp>
#include <openmedia/format_detector.hpp>
#include <openmedia/format_registry.hpp>
#include <openmedia/frame.hpp>
#include <openmedia/hw_drm.hpp>
#include <openmedia/hw_vaapi.h>
#include <openmedia/io.hpp>

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

using namespace openmedia;

namespace {

constexpr int kSkip = 77;

int failures = 0;
void check(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
  }
}

auto openH264(CodecRegistry& codecs, uint32_t width, uint32_t height) -> std::unique_ptr<Encoder> {
  for (const auto* d : codecs.getCodecsByCodecId(OM_CODEC_H264)) {
    if (!d || !d->isEncoding() || std::string(d->name) != "vaapi_h264") continue;
    auto e = d->encoder_factory();
    EncoderOptions o;
    o.format.type = OM_MEDIA_VIDEO;
    o.format.codec_id = OM_CODEC_H264;
    o.format.video.width = width;
    o.format.video.height = height;
    o.format.video.framerate = {25, 1};
    o.format.video.format = OM_FORMAT_NV12;
    o.video_format = {};
    o.video_format.format = OM_FORMAT_NV12;
    o.video_format.width = width;
    o.video_format.height = height;
    o.time_base = {1, 1000};
    o.rate_control.params = CqpParams {26, 28, std::nullopt};
    if (e && e->configure(o) == OM_SUCCESS) return e;
  }
  return nullptr;
}

auto encodeAll(Encoder& e, const std::shared_ptr<HardwarePicture>& hw, uint32_t width, uint32_t height, int frames)
    -> std::vector<std::vector<uint8_t>> {
  std::vector<std::vector<uint8_t>> out;
  for (int i = 0; i < frames; ++i) {
    Picture pic;
    pic.format = OM_FORMAT_NV12;
    pic.width = width;
    pic.height = height;
    pic.buffer = hw;
    Frame f;
    f.pts = i * 40;
    f.dts = f.pts;
    f.data = std::move(pic);
    auto r = e.encode(f);
    if (!r.isOk()) return {};
    for (const Packet& p : r.unwrap()) out.emplace_back(p.bytes.begin(), p.bytes.end());
  }
  auto rest = e.finish();
  if (rest.isOk())
    for (const Packet& p : rest.unwrap()) out.emplace_back(p.bytes.begin(), p.bytes.end());
  return out;
}

} // namespace

int main(int argc, char** argv) {
  if (argc < 2) return 1;
  if (!HWVAAPI_isAvailable()) return kSkip;

  FormatRegistry formats;
  registerBuiltInFormats(&formats);
  CodecRegistry codecs;
  registerBuiltInCodecs(&codecs);

  // The coded size.
  auto probe = openH264(codecs, 320, 184);
  if (!probe) return kSkip;
  const EncodingInfo info = probe->getInfo();
  check(info.coded_width == 320, "coded width 320 (already a multiple of 16)");
  check(info.coded_height == 192, "coded height 184 rounded up to 192");
  probe.reset();

  // A DMA-BUF picture: a decoded surface, exported.
  auto input = InputStream::createFileStream(argv[1]);
  if (!input || !input->isValid()) return 1;
  uint8_t head[2048];
  FormatDetector detector;
  detector.addAllStandard();
  const DetectedFormat detected = detector.detect({head, input->read(head)});
  input->seek(0, Whence::BEG);
  const auto* desc = detected.isContainer() ? formats.getFormat(detected.container) : nullptr;
  if (!desc || !desc->isDemuxing()) return 1;
  auto demuxer = desc->demuxer_factory();
  if (demuxer->open(std::move(input)) != OM_SUCCESS) return 1;
  int video = -1;
  for (size_t i = 0; i < demuxer->tracks().size(); ++i)
    if (demuxer->tracks()[i].format.type == OM_MEDIA_VIDEO) video = static_cast<int>(i);
  if (video < 0) return 1;
  const Track& track = demuxer->tracks()[static_cast<size_t>(video)];
  std::unique_ptr<Decoder> decoder;
  for (const auto* d : codecs.getCodecsByCodecId(track.format.codec_id)) {
    if (!d || !d->isDecoding() || std::string(d->name).rfind("vaapi_", 0) != 0) continue;
    auto candidate = d->decoder_factory();
    DecoderOptions options;
    options.format = track.format;
    options.time_base = track.time_base;
    options.extradata = track.extradata;
    options.hardware_output = true;
    if (candidate && candidate->configure(options) == OM_SUCCESS) {
      decoder = std::move(candidate);
      break;
    }
  }
  if (!decoder) return kSkip;
  std::shared_ptr<HardwarePicture> held;
  uint32_t width = 0, height = 0;
  while (!held) {
    auto packet = demuxer->readPacket();
    if (packet.isErr()) break;
    const Packet p = std::move(packet).unwrap();
    if (p.stream_index != video) continue;
    auto frames = decoder->decode(p);
    if (!frames.isOk()) continue;
    for (const Frame& f : frames.unwrap()) {
      const auto* pic = std::get_if<Picture>(&f.data);
      if (!pic || held) continue;
      if (auto* hw = std::get_if<std::shared_ptr<HardwarePicture>>(&pic->buffer); hw && *hw) {
        held = *hw;
        width = pic->width;
        height = pic->height;
      }
    }
  }
  const auto* va = dynamic_cast<const VAAPIHardwarePicture*>(held.get());
  if (!va) return kSkip;
  OMVAAPIContext* ctx = HWVAAPIContext_create(OMVAAPIInit {va->display(), -1});
  if (!ctx) return 1;
  OMVAAPIExportedSurface out {};
  if (!HWVAAPIContext_exportSurface(ctx, va->surface(), &out) || out.layer_count != 2 || out.fd_count != 1) {
    // (Mesa's encoders take both planes from one buffer only.)
    std::fprintf(stderr, "skip: %s\n", out.error[0] ? out.error : "the surface is not one NV12 buffer");
    for (int k = 0; k < out.fd_count; ++k) close(out.fds[k]);
    HWVAAPIContext_delete(ctx);
    return kSkip;
  }
  auto drm = std::make_shared<DrmPrimePicture>();
  drm->fourcc = 'N' | ('V' << 8) | ('1' << 16) | ('2' << 24);
  drm->modifier = out.modifier;
  drm->width = width;
  drm->height = height;
  drm->buffer_width = width;
  drm->buffer_height = (out.layers[1].offset - out.layers[0].offset) / out.layers[0].pitch;  // the surface's rows
  drm->plane_count = 2;
  for (int i = 0; i < 2; ++i) drm->planes[i] = {out.layers[i].fd, out.layers[i].offset, out.layers[i].pitch};

  auto a = openH264(codecs, width, height);
  auto b = openH264(codecs, width, height);
  check(a && b, "two encoders");
  if (a && b) {
    check(a->getInfo().coded_height == 192, "the clip codes at 192 rows");
    const auto first = encodeAll(*a, drm, width, height, 3);
    const auto second = encodeAll(*b, drm, width, height, 3);
    check(!first.empty(), "a DMA-BUF picture encodes");
    check(first == second, "the same buffers give the same packets");
  }
  for (int k = 0; k < out.fd_count; ++k) close(out.fds[k]);
  HWVAAPIContext_delete(ctx);
  if (failures == 0) std::printf("vaapi_encode_dmabuf: pass\n");
  return failures == 0 ? 0 : 1;
}
