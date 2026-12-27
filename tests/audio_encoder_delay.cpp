// EncodingInfo::encoder_delay: the frames a decoder puts out ahead of the first one encoded. A
// caller hands them to the muxer as ENCODER_DELAY, so a wrong number is sound out of step with the
// picture. AAC-LC has a known one; Opus is measured, by where a burst of noise comes out.
//
// Exit codes: 0 pass, 1 fail.

#include <openmedia/codec_api.hpp>
#include <openmedia/codec_registry.hpp>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace openmedia;

namespace {

constexpr uint32_t RATE = 48000;
constexpr uint32_t FRAME = 960;    // 20 ms, an Opus frame
constexpr size_t TOTAL = RATE / 2;
constexpr size_t BURST_AT = 9600, BURST = 4800;
constexpr size_t MAX_LAG = 4000;

int failures = 0;

void fail(const std::string& what) {
  std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  ++failures;
}

auto encoderFor(OMCodecId codec, uint32_t channels, OMSampleFormat samples, const CodecRegistry& codecs) -> std::unique_ptr<Encoder> {
  auto encoder = codecs.createEncoder(codec);
  if (!encoder) return nullptr;
  const uint8_t bits = samples == OM_SAMPLE_S16 ? 16 : 32;
  EncoderOptions options;
  options.format.type = OM_MEDIA_AUDIO;
  options.format.codec_id = codec;
  options.format.audio.sample_rate = RATE;
  options.format.audio.channels = channels;
  options.format.audio.bit_depth = bits;
  options.audio_format = {};
  options.audio_format.sample_format = samples;
  options.audio_format.bits_per_sample = bits;
  options.audio_format.sample_rate = RATE;
  options.audio_format.channels = channels;
  options.time_base = {1, static_cast<int32_t>(RATE)};
  BitrateParams bitrate {};
  bitrate.target_bitrate = 128000;
  options.rate_control.params = CbrParams {bitrate};
  if (encoder->configure(options) != OM_SUCCESS) return nullptr;
  return encoder;
}

// Mono: silence with a burst of noise in it.
auto burst() -> std::vector<int16_t> {
  std::vector<int16_t> out(TOTAL, 0);
  uint32_t seed = 1;
  double low = 0;
  for (size_t i = 0; i < BURST; ++i) {
    seed = seed * 1664525u + 1013904223u;
    const double white = static_cast<double>(seed >> 16) / 32768.0 - 1.0;
    low += (white - low) * 0.3;  // the band a codec keeps
    out[BURST_AT + i] = static_cast<int16_t>(low * 16000);
  }
  return out;
}

void append(std::vector<float>& out, const AudioSamples& s) {
  const uint32_t channels = s.format.channels;
  const uint8_t* bytes = s.buffer->bytes().data();
  for (uint32_t i = 0; i < s.nb_samples; ++i) {
    const size_t at = s.format.planar ? i : static_cast<size_t>(i) * channels;
    const uint8_t* base = s.format.planar ? reinterpret_cast<const uint8_t*>(s.planes.data[0]) : bytes;
    if (s.format.sample_format == OM_SAMPLE_F32) {
      float v = 0;
      std::memcpy(&v, base + at * sizeof(float), sizeof(float));
      out.push_back(v);
    } else {
      int16_t v = 0;
      std::memcpy(&v, base + at * sizeof(int16_t), sizeof(int16_t));
      out.push_back(static_cast<float>(v) / 32768.0f);
    }
  }
}

void opusDelayIsMeasured(const CodecRegistry& codecs) {
  auto encoder = encoderFor(OM_CODEC_OPUS, 1, OM_SAMPLE_S16, codecs);
  if (!encoder) {
    std::printf("skip: no Opus encoder in this build takes 16-bit sound\n");
    return;
  }
  const EncodingInfo info = encoder->getInfo();
  if (info.encoder_delay == 0) return fail("Opus: no encoder delay stated");
  if (info.extradata.size() < 19) return fail("Opus: no OpusHead");
  const uint32_t pre_skip = info.extradata[10] | static_cast<uint32_t>(info.extradata[11]) << 8;
  if (pre_skip != info.encoder_delay) {
    fail("Opus: OpusHead's pre-skip is " + std::to_string(pre_skip) + ", the delay " + std::to_string(info.encoder_delay));
  }

  auto decoder = codecs.createDecoder(OM_CODEC_OPUS);
  if (!decoder) {
    std::printf("skip: no Opus decoder in this build\n");
    return;
  }
  DecoderOptions options;
  options.format.type = OM_MEDIA_AUDIO;
  options.format.codec_id = OM_CODEC_OPUS;
  options.format.audio.sample_rate = RATE;
  options.format.audio.channels = 1;
  options.time_base = {1, static_cast<int32_t>(RATE)};
  options.extradata = info.extradata;
  if (decoder->configure(options) != OM_SUCCESS) return fail("Opus: the decoder does not configure");

  const std::vector<int16_t> in = burst();
  std::vector<float> decoded;
  AudioFormat format;
  format.sample_format = OM_SAMPLE_S16;
  format.bits_per_sample = 16;
  format.sample_rate = RATE;
  format.channels = 1;
  for (size_t at = 0; at + FRAME <= in.size(); at += FRAME) {
    Frame frame;
    frame.pts = frame.dts = static_cast<int64_t>(at);
    AudioSamples samples(format, FRAME);
    std::memcpy(samples.buffer->bytes().data(), in.data() + at, FRAME * sizeof(int16_t));
    frame.data = std::move(samples);
    auto packets = encoder->encode(frame);
    if (packets.isErr()) return fail("Opus: encoding failed");
    for (const Packet& packet : packets.unwrap()) {
      if (decoder->sendPacket(packet) != OM_SUCCESS) return fail("Opus: decoding failed");
      while (true) {
        auto result = decoder->receiveFrame();
        if (result.isErr()) break;
        ReceivedFrame received = std::move(result).unwrap();
        if (received.status != ReceivedFrame::Status::Frame) break;
        if (const auto* s = std::get_if<AudioSamples>(&received.frame.data)) append(decoded, *s);
      }
    }
  }
  if (decoded.size() < BURST_AT + BURST + MAX_LAG) return fail("Opus: only " + std::to_string(decoded.size()) + " samples came back");
  size_t best = 0;
  double most = -1;
  for (size_t lag = 0; lag < MAX_LAG; ++lag) {
    double sum = 0;
    for (size_t i = BURST_AT; i < BURST_AT + BURST; ++i) sum += static_cast<double>(in[i]) * decoded[i + lag];
    if (sum > most) most = sum, best = lag;
  }
  if (std::abs(static_cast<long>(best) - static_cast<long>(info.encoder_delay)) > 2) {
    fail("Opus: the sound comes out " + std::to_string(best) + " samples late, the encoder says " + std::to_string(info.encoder_delay));
  }
}

} // namespace

auto main() -> int {
  CodecRegistry codecs;
  registerBuiltInCodecs(&codecs);

  auto aac = encoderFor(OM_CODEC_AAC, 2, OM_SAMPLE_S16, codecs);
  if (!aac) aac = encoderFor(OM_CODEC_AAC, 2, OM_SAMPLE_F32, codecs);
  if (!aac) {
    std::printf("skip: no AAC encoder in this build\n");
  } else {
    // FDK's AAC-LC is 2048 late, FFmpeg's own encoder 1024.
    const uint32_t delay = aac->getInfo().encoder_delay;
    if (delay != 2048 && delay != 1024) fail("AAC: an encoder delay of " + std::to_string(delay));
  }
  opusDelayIsMeasured(codecs);

  if (failures == 0) std::printf("audio_encoder_delay: all passed\n");
  return failures == 0 ? 0 : 1;
}
