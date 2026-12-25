// A VA-API decoder's surface exported as DMA-BUFs through HWVAAPIContext_exportSurface: two layers
// (luma, chroma) with valid descriptors and pitches, one modifier; plus the vendor string and the
// decode profiles of the display. Uses the clip of vaapi_h265_bottom_edge.
//
// Exit codes: 0 pass, 1 fail, 77 skipped (no VA-API, no H.265 VA-API decoder, or no DMA-BUF export).

#include <openmedia/codec_api.hpp>
#include <openmedia/codec_registry.hpp>
#include <openmedia/format_api.hpp>
#include <openmedia/format_detector.hpp>
#include <openmedia/format_registry.hpp>
#include <openmedia/hw_vaapi.h>
#include <openmedia/io.hpp>

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <unistd.h>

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

} // namespace

int main(int argc, char** argv) {
  if (argc < 2) return 1;
  if (!HWVAAPI_isAvailable()) return kSkip;

  FormatRegistry formats;
  registerBuiltInFormats(&formats);
  CodecRegistry codecs;
  registerBuiltInCodecs(&codecs);

  auto input = InputStream::createFileStream(argv[1]);
  if (!input || !input->isValid()) return 1;
  uint8_t probe[2048];
  FormatDetector detector;
  detector.addAllStandard();
  const DetectedFormat detected = detector.detect({probe, input->read(probe)});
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
  const auto take = [&](const Frame& frame) {
    const auto* pic = std::get_if<Picture>(&frame.data);
    if (!pic || held) return;
    if (auto* hw = std::get_if<std::shared_ptr<HardwarePicture>>(&pic->buffer); hw && *hw) {
      held = *hw;
      width = pic->width;
      height = pic->height;
    }
  };
  while (!held) {
    auto packet = demuxer->readPacket();
    if (packet.isErr()) break;
    const Packet p = std::move(packet).unwrap();
    if (p.stream_index != video) continue;
    auto frames = decoder->decode(p);
    if (frames.isOk())
      for (const Frame& f : frames.unwrap()) take(f);
  }
  const auto* va = dynamic_cast<const VAAPIHardwarePicture*>(held.get());
  if (!va) return kSkip; // the decoder copied to host memory

  OMVAAPIContext* ctx = HWVAAPIContext_create(OMVAAPIInit {va->display(), -1});
  check(ctx != nullptr, "a context over the decoder's display");
  if (!ctx) return 1;

  const char* names[64] = {};
  const int n = HWVAAPIContext_queryDecodeProfiles(ctx, names, 64);
  bool hevc = false;
  for (int i = 0; i < n; ++i) hevc = hevc || std::strcmp(names[i], "HEVC Main") == 0;
  check(hevc, "the display lists HEVC Main among its decode profiles");
  check(HWVAAPIContext_getVendor(ctx) != nullptr, "a vendor string (maybe empty)");

  OMVAAPIExportedSurface out {};
  const int ok = HWVAAPIContext_exportSurface(ctx, va->surface(), &out);
  if (!ok && std::strstr(out.error, "vaExportSurfaceHandle") != nullptr && out.fd_count == 0) {
    std::fprintf(stderr, "skip: %s\n", out.error);
    HWVAAPIContext_delete(ctx);
    return kSkip;
  }
  check(ok == 1, out.error);
  check(out.error[0] == '\0', "no error text on success");
  check(out.layer_count == 2, "NV12 exports as two layers");
  check(out.fd_count >= 1, "at least one DMA-BUF");
  for (int i = 0; i < out.layer_count && i < 2; ++i) {
    const OMVAAPIExportedLayer& l = out.layers[i];
    check(l.fd >= 0, "a layer has a descriptor");
    bool listed = false;
    for (int k = 0; k < out.fd_count; ++k) listed = listed || out.fds[k] == l.fd;
    check(listed, "a layer's descriptor is one of fds");
    check(l.pitch >= (i == 0 ? width : (width + 1) / 2 * 2), "the pitch holds a row");
    check(l.drm_format != 0, "a layer has a DRM format");
  }
  (void)height;
  for (int k = 0; k < out.fd_count; ++k) close(out.fds[k]);

  // A bad surface fails with a reason and no descriptors to close.
  OMVAAPIExportedSurface bad {};
  check(HWVAAPIContext_exportSurface(ctx, 0xfffffff0u, &bad) == 0, "an invalid surface fails");
  check(bad.error[0] != '\0', "with a reason");
  check(bad.fd_count == 0, "and nothing to close");

  HWVAAPIContext_delete(ctx);
  if (failures == 0) std::printf("vaapi_export_surface: pass\n");
  return failures == 0 ? 0 : 1;
}
