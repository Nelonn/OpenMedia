// Every H.264 decoder says the same of a stream's colour: what its SPS says, and "unknown" when it
// says nothing. Which matrix an untagged picture gets is for whoever shows it to decide, once; the
// OpenH264 decoder used to claim BT.709 for every stream while the hardware ones said unknown, so
// one file had two sets of colours.
//
// The streams are written here with the OpenH264 encoder (no data files).
//
// Exit codes: 0 pass, 1 fail, 77 skipped (no OpenH264).

#include <openmedia/codec_api.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/codec_registry.hpp>
#include <openmedia/frame.hpp>
#include <openmedia/packet.hpp>
#include <openmedia/video.hpp>

#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace openmedia;

namespace {

constexpr uint32_t kWidth = 320, kHeight = 192;

struct Case {
  const char* name;
  int matrix; // H.273 code; 0: no colour description at all
  OMColorSpace space;
};

auto encodeStream(const CodecDescriptor& codec, int matrix, std::vector<Packet>& out) -> bool {
  EncoderOptions options;
  options.format.type = OM_MEDIA_VIDEO;
  options.format.codec_id = OM_CODEC_H264;
  options.video_format.format = OM_FORMAT_YUV420P;
  options.video_format.width = kWidth;
  options.video_format.height = kHeight;
  options.format.video.framerate = {25, 1};
  options.time_base = {1, 25};
  options.rate_control.params = VbrParams {.bitrate = {.target_bitrate = 1'000'000}};
  if (matrix != 0) {
    options.extra.setBool(OPENH264_ENC_VIDEO_SIGNAL_TYPE_PRESENT, true);
    options.extra.setBool(OPENH264_ENC_COLOR_DESCRIPTION_PRESENT, true);
    options.extra.setInt32(OPENH264_ENC_COLOR_PRIMARIES, matrix);
    options.extra.setInt32(OPENH264_ENC_TRANSFER_CHARACTERISTICS, matrix);
    options.extra.setInt32(OPENH264_ENC_COLOR_MATRIX, matrix);
  }
  auto encoder = codec.encoder_factory();
  if (!encoder || encoder->configure(options) != OM_SUCCESS) return false;
  for (int f = 0; f < 3; ++f) {
    Picture picture(OM_FORMAT_YUV420P, kWidth, kHeight);
    for (uint32_t p = 0; p < 3; ++p) {
      const auto [w, h] = picture.getPlaneDimensions(p);
      for (uint32_t y = 0; y < h; ++y)
        std::memset(picture.planes.data[p] + static_cast<size_t>(y) * picture.planes.linesize[p], p == 0 ? 81 : p == 1 ? 90 : 240, w);
    }
    Frame frame;
    frame.pts = frame.dts = f;
    frame.data = std::move(picture);
    auto packets = encoder->encode(frame);
    if (packets.isErr()) return false;
    for (Packet& packet : packets.unwrap()) out.push_back(std::move(packet));
  }
  return !out.empty();
}

// The first picture's colour space; nothing when this decoder does not open or decode here.
auto decodedSpace(const CodecDescriptor& codec, const std::vector<Packet>& packets) -> std::optional<OMColorSpace> {
  DecoderOptions options;
  options.format.type = OM_MEDIA_VIDEO;
  options.format.codec_id = OM_CODEC_H264;
  options.format.video.width = kWidth;
  options.format.video.height = kHeight;
  // The container says nothing.
  options.format.video.color_space = OM_COLOR_SPACE_UNKNOWN;
  options.format.video.transfer_char = OM_TRANSFER_UNKNOWN;
  options.format.video.color_primaries = OM_PRIMARIES_UNKNOWN;
  options.format.video.color_range = OM_COLOR_RANGE_UNSPECIFIED;
  auto decoder = codec.decoder_factory();
  if (!decoder || decoder->configure(options) != OM_SUCCESS) return std::nullopt;
  const auto first = [](std::vector<Frame>& frames) -> std::optional<OMColorSpace> {
    for (Frame& frame : frames)
      if (const auto* picture = std::get_if<Picture>(&frame.data)) return picture->color_space;
    return std::nullopt;
  };
  for (const Packet& packet : packets) {
    auto frames = decoder->decode(packet);
    if (frames.isErr()) return std::nullopt;
    if (auto space = first(frames.unwrap())) return space;
  }
  Packet end;
  auto rest = decoder->decode(end);
  return rest.isErr() ? std::nullopt : first(rest.unwrap());
}

} // namespace

int main() {
  CodecRegistry codecs;
  registerBuiltInCodecs(&codecs);
  const CodecDescriptor* encoder = nullptr;
  for (const CodecDescriptor* d : codecs.getCodecsByCodecId(OM_CODEC_H264))
    if (d && d->encoder_factory && std::string_view(d->name) == "openh264") encoder = d;
  const Case cases[] = {
      {"untagged", 0, OM_COLOR_SPACE_UNKNOWN},
      {"bt709", 1, OM_COLOR_SPACE_BT709},
      {"bt601", 6, OM_COLOR_SPACE_BT601},
  };
  int failures = 0, openh264 = 0;
  for (const Case& c : cases) {
    std::vector<Packet> packets;
    if (!encoder || !encodeStream(*encoder, c.matrix, packets)) {
      std::printf("h264_color_tags: SKIP (no OpenH264)\n");
      return 77;
    }
    for (const CodecDescriptor* d : codecs.getCodecsByCodecId(OM_CODEC_H264)) {
      if (!d || !d->decoder_factory) continue;
      const auto space = decodedSpace(*d, packets);
      if (!space) continue;
      const bool ok = *space == c.space;
      const std::string name(d->name);
      std::printf("%s %s: %s says %d (expected %d)\n", ok ? "ok  " : "FAIL", c.name, name.c_str(), static_cast<int>(*space),
                  static_cast<int>(c.space));
      failures += ok ? 0 : 1;
      openh264 += name == "openh264" ? 1 : 0;
    }
  }
  if (openh264 != 3) {
    std::fprintf(stderr, "FAIL: the OpenH264 decoder gave %d of 3 streams\n", openh264);
    ++failures;
  }
  return failures == 0 ? 0 : 1;
}
