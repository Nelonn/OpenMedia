// Without NVIDIA's driver (the common case: an AMD or Intel machine), asking for CUDA fails
// quietly: HWCudaContext_create returns null and nvenc_h264 does not open, with nothing logged and
// nothing printed to stderr (ffnvcodec's loader used to print "Cannot load libcuda.so.1", OpenMedia
// "Failed to load CUDA functions"), and a second try does the same.
//
// Exit codes: 0 pass, 1 fail, 77 skipped (an NVIDIA device is here, or not a POSIX system).

#include <openmedia/codec_api.hpp>
#include <openmedia/codec_registry.hpp>
#include <openmedia/hw_cuda.h>
#include <openmedia/log.hpp>

#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace openmedia;

namespace {

constexpr int kSkip = 77;

std::mutex g_mutex;
std::vector<std::string> g_logged;

class Collector final : public Logger {
public:
  void log(OMLogCategory, OMLogLevel, std::string_view message) override {
    std::lock_guard lock(g_mutex);
    g_logged.emplace_back(message);
  }
};

#if !defined(_WIN32)
auto exists(const char* path) -> bool {
  struct stat st {};
  return ::stat(path, &st) == 0;
}
#endif

} // namespace

int main() {
#if defined(_WIN32)
  return kSkip;
#else
  bool nvidia = exists("/dev/nvidiactl") || exists("/dev/dxg");
  for (int i = 0; i < 16 && !nvidia; ++i) nvidia = exists(("/dev/nvidia" + std::to_string(i)).c_str());
  if (nvidia) {
    std::printf("SKIP: an NVIDIA device is here\n");
    return kSkip;
  }
  setLogger(std::make_unique<Collector>());

  // stderr into a file for the duration.
  char path[] = "/tmp/openmedia-nvidia-quiet-XXXXXX";
  const int capture = ::mkstemp(path);
  if (capture < 0) return 1;
  std::fflush(stderr);
  const int saved = ::dup(2);
  ::dup2(capture, 2);

  int failures = 0;
  for (int attempt = 0; attempt < 2; ++attempt) {
    if (OMCudaContext* context = HWCudaContext_create(OMCudaInit {0, nullptr})) {
      HWCudaContext_delete(context);
      ++failures;
    }
  }
  CodecRegistry codecs;
  registerBuiltInCodecs(&codecs);
  bool nvenc_opened = false;
  if (const CodecDescriptor* d = codecs.getCodecByName("nvenc_h264"); d && d->encoder_factory) {
    if (std::unique_ptr<Encoder> encoder = d->encoder_factory()) {
      EncoderOptions options;
      options.format.type = OM_MEDIA_VIDEO;
      options.format.codec_id = OM_CODEC_H264;
      options.format.video.width = 256;
      options.format.video.height = 144;
      options.format.video.framerate = {25, 1};
      options.format.video.format = OM_FORMAT_NV12;
      options.video_format = {};
      options.video_format.format = OM_FORMAT_NV12;
      options.video_format.width = 256;
      options.video_format.height = 144;
      options.time_base = {1, 25};
      options.rate_control.params = VbrParams {.bitrate = {.target_bitrate = 500000}};
      nvenc_opened = encoder->configure(options) == OM_SUCCESS;
    }
  }

  std::fflush(stderr);
  ::dup2(saved, 2);
  ::close(saved);
  const off_t printed = ::lseek(capture, 0, SEEK_END);
  std::string text(static_cast<size_t>(printed > 0 ? std::min<off_t>(printed, 2000) : 0), '\0');
  if (!text.empty()) ::pread(capture, text.data(), text.size(), 0);
  ::close(capture);
  ::unlink(path);

  if (failures) std::fprintf(stderr, "FAIL: a CUDA context was made without an NVIDIA device\n");
  if (nvenc_opened) {
    std::fprintf(stderr, "FAIL: nvenc_h264 opened without an NVIDIA device\n");
    ++failures;
  }
  if (!text.empty()) {
    std::fprintf(stderr, "FAIL: printed to stderr: %s\n", text.c_str());
    ++failures;
  }
  std::lock_guard lock(g_mutex);
  for (const std::string& m : g_logged) {
    std::fprintf(stderr, "FAIL: logged: %s\n", m.c_str());
    ++failures;
  }
  if (!failures) std::printf("ok\n");
  return failures ? 1 : 0;
#endif
}
