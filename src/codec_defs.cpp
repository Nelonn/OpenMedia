#include <openmedia/codec_api.hpp>

namespace openmedia {

auto getCodecMeta(OMCodecId codec_id) -> CodecMeta {
  switch (codec_id) {
    case OM_CODEC_NONE:
      return {};

      // Video
    case OM_CODEC_H261: return {"H.261", "H.261", OM_MEDIA_VIDEO};
    case OM_CODEC_H262: return {"H.262", "H.262 / MPEG-2 Video / MPEG-2 Part 2", OM_MEDIA_VIDEO};
    case OM_CODEC_H263: return {"H.263", "H.263", OM_MEDIA_VIDEO};
    case OM_CODEC_H264: return {"H.264 / AVC", "H.264 / AVC (Advanced Video Coding) / MPEG-4 Part 10", OM_MEDIA_VIDEO};
    case OM_CODEC_H265: return {"H.265 / HEVC", "H.265 / HEVC (High Efficiency Video Coding) / MPEG-H Part 2", OM_MEDIA_VIDEO};
    case OM_CODEC_H266: return {"H.266 / VVC", "H.266 / VVC (Versatile Video Coding) / MPEG-I Part 3", OM_MEDIA_VIDEO};
    case OM_CODEC_EVC: return {"EVC", "EVC (Essential Video Coding) / MPEG-5 Part 1", OM_MEDIA_VIDEO};
    case OM_CODEC_LCEVC: return {"LCEVC", "LCEVC (Low Complexity Enhancement Video Coding) / MPEG-5 Part 2", OM_MEDIA_VIDEO};
    case OM_CODEC_VP8: return {"VP8", "VP8", OM_MEDIA_VIDEO};
    case OM_CODEC_VP9: return {"VP9", "VP9", OM_MEDIA_VIDEO};
    case OM_CODEC_AV1: return {"AV1", "AV1 (AOMedia Video 1)", OM_MEDIA_VIDEO};
    case OM_CODEC_MPEG4: return {"MPEG-4", "MPEG-4 Video", OM_MEDIA_VIDEO};
    case OM_CODEC_PRORES: return {"Apple ProRes", "Apple ProRes", OM_MEDIA_VIDEO};
    case OM_CODEC_VC3: return {"DNxHD / DNxHR", "Avid DNxHD / DNxHR (SMPTE VC-3)", OM_MEDIA_VIDEO};
    case OM_CODEC_AV2: return {"AV2", "AV2 (AOMedia Video 2)", OM_MEDIA_VIDEO};
    case OM_CODEC_THEORA:
      return {"Theora", "Theora", OM_MEDIA_VIDEO};

      // Audio
    case OM_CODEC_PCM_U8: return {"PCM U8", "PCM Unsigned 8-bit", OM_MEDIA_AUDIO};
    case OM_CODEC_PCM_S16LE: return {"PCM S16LE", "PCM Signed 16-bit Little-Endian", OM_MEDIA_AUDIO};
    case OM_CODEC_PCM_S32LE: return {"PCM S32LE", "PCM Signed 32-bit Little-Endian", OM_MEDIA_AUDIO};
    case OM_CODEC_PCM_S16BE: return {"PCM S16BE", "PCM Signed 16-bit Big-Endian", OM_MEDIA_AUDIO};
    case OM_CODEC_PCM_S32BE: return {"PCM S32BE", "PCM Signed 32-bit Big-Endian", OM_MEDIA_AUDIO};
    case OM_CODEC_PCM_S24LE: return {"PCM S24LE", "PCM Signed 24-bit Little-Endian", OM_MEDIA_AUDIO};
    case OM_CODEC_PCM_S24BE: return {"PCM S24BE", "PCM Signed 24-bit Big-Endian", OM_MEDIA_AUDIO};
    case OM_CODEC_PCM_F32LE: return {"PCM F32LE", "PCM Float 32-bit Little-Endian", OM_MEDIA_AUDIO};
    case OM_CODEC_PCM_F64LE: return {"PCM F64LE", "PCM Float 64-bit Little-Endian", OM_MEDIA_AUDIO};
    case OM_CODEC_FLAC: return {"FLAC", "Free Lossless Audio Codec", OM_MEDIA_AUDIO};
    case OM_CODEC_MP2: return {"MP2", "MPEG Audio Layer II", OM_MEDIA_AUDIO};
    case OM_CODEC_MP3: return {"MP3", "MPEG Audio Layer III", OM_MEDIA_AUDIO};
    case OM_CODEC_AAC: return {"AAC", "Advanced Audio Coding", OM_MEDIA_AUDIO};
    case OM_CODEC_OPUS: return {"Opus", "Opus", OM_MEDIA_AUDIO};
    case OM_CODEC_VORBIS: return {"Vorbis", "Vorbis", OM_MEDIA_AUDIO};
    case OM_CODEC_ALAC: return {"ALAC", "Apple Lossless Audio Codec", OM_MEDIA_AUDIO};
    case OM_CODEC_APE: return {"APE", "Monkey's Audio", OM_MEDIA_AUDIO};
    case OM_CODEC_WMA: return {"WMA", "Windows Media Audio", OM_MEDIA_AUDIO};
    case OM_CODEC_DTS: return {"DCA", "DTS Coherent Acoustics", OM_MEDIA_AUDIO};
    case OM_CODEC_AC3: return {"AC-3", "Dolby Digital", OM_MEDIA_AUDIO};
    case OM_CODEC_EAC3:
      return {"E-AC-3", "Dolby Digital Plus", OM_MEDIA_AUDIO};
    case OM_CODEC_AC4:
      return {"AC-4", "Dolby AC-4", OM_MEDIA_AUDIO};
    case OM_CODEC_TRUEHD:
      return {"TrueHD", "Dolby TrueHD", OM_MEDIA_AUDIO};
    case OM_CODEC_LC3:
      return {"LC3", "Low Complexity Communication Codec", OM_MEDIA_AUDIO};
    case OM_CODEC_SBC:
      return {"SBC", "Subband Coding", OM_MEDIA_AUDIO};
    case OM_CODEC_APTX:
      return {"aptX", "Qualcomm aptX Audio", OM_MEDIA_AUDIO};
    case OM_CODEC_APTX_HD:
      return {"aptX HD", "Qualcomm aptX HD High Definition Audio", OM_MEDIA_AUDIO};
    case OM_CODEC_APTX_LL:
      return {"aptX LL", "Qualcomm aptX Low Latency", OM_MEDIA_AUDIO};
    case OM_CODEC_APTX_AD:
      return {"aptX Adaptive", "Qualcomm aptX Adaptive", OM_MEDIA_AUDIO};
    case OM_CODEC_LDAC:
      return {"LDAC", "Sony LDAC Audio Coding", OM_MEDIA_AUDIO};
    case OM_CODEC_LHDC:
      return {"LHDC", "Low Latency High-Definition Audio Codec", OM_MEDIA_AUDIO};
    case OM_CODEC_SSC:
      return {"SSC", "Samsung Seamless Codec", OM_MEDIA_AUDIO};

      // Image
    case OM_CODEC_JPEG: return {"JPEG", "Joint Photographic Experts Group", OM_MEDIA_IMAGE};
    case OM_CODEC_JPEGXL: return {"JPEG XL", "JPEG XL", OM_MEDIA_IMAGE};
    case OM_CODEC_JPEGXR: return {"JPEG XR", "JPEG Extended Range", OM_MEDIA_IMAGE};
    case OM_CODEC_JPEG2000: return {"JPEG 2000", "JPEG 2000", OM_MEDIA_IMAGE};
    case static_cast<uint32_t>(OM_CODEC_PNG): return {"PNG", "Portable Network Graphics", OM_MEDIA_IMAGE};
    case OM_CODEC_WEBP: return {"WebP", "WebP", OM_MEDIA_IMAGE};
    case OM_CODEC_BMP: return {"BMP", "Bitmap", OM_MEDIA_IMAGE};
    case OM_CODEC_GIF: return {"GIF", "Graphics Interchange Format", OM_MEDIA_IMAGE};
    case OM_CODEC_TIFF: return {"TIFF", "Tagged Image File Format", OM_MEDIA_IMAGE};
    case OM_CODEC_AVIF: return {"AVIF", "AV1 Image File Format", OM_MEDIA_IMAGE};
    case OM_CODEC_HEIC: return {"HEIC", "High Efficiency Image Format", OM_MEDIA_IMAGE};
    case OM_CODEC_TGA: return {"TGA", "Truevision TGA", OM_MEDIA_IMAGE};
    case OM_CODEC_EXR: return {"EXR", "OpenEXR", OM_MEDIA_IMAGE};
    case OM_CODEC_DNG: return {"DNG", "Digital Negative", OM_MEDIA_IMAGE};
    case OM_CODEC_DPX: return {"DPX", "SMPTE 268M Digital Picture Exchange", OM_MEDIA_IMAGE};
    case OM_CODEC_CINEON: return {"Cineon", "Kodak Cineon", OM_MEDIA_IMAGE};
    case OM_CODEC_PNM: return {"PNM", "Netpbm PGM / PPM", OM_MEDIA_IMAGE};
    case OM_CODEC_PFM: return {"PFM", "Portable Float Map", OM_MEDIA_IMAGE};
    case OM_CODEC_RGBE: return {"RGBE", "Radiance RGBE (HDR)", OM_MEDIA_IMAGE};
    case OM_CODEC_BC1: return {"BC1", "BC1 / DXT1 Block Compression", OM_MEDIA_IMAGE};
    case OM_CODEC_BC2: return {"BC2", "BC2 / DXT3 Block Compression", OM_MEDIA_IMAGE};
    case OM_CODEC_BC3: return {"BC3", "BC3 / DXT5 Block Compression", OM_MEDIA_IMAGE};
    case OM_CODEC_BC4: return {"BC4", "BC4 / ATI1 Block Compression", OM_MEDIA_IMAGE};
    case OM_CODEC_BC5: return {"BC5", "BC5 / ATI2 Block Compression", OM_MEDIA_IMAGE};
    case OM_CODEC_BC6H: return {"BC6H", "BC6H HDR Block Compression", OM_MEDIA_IMAGE};
    case OM_CODEC_BC7: return {"BC7", "BC7 Block Compression", OM_MEDIA_IMAGE};

    case OM_CODEC_SUBRIP: return {"SubRip", "SubRip Subtitle", OM_MEDIA_SUBTITLE};
    case OM_CODEC_ASS: return {"ASS", "Advanced SubStation Alpha Subtitle", OM_MEDIA_SUBTITLE};
    case OM_CODEC_SSA: return {"SSA", "SubStation Alpha Subtitle", OM_MEDIA_SUBTITLE};
    case OM_CODEC_WEBVTT: return {"WebVTT", "Web Video Text Tracks Subtitle", OM_MEDIA_SUBTITLE};
    case OM_CODEC_MOV_TEXT: return {"mov_text", "3GPP Timed Text Subtitle", OM_MEDIA_SUBTITLE};
    case OM_CODEC_TTML: return {"TTML", "Timed Text Markup Language", OM_MEDIA_SUBTITLE};
    case OM_CODEC_HDMV_PGS: return {"PGS", "HDMV Presentation Graphic Stream Subtitle", OM_MEDIA_SUBTITLE};
    case OM_CODEC_VOBSUB: return {"VobSub", "VobSub Subtitle", OM_MEDIA_SUBTITLE};
    case OM_CODEC_CEA608: return {"CEA-608", "EIA-608 Closed Captions", OM_MEDIA_SUBTITLE};
    case OM_CODEC_CEA708: return {"CEA-708", "EIA-708 Closed Captions", OM_MEDIA_SUBTITLE};

    case OM_CODEC_TTF: return {"TTF", "TrueType Font", OM_MEDIA_ATTACHMENT};
    case OM_CODEC_OTF: return {"OTF", "OpenType Font", OM_MEDIA_ATTACHMENT};
    case OM_CODEC_WOFF: return {"WOFF", "Web Open Font Format", OM_MEDIA_ATTACHMENT};
    case OM_CODEC_WOFF2: return {"WOFF2", "Web Open Font Format 2", OM_MEDIA_ATTACHMENT};
    case OM_CODEC_BIN_DATA: return {"Binary Data", "Binary Data Attachment", OM_MEDIA_ATTACHMENT};

    default: return {};
  }
}

auto profileToString(OMCodecId codec, OMProfile profile) -> std::string_view {
  switch (codec) {
    case OM_CODEC_H264:
      switch (profile) {
        case OM_PROFILE_H264_BASELINE: return "Baseline";
        case OM_PROFILE_H264_CONSTRAINED_BASELINE: return "Constrained Baseline";
        case OM_PROFILE_H264_MAIN: return "Main";
        case OM_PROFILE_H264_EXTENDED: return "Extended";
        case OM_PROFILE_H264_HIGH: return "High";
        case OM_PROFILE_H264_HIGH_10: return "High 10";
        case OM_PROFILE_H264_HIGH_422: return "High 4:2:2";
        case OM_PROFILE_H264_HIGH_444_PREDICTIVE: return "High 4:4:4 Predictive";
        default: break;
      }
      break;

    case OM_CODEC_H265:
      switch (profile) {
        case OM_PROFILE_H265_MAIN: return "Main";
        case OM_PROFILE_H265_MAIN_10: return "Main 10";
        case OM_PROFILE_H265_MAIN_STILL_PICTURE: return "Main Still Picture";
        case OM_PROFILE_H265_REXT: return "Range Extensions";
        default: break;
      }
      break;

    case OM_CODEC_H266:
      switch (profile) {
        case OM_PROFILE_H266_MAIN_10: return "Main 10";
        case OM_PROFILE_H266_MAIN_10_444: return "Main 10 4:4:4";
        default: break;
      }
      break;

    case OM_CODEC_VP9:
      switch (profile) {
        case OM_PROFILE_VP9_0: return "Profile 0";
        case OM_PROFILE_VP9_1: return "Profile 1";
        case OM_PROFILE_VP9_2: return "Profile 2";
        case OM_PROFILE_VP9_3: return "Profile 3";
        default: break;
      }
      break;

    case OM_CODEC_AV1:
      switch (profile) {
        case OM_PROFILE_AV1_MAIN: return "Main";
        case OM_PROFILE_AV1_HIGH: return "High";
        case OM_PROFILE_AV1_PROFESSIONAL: return "Professional";
        default: break;
      }
      break;

    case OM_CODEC_PRORES:
      switch (profile) {
        case OM_PROFILE_PRORES_PROXY: return "Proxy";
        case OM_PROFILE_PRORES_LT: return "LT";
        case OM_PROFILE_PRORES_STANDARD: return "422";
        case OM_PROFILE_PRORES_HQ: return "422 HQ";
        case OM_PROFILE_PRORES_4444: return "4444";
        case OM_PROFILE_PRORES_XQ: return "4444 XQ";
        default: break;
      }
      break;

    case OM_CODEC_VC3:
      switch (profile) {
        case OM_PROFILE_DNXHD: return "DNxHD";
        case OM_PROFILE_DNXHR_LB: return "DNxHR LB";
        case OM_PROFILE_DNXHR_SQ: return "DNxHR SQ";
        case OM_PROFILE_DNXHR_HQ: return "DNxHR HQ";
        case OM_PROFILE_DNXHR_HQX: return "DNxHR HQX";
        case OM_PROFILE_DNXHR_444: return "DNxHR 444";
        default: break;
      }
      break;

    case OM_CODEC_AAC:
      switch (profile) {
        case OM_PROFILE_AAC_MAIN: return "Main";
        case OM_PROFILE_AAC_LC: return "LC";
        case OM_PROFILE_AAC_SSR: return "SSR";
        case OM_PROFILE_AAC_LTP: return "LTP";
        case OM_PROFILE_AAC_HE: return "HE-AAC";
        case OM_PROFILE_AAC_HE_V2: return "HE-AAC v2";
        case OM_PROFILE_AAC_LD: return "LD";
        case OM_PROFILE_AAC_ELD: return "ELD";
        case OM_PROFILE_AAC_USAC: return "xHE-AAC (USAC)";
        case OM_PROFILE_MPEG2_AAC_LOW: return "MPEG-2 LC";
        case OM_PROFILE_MPEG2_AAC_HE: return "MPEG-2 HE-AAC";
        default: break;
      }
      break;

    case OM_CODEC_DTS:
      switch (profile) {
        case OM_PROFILE_DTS: return "DTS";
        case OM_PROFILE_DTS_ES: return "DTS-ES";
        case OM_PROFILE_DTS_96_24: return "DTS 96/24";
        case OM_PROFILE_DTS_HD_HRA: return "DTS-HD HRA";
        case OM_PROFILE_DTS_HD_MA: return "DTS-HD MA";
        case OM_PROFILE_DTS_EXPRESS: return "DTS Express";
        default: break;
      }
      break;

    case OM_CODEC_TRUEHD:
      if (profile == OM_PROFILE_TRUEHD_ATMOS) return "Atmos";
      break;

    default: break;
  }

  return {};
}

} // namespace openmedia
