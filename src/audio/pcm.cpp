#include <codecs.hpp>
#include <openmedia/audio.hpp>
#include <algorithm>
#include <cstring>
#include <vector>

namespace openmedia {

// How a PCM codec lays out one sample in the stream, and the sample format it decodes to.
struct PcmLayout {
  OMSampleFormat sample_format = OM_SAMPLE_UNKNOWN;
  size_t stored_bytes = 0; // 3 for packed 24-bit
  bool big_endian = false;
};

static auto pcmLayout(OMCodecId codec_id) -> PcmLayout {
  switch (codec_id) {
    case OM_CODEC_PCM_U8: return {OM_SAMPLE_U8, 1, false};
    case OM_CODEC_PCM_S16LE: return {OM_SAMPLE_S16, 2, false};
    case OM_CODEC_PCM_S16BE: return {OM_SAMPLE_S16, 2, true};
    case OM_CODEC_PCM_S24LE: return {OM_SAMPLE_S32, 3, false};
    case OM_CODEC_PCM_S24BE: return {OM_SAMPLE_S32, 3, true};
    case OM_CODEC_PCM_S32LE: return {OM_SAMPLE_S32, 4, false};
    case OM_CODEC_PCM_S32BE: return {OM_SAMPLE_S32, 4, true};
    case OM_CODEC_PCM_F32LE: return {OM_SAMPLE_F32, 4, false};
    case OM_CODEC_PCM_F64LE: return {OM_SAMPLE_F64, 8, false};
    default: return {};
  }
}

// One sample from its stream bytes into the (little-endian) sample format's, and back. 24-bit
// samples sit in the top three bytes of the 32-bit one.
static void unpackSample(const uint8_t* in, uint8_t* out, const PcmLayout& l) {
  const size_t width = getBytesPerSample(l.sample_format);
  const size_t pad = width - l.stored_bytes;
  for (size_t i = 0; i < pad; ++i) out[i] = 0;
  for (size_t i = 0; i < l.stored_bytes; ++i) {
    out[pad + i] = l.big_endian ? in[l.stored_bytes - 1 - i] : in[i];
  }
}

static void packSample(const uint8_t* in, uint8_t* out, const PcmLayout& l) {
  const size_t width = getBytesPerSample(l.sample_format);
  const size_t pad = width - l.stored_bytes;
  for (size_t i = 0; i < l.stored_bytes; ++i) {
    out[l.big_endian ? l.stored_bytes - 1 - i : i] = in[pad + i];
  }
}

static auto passThrough(const PcmLayout& l) -> bool {
  return !l.big_endian && l.stored_bytes == getBytesPerSample(l.sample_format);
}

static auto writeInterleavedPcm(const AudioSamples& samples, const PcmLayout& layout, std::span<uint8_t> dst) -> bool {
  const size_t bytes_per_sample = getBytesPerSample(samples.format.sample_format);
  const size_t channels = samples.format.channels;
  const size_t nb_samples = samples.nb_samples;
  const size_t total_size = nb_samples * channels * layout.stored_bytes;
  if (dst.size() < total_size) return false;

  if (!samples.format.planar && passThrough(layout)) {
    if (!samples.buffer) return false;
    const auto src = samples.buffer->bytes();
    if (src.size() < total_size) return false;
    memcpy(dst.data(), src.data(), total_size);
    return true;
  }

  const uint8_t* interleaved = nullptr;
  if (!samples.format.planar) {
    interleaved = samples.buffer ? samples.buffer->bytes().data() : samples.planes.data[0];
    if (!interleaved || (samples.buffer && samples.buffer->bytes().size() < nb_samples * channels * bytes_per_sample)) return false;
  }
  auto* out = dst.data();
  for (size_t sample = 0; sample < nb_samples; ++sample) {
    for (size_t channel = 0; channel < channels; ++channel) {
      const uint8_t* src = nullptr;
      if (samples.format.planar) {
        if (!samples.planes.data[channel]) return false;
        src = samples.planes.data[channel] + sample * bytes_per_sample;
      } else {
        src = interleaved + (sample * channels + channel) * bytes_per_sample;
      }
      packSample(src, out, layout);
      out += layout.stored_bytes;
    }
  }
  return true;
}

class PCMEncoder final : public Encoder {
  AudioFormat input_format_ = {};
  OMCodecId codec_id_ = OM_CODEC_NONE;
  PcmLayout layout_;

public:
  auto configure(const EncoderOptions& options) -> OMError override {
    if (options.format.type != OM_MEDIA_AUDIO) {
      return OM_CODEC_INVALID_PARAMS;
    }

    const PcmLayout layout = pcmLayout(options.format.codec_id);
    if (layout.sample_format == OM_SAMPLE_UNKNOWN) {
      return OM_CODEC_NOT_SUPPORTED;
    }
    if (options.audio_format.sample_rate == 0 || options.audio_format.channels == 0) {
      return OM_CODEC_INVALID_PARAMS;
    }
    if (options.audio_format.sample_format != layout.sample_format) {
      return OM_CODEC_INVALID_PARAMS;
    }

    codec_id_ = options.format.codec_id;
    layout_ = layout;
    input_format_ = options.audio_format;
    input_format_.bits_per_sample = static_cast<uint8_t>(layout.stored_bytes * 8);
    return OM_SUCCESS;
  }

  auto getInfo() -> EncodingInfo override { return {}; }

  auto encode(const Frame& frame) -> Result<std::vector<Packet>, OMError> override {
    if (codec_id_ == OM_CODEC_NONE) {
      return Err(OM_COMMON_NOT_INITIALIZED);
    }

    const auto* samples = std::get_if<AudioSamples>(&frame.data);
    if (!samples) {
      return Err(OM_CODEC_INVALID_PARAMS);
    }
    if (samples->format.sample_format != input_format_.sample_format ||
        samples->format.channels != input_format_.channels) {
      return Err(OM_CODEC_INVALID_PARAMS);
    }

    const size_t packet_size = static_cast<size_t>(samples->nb_samples) * input_format_.channels * layout_.stored_bytes;

    Packet packet = {};
    packet.allocate(packet_size);
    if (!writeInterleavedPcm(*samples, layout_, packet.bytes)) {
      return Err(OM_CODEC_INVALID_PARAMS);
    }
    packet.pts = frame.pts;
    packet.dts = frame.dts;
    packet.is_keyframe = true;

    std::vector<Packet> packets;
    packets.push_back(std::move(packet));
    return Ok(std::move(packets));
  }

  auto updateBitrate(const RateControlParams&) -> OMError override {
    return OM_SUCCESS;
  }
};

auto create_pcm_encoder() -> std::unique_ptr<Encoder> {
  return std::make_unique<PCMEncoder>();
}

class PCMDecoder final : public Decoder {
  AudioFormat format_;
  PcmLayout layout_;

public:
  PCMDecoder() = default;
  ~PCMDecoder() override = default;

  auto configure(const DecoderOptions& options) -> OMError override {
    if (options.format.audio.channels == 0 || options.format.audio.sample_rate == 0) {
      return OM_CODEC_INVALID_PARAMS;
    }

    // A demuxer may still name 24 or 32-bit samples S16 with the depth beside it.
    OMCodecId codec = options.format.codec_id;
    const uint32_t depth = options.format.audio.bit_depth;
    if ((codec == OM_CODEC_PCM_S16LE || codec == OM_CODEC_PCM_S16BE) && (depth == 24 || depth == 32)) {
      const bool big = codec == OM_CODEC_PCM_S16BE;
      codec = depth == 24 ? (big ? OM_CODEC_PCM_S24BE : OM_CODEC_PCM_S24LE) : (big ? OM_CODEC_PCM_S32BE : OM_CODEC_PCM_S32LE);
    }
    layout_ = pcmLayout(codec);
    if (layout_.sample_format == OM_SAMPLE_UNKNOWN) {
      return OM_CODEC_NOT_SUPPORTED;
    }

    format_.sample_rate = options.format.audio.sample_rate;
    format_.channels = options.format.audio.channels;
    format_.sample_format = layout_.sample_format;
    format_.bits_per_sample = static_cast<uint8_t>(layout_.stored_bytes * 8);
    return OM_SUCCESS;
  }

  auto getInfo() -> std::optional<DecodingInfo> override {
    DecodingInfo info = {};
    info.media_type = OM_MEDIA_AUDIO;
    info.audio_format = format_;
    return info;
  }

  auto decode(const Packet& packet) -> Result<std::vector<Frame>, OMError> override {
    if (packet.bytes.empty()) {
      return Ok(std::vector<Frame> {});
    }

    const size_t alignment = static_cast<size_t>(format_.channels) * layout_.stored_bytes;
    if (alignment == 0) {
      return Err(OM_CODEC_INVALID_PARAMS);
    }

    const auto nb_samples = static_cast<uint32_t>(packet.bytes.size() / alignment);
    if (nb_samples == 0) {
      return Ok(std::vector<Frame> {});
    }

    AudioSamples samples(format_, nb_samples);
    if (samples.buffer && samples.planes.count > 0 && samples.planes.data[0]) {
      uint8_t* out = samples.planes.data[0];
      if (passThrough(layout_)) {
        memcpy(out, packet.bytes.data(), static_cast<size_t>(nb_samples) * alignment);
      } else {
        const size_t width = getBytesPerSample(format_.sample_format);
        const size_t count = static_cast<size_t>(nb_samples) * format_.channels;
        const uint8_t* in = packet.bytes.data();
        for (size_t i = 0; i < count; ++i) {
          unpackSample(in + i * layout_.stored_bytes, out + i * width, layout_);
        }
      }
    }

    Frame frame;
    frame.pts = packet.pts;
    frame.dts = packet.dts;
    frame.data = std::move(samples);

    std::vector<Frame> frames;
    frames.push_back(std::move(frame));
    return Ok(std::move(frames));
  }

  void flush() override {}
};

auto create_pcm_decoder() -> std::unique_ptr<Decoder> {
  return std::make_unique<PCMDecoder>();
}

const CodecDescriptor CODEC_PCM_U8 = {
    .codec_id = OM_CODEC_PCM_U8,
    .type = OM_MEDIA_AUDIO,
    .name = "pcm_u8",
    .long_name = "PCM Unsigned 8-bit",
    .vendor = "OpenMedia",
    .flags = NONE,
    .decoder_factory = create_pcm_decoder,
    .encoder_factory = create_pcm_encoder,
};

const CodecDescriptor CODEC_PCM_S16LE = {
    .codec_id = OM_CODEC_PCM_S16LE,
    .type = OM_MEDIA_AUDIO,
    .name = "pcm_s16le",
    .long_name = "PCM Signed 16-bit",
    .vendor = "OpenMedia",
    .flags = NONE,
    .decoder_factory = create_pcm_decoder,
    .encoder_factory = create_pcm_encoder,
};

const CodecDescriptor CODEC_PCM_S32LE = {
    .codec_id = OM_CODEC_PCM_S32LE,
    .type = OM_MEDIA_AUDIO,
    .name = "pcm_s32le",
    .long_name = "PCM Signed 32-bit",
    .vendor = "OpenMedia",
    .flags = NONE,
    .decoder_factory = create_pcm_decoder,
    .encoder_factory = create_pcm_encoder,
};

const CodecDescriptor CODEC_PCM_S16BE = {
    .codec_id = OM_CODEC_PCM_S16BE,
    .type = OM_MEDIA_AUDIO,
    .name = "pcm_s16be",
    .long_name = "PCM Signed 16-bit Big-Endian",
    .vendor = "OpenMedia",
    .flags = NONE,
    .decoder_factory = create_pcm_decoder,
    .encoder_factory = create_pcm_encoder,
};

const CodecDescriptor CODEC_PCM_S24LE = {
    .codec_id = OM_CODEC_PCM_S24LE,
    .type = OM_MEDIA_AUDIO,
    .name = "pcm_s24le",
    .long_name = "PCM Signed 24-bit",
    .vendor = "OpenMedia",
    .flags = NONE,
    .decoder_factory = create_pcm_decoder,
    .encoder_factory = create_pcm_encoder,
};

const CodecDescriptor CODEC_PCM_S24BE = {
    .codec_id = OM_CODEC_PCM_S24BE,
    .type = OM_MEDIA_AUDIO,
    .name = "pcm_s24be",
    .long_name = "PCM Signed 24-bit Big-Endian",
    .vendor = "OpenMedia",
    .flags = NONE,
    .decoder_factory = create_pcm_decoder,
    .encoder_factory = create_pcm_encoder,
};

const CodecDescriptor CODEC_PCM_S32BE = {
    .codec_id = OM_CODEC_PCM_S32BE,
    .type = OM_MEDIA_AUDIO,
    .name = "pcm_s32be",
    .long_name = "PCM Signed 32-bit Big-Endian",
    .vendor = "OpenMedia",
    .flags = NONE,
    .decoder_factory = create_pcm_decoder,
    .encoder_factory = create_pcm_encoder,
};

const CodecDescriptor CODEC_PCM_F32LE = {
    .codec_id = OM_CODEC_PCM_F32LE,
    .type = OM_MEDIA_AUDIO,
    .name = "pcm_f32le",
    .long_name = "PCM Float 32-bit",
    .vendor = "OpenMedia",
    .flags = NONE,
    .decoder_factory = create_pcm_decoder,
    .encoder_factory = create_pcm_encoder,
};

const CodecDescriptor CODEC_PCM_F64LE = {
    .codec_id = OM_CODEC_PCM_F64LE,
    .type = OM_MEDIA_AUDIO,
    .name = "pcm_f64le",
    .long_name = "PCM Float 64-bit",
    .vendor = "OpenMedia",
    .flags = NONE,
    .decoder_factory = create_pcm_decoder,
    .encoder_factory = create_pcm_encoder,
};

} // namespace openmedia
