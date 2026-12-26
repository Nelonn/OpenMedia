#include <algorithm>
#include <codecs.hpp>
#include <openmedia/codec_registry.hpp>

namespace openmedia {

CodecRegistry::CodecRegistry() = default;
CodecRegistry::~CodecRegistry() = default;

auto CodecRegistry::registerCodec(const CodecDescriptor* descriptor) noexcept -> bool {
  if (!descriptor ||
      descriptor->codec_id == OM_CODEC_NONE ||
      descriptor->type == OM_MEDIA_NONE ||
      descriptor->name.empty() ||
      name_table.contains(descriptor->name)) return false;
  auto& codecs = codec_table[descriptor->codec_id];
  const auto isFallback = [](const CodecDescriptor* codec) { return (codec->flags & FALLBACK) != 0; };
  const auto at = isFallback(descriptor) ? codecs.end() : std::find_if(codecs.begin(), codecs.end(), isFallback);
  codecs.insert(at, descriptor);
  name_table.emplace(descriptor->name, descriptor);
  return true;
}

auto CodecRegistry::getCodec(OMCodecId codec_id) const noexcept -> const CodecDescriptor* {
  const auto it = codec_table.find(codec_id);
  return it != codec_table.end() && !it->second.empty() ? it->second.front() : nullptr;
}

auto CodecRegistry::getCodecByName(std::string_view name) const noexcept -> const CodecDescriptor* {
  auto it = name_table.find(name);
  return (it != name_table.end()) ? it->second : nullptr;
}

auto CodecRegistry::getAllCodecs() const -> std::vector<const CodecDescriptor*> {
  std::vector<const CodecDescriptor*> result;
  result.reserve(name_table.size());
  for (const auto& [id, codecs] : codec_table) {
    result.insert(result.end(), codecs.begin(), codecs.end());
  }
  return result;
}

auto CodecRegistry::getCodecsByType(OMMediaType type) const -> std::vector<const CodecDescriptor*> {
  std::vector<const CodecDescriptor*> result;
  for (const auto& [id, codecs] : codec_table) {
    for (const auto* descriptor : codecs) {
      if (descriptor->type == type) result.push_back(descriptor);
    }
  }
  return result;
}

auto CodecRegistry::getCodecsByCodecId(OMCodecId codec_id) const -> std::vector<const CodecDescriptor*> {
  const auto it = codec_table.find(codec_id);
  if (it == codec_table.end()) return {};
  return it->second;
}

auto CodecRegistry::createDecoder(OMCodecId codec_id) const noexcept -> std::unique_ptr<Decoder> {
  for (const auto* descriptor : getCodecsByCodecId(codec_id)) {
    if (descriptor->isDecoding()) return descriptor->decoder_factory();
  }
  return {};
}

auto CodecRegistry::createEncoder(OMCodecId codec_id) const noexcept -> std::unique_ptr<Encoder> {
  for (const auto* descriptor : getCodecsByCodecId(codec_id)) {
    if (descriptor->isEncoding()) return descriptor->encoder_factory();
  }
  return {};
}

auto CodecRegistry::hasCodec(OMCodecId codec_id) const noexcept -> bool {
  const auto it = codec_table.find(codec_id);
  return it != codec_table.end() && !it->second.empty();
}

auto CodecRegistry::hasDecoder(OMCodecId codec_id) const noexcept -> bool {
  const auto it = codec_table.find(codec_id);
  return it != codec_table.end() &&
         std::any_of(it->second.begin(), it->second.end(), [](const auto* codec) { return codec->isDecoding(); });
}

auto CodecRegistry::hasEncoder(OMCodecId codec_id) const noexcept -> bool {
  const auto it = codec_table.find(codec_id);
  return it != codec_table.end() &&
         std::any_of(it->second.begin(), it->second.end(), [](const auto* codec) { return codec->isEncoding(); });
}

void registerBuiltInCodecs(CodecRegistry* registry) noexcept {
  if (!registry) return;

  registry->registerCodec(&CODEC_RAW_VIDEO);

  // Audio codecs
  registry->registerCodec(&CODEC_PCM_U8);
  registry->registerCodec(&CODEC_PCM_S16LE);
  registry->registerCodec(&CODEC_PCM_S32LE);
  registry->registerCodec(&CODEC_PCM_S16BE);
  registry->registerCodec(&CODEC_PCM_S24LE);
  registry->registerCodec(&CODEC_PCM_S24BE);
  registry->registerCodec(&CODEC_PCM_S32BE);
  registry->registerCodec(&CODEC_PCM_F32LE);
  registry->registerCodec(&CODEC_PCM_F64LE);
#if defined(__APPLE__)
  registry->registerCodec(&CODEC_AUDIO_TOOLBOX_ALAC);
#elif defined(OPENMEDIA_ALAC)
  registry->registerCodec(&CODEC_ALAC);
#endif
#if defined(OPENMEDIA_FDK_AAC)
  registry->registerCodec(&CODEC_FDK_AAC);
#endif
#if defined(__APPLE__)
  registry->registerCodec(&CODEC_AUDIO_TOOLBOX_MP3);
#elif defined(OPENMEDIA_MP3)
  registry->registerCodec(&CODEC_MP3);
#endif
#if defined(OPENMEDIA_FLAC)
  registry->registerCodec(&CODEC_FLAC);
#endif
#if defined(OPENMEDIA_VORBIS)
  registry->registerCodec(&CODEC_VORBIS);
#endif
#if defined(OPENMEDIA_OPUS)
  registry->registerCodec(&CODEC_OPUS);
#endif
#if defined(_WIN32)
  registry->registerCodec(&CODEC_WMF_AAC);
  registry->registerCodec(&CODEC_WMF_MP3);
#endif
#if defined(__APPLE__)
  registry->registerCodec(&CODEC_AUDIO_TOOLBOX_AAC);
  registry->registerCodec(&CODEC_AUDIO_TOOLBOX_AC3);
  registry->registerCodec(&CODEC_AUDIO_TOOLBOX_EAC3);
#endif
#if defined(OPENMEDIA_AC3)
  registry->registerCodec(&CODEC_AC3);
  registry->registerCodec(&CODEC_EAC3);
#endif

  // Video - Software
#if defined(OPENMEDIA_DAV1D)
  registry->registerCodec(&CODEC_DAV1D);
#endif
#if defined(OPENMEDIA_VPX)
  registry->registerCodec(&CODEC_VP8);
  registry->registerCodec(&CODEC_VP9);
#endif
#if defined(OPENMEDIA_OPENH264)
  registry->registerCodec(&CODEC_OPENH264);
#endif
#if defined(OPENMEDIA_XEVD)
  registry->registerCodec(&CODEC_XEVD);
#endif
#if defined(OPENMEDIA_XEVE)
  registry->registerCodec(&CODEC_XEVE);
#endif

#if defined(__APPLE__)
  registry->registerCodec(&CODEC_VIDEOTOOLBOX_H263);
  registry->registerCodec(&CODEC_VIDEOTOOLBOX_H264);
  registry->registerCodec(&CODEC_VIDEOTOOLBOX_H265);
  registry->registerCodec(&CODEC_VIDEOTOOLBOX_MPEG2);
  registry->registerCodec(&CODEC_VIDEOTOOLBOX_MPEG4);
  // CoreMedia defines a VP9 codec type, but VideoToolbox cannot create a VP9
  // decompression session on macOS. Keep VP9 on software/FFmpeg backends.
  registry->registerCodec(&CODEC_VIDEOTOOLBOX_AV1);
  registry->registerCodec(&CODEC_VIDEOTOOLBOX_PRORES);
#endif

  // Video - DirectX11
#if defined(OPENMEDIA_DX11_VIDEO)
  registry->registerCodec(&CODEC_DX11_H264);
  registry->registerCodec(&CODEC_DX11_H265);
  registry->registerCodec(&CODEC_DX11_AV1);
  registry->registerCodec(&CODEC_DX11_VP9);
  registry->registerCodec(&CODEC_DX11_ENC_H264);
  registry->registerCodec(&CODEC_DX11_ENC_H265);
  registry->registerCodec(&CODEC_DX11_ENC_AV1);
#endif

  // Video - DirectX12
#if defined(OPENMEDIA_DX12_VIDEO)
  registry->registerCodec(&CODEC_DX12_H264);
  registry->registerCodec(&CODEC_DX12_H265);
  registry->registerCodec(&CODEC_DX12_VP9);
  registry->registerCodec(&CODEC_DX12_AV1);
  registry->registerCodec(&CODEC_DX12_ENC_H264);
  registry->registerCodec(&CODEC_DX12_ENC_H265);
#endif

  // Video - AMD AMF
#if defined(OPENMEDIA_AMF)
  registry->registerCodec(&CODEC_AMF_H264);
  registry->registerCodec(&CODEC_AMF_H265);
  registry->registerCodec(&CODEC_AMF_AV1);
  registry->registerCodec(&CODEC_AMF_VP9);
#endif

#if defined(OPENMEDIA_VAAPI)
  registry->registerCodec(&CODEC_VAAPI_H264);
  registry->registerCodec(&CODEC_VAAPI_H265);
  registry->registerCodec(&CODEC_VAAPI_VP9);
  registry->registerCodec(&CODEC_VAAPI_AV1);
#endif

#if defined(OPENMEDIA_VULKAN)
  registry->registerCodec(&CODEC_VULKAN_H264);
  registry->registerCodec(&CODEC_VULKAN_H265);
  registry->registerCodec(&CODEC_VULKAN_AV1);
  registry->registerCodec(&CODEC_VULKAN_VP9);
#endif

#if defined(OPENMEDIA_NVIDIA)
  registry->registerCodec(&CODEC_NVDEC_H264);
  registry->registerCodec(&CODEC_NVDEC_H265);
  registry->registerCodec(&CODEC_NVDEC_VP9);
  registry->registerCodec(&CODEC_NVDEC_AV1);
  registry->registerCodec(&CODEC_NVENC_H264);
  registry->registerCodec(&CODEC_NVENC_H265);
  registry->registerCodec(&CODEC_NVENC_AV1);
#endif

#if defined(__ANDROID__)
  registry->registerCodec(&CODEC_MEDIACODEC_H264);
  registry->registerCodec(&CODEC_MEDIACODEC_H265);
  registry->registerCodec(&CODEC_MEDIACODEC_VP8);
  registry->registerCodec(&CODEC_MEDIACODEC_VP9);
  registry->registerCodec(&CODEC_MEDIACODEC_AV1);
  registry->registerCodec(&CODEC_MEDIACODEC_AAC);
#endif

  // Image codecs
#if defined(OPENMEDIA_PNG)
  registry->registerCodec(&CODEC_PNG);
#endif
#if defined(OPENMEDIA_JPEG)
  registry->registerCodec(&CODEC_JPEG);
#endif
#if defined(OPENMEDIA_WEBP)
  registry->registerCodec(&CODEC_WEBP);
#endif
#if defined(OPENMEDIA_GIF)
  registry->registerCodec(&CODEC_GIF);
#endif
#if defined(OPENMEDIA_TGA)
  registry->registerCodec(&CODEC_TGA);
#endif
#if defined(OPENMEDIA_BMP)
  registry->registerCodec(&CODEC_BMP);
#endif
#if defined(OPENMEDIA_TIFF)
  registry->registerCodec(&CODEC_TIFF);
#endif
#if defined(OPENMEDIA_DNG)
  registry->registerCodec(&CODEC_DNG);
#endif

#if defined(OPENMEDIA_HDR)
  registry->registerCodec(&CODEC_RGBE);
#endif
#if defined(OPENMEDIA_EXR)
  registry->registerCodec(&CODEC_EXR);
#endif
#if defined(OPENMEDIA_DPX)
  registry->registerCodec(&CODEC_DPX);
  registry->registerCodec(&CODEC_CINEON);
#endif
#if defined(OPENMEDIA_PNM)
  registry->registerCodec(&CODEC_PNM);
  registry->registerCodec(&CODEC_PFM);
#endif

#if defined(OPENMEDIA_DDS)
  registry->registerCodec(&CODEC_BC1);
  registry->registerCodec(&CODEC_BC2);
  registry->registerCodec(&CODEC_BC3);
  registry->registerCodec(&CODEC_BC4);
  registry->registerCodec(&CODEC_BC5);
  registry->registerCodec(&CODEC_BC6H);
  registry->registerCodec(&CODEC_BC7);
#endif

#if defined(OPENMEDIA_AVCODEC)
  registerFFmpegCodecs(registry);
#endif
}

} // namespace openmedia
