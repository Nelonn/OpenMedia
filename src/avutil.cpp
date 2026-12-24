#include "avutil.hpp"
#include "ffmpeg_loader.hpp"

#include <util/c_log.hpp>

namespace openmedia {

auto LibAVUtil::getInstance() -> LibAVUtil& {
  static LibAVUtil instance;
  return instance;
}

auto LibAVUtil::load() -> bool {
  if (loaded_) return true;

  std::lock_guard<std::mutex> lock(load_mutex_);
  if (loaded_) return true;

  if (!loadFFmpegLibrary(library_, "avutil", LIBAVUTIL_VERSION_MAJOR, [&](auto resolve) {
        return resolve(av_malloc, "av_malloc") &&
               resolve(av_free, "av_free") &&
               resolve(av_frame_alloc, "av_frame_alloc") &&
               resolve(av_frame_free, "av_frame_free") &&
               resolve(av_frame_unref, "av_frame_unref") &&
               resolve(av_frame_ref, "av_frame_ref") &&
               resolve(av_frame_clone, "av_frame_clone") &&
               resolve(av_image_fill_arrays, "av_image_fill_arrays") &&
               resolve(av_image_get_buffer_size, "av_image_get_buffer_size") &&
               resolve(av_get_bytes_per_sample, "av_get_bytes_per_sample") &&
               resolve(av_get_sample_fmt, "av_get_sample_fmt") &&
               resolve(av_sample_fmt_is_planar, "av_sample_fmt_is_planar") &&
               resolve(av_get_pix_fmt, "av_get_pix_fmt") &&
               resolve(av_get_pix_fmt_name, "av_get_pix_fmt_name") &&
               resolve(av_get_sample_fmt_name, "av_get_sample_fmt_name") &&
               resolve(av_dict_set, "av_dict_set") &&
               resolve(av_opt_set_int, "av_opt_set_int") &&
               resolve(av_dict_free, "av_dict_free") &&
               resolve(av_get_media_type_string, "av_get_media_type_string") &&
               resolve(av_log_set_callback, "av_log_set_callback") &&
               resolve(av_frame_get_side_data, "av_frame_get_side_data") &&
               resolve(av_frame_new_side_data, "av_frame_new_side_data");
      })) {
    return false;
  }

  av_log_set_callback([](void*, int level, const char* format, va_list ap) {
    // FFmpeg leaves filtering to its default callback, so replacing that one means
    // honouring its default level here; below it the codecs trace every NAL unit.
    if (!format || level > AV_LOG_INFO) return;
    OMLogLevel om_level = OM_LEVEL_INFO;
    switch (level) {
      case AV_LOG_PANIC:
      case AV_LOG_FATAL:
        om_level = OM_LEVEL_FATAL;
        break;
      case AV_LOG_ERROR:
        om_level = OM_LEVEL_ERROR;
        break;
      case AV_LOG_WARNING:
        om_level = OM_LEVEL_WARNING;
        break;
      default:
        break;
    }
    logPrintf(OM_CATEGORY_NONE, om_level, format, ap);
  });

  loaded_ = true;
  return true;
}

auto LibAVUtil::isLoaded() const -> bool {
  return loaded_;
}

auto avPixelFormatToOmPixelFormat(AVPixelFormat av_fmt) -> OMPixelFormat {
  switch (av_fmt) {
    case AV_PIX_FMT_RGB24: return OM_FORMAT_R8G8B8A8;
    case AV_PIX_FMT_RGBA: return OM_FORMAT_R8G8B8A8;
    case AV_PIX_FMT_BGRA: return OM_FORMAT_B8G8R8A8;
    case AV_PIX_FMT_YUV420P: return OM_FORMAT_YUV420P;
    case AV_PIX_FMT_YUV422P: return OM_FORMAT_YUV422P;
    case AV_PIX_FMT_YUV444P: return OM_FORMAT_YUV444P;
    case AV_PIX_FMT_YUVJ420P: return OM_FORMAT_YUVJ420P;
    case AV_PIX_FMT_YUVJ422P: return OM_FORMAT_YUVJ422P;
    case AV_PIX_FMT_YUVJ444P: return OM_FORMAT_YUVJ444P;
    case AV_PIX_FMT_NV12: return OM_FORMAT_NV12;
    case AV_PIX_FMT_NV21: return OM_FORMAT_NV21;
    case AV_PIX_FMT_GRAY8: return OM_FORMAT_GRAY8;
    case AV_PIX_FMT_GRAY16LE:
    case AV_PIX_FMT_GRAY16BE: return OM_FORMAT_GRAY16;
    case AV_PIX_FMT_P010LE:
    case AV_PIX_FMT_P010BE: return OM_FORMAT_P010;
    case AV_PIX_FMT_P012LE:
    case AV_PIX_FMT_P012BE: return OM_FORMAT_P012;
    case AV_PIX_FMT_P016LE:
    case AV_PIX_FMT_P016BE: return OM_FORMAT_P016;
    case AV_PIX_FMT_YUV420P10LE:
    case AV_PIX_FMT_YUV420P10BE: return OM_FORMAT_YUV420P10;
    case AV_PIX_FMT_YUV420P12LE:
    case AV_PIX_FMT_YUV420P12BE: return OM_FORMAT_YUV420P12;
    case AV_PIX_FMT_YUV420P16LE:
    case AV_PIX_FMT_YUV420P16BE: return OM_FORMAT_YUV420P16;
    case AV_PIX_FMT_YUV422P10LE:
    case AV_PIX_FMT_YUV422P10BE: return OM_FORMAT_YUV422P10;
    case AV_PIX_FMT_YUV422P12LE:
    case AV_PIX_FMT_YUV422P12BE: return OM_FORMAT_YUV422P12;
    case AV_PIX_FMT_YUV422P16LE:
    case AV_PIX_FMT_YUV422P16BE: return OM_FORMAT_YUV422P16;
    case AV_PIX_FMT_YUV444P10LE:
    case AV_PIX_FMT_YUV444P10BE: return OM_FORMAT_YUV444P10;
    case AV_PIX_FMT_YUV444P12LE:
    case AV_PIX_FMT_YUV444P12BE: return OM_FORMAT_YUV444P12;
    case AV_PIX_FMT_YUV444P16LE:
    case AV_PIX_FMT_YUV444P16BE: return OM_FORMAT_YUV444P16;
    case AV_PIX_FMT_YUVA444P10LE: return OM_FORMAT_YUVA444P10;
    case AV_PIX_FMT_YUVA444P12LE: return OM_FORMAT_YUVA444P12;
    case AV_PIX_FMT_YUVA444P16LE: return OM_FORMAT_YUVA444P16;
    default: return OM_FORMAT_UNKNOWN;
  }
}

auto avColorSpaceToOmColorSpace(AVColorSpace av_cs) -> OMColorSpace {
  switch (av_cs) {
    case AVCOL_SPC_BT709: return OM_COLOR_SPACE_BT709;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
      return OM_COLOR_SPACE_BT601;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL: return OM_COLOR_SPACE_BT2020;
    case AVCOL_SPC_SMPTE240M: return OM_COLOR_SPACE_SMPTE240M;
    default: return OM_COLOR_SPACE_UNKNOWN;
  }
}

auto avColorTransferToOmTransfer(AVColorTransferCharacteristic av_trc) -> OMTransferCharacteristic {
  switch (av_trc) {
    case AVCOL_TRC_BT709: return OM_TRANSFER_BT709;
    case AVCOL_TRC_GAMMA22: return OM_TRANSFER_GAMMA22;
    case AVCOL_TRC_GAMMA28: return OM_TRANSFER_GAMMA28;
    case AVCOL_TRC_SMPTE170M: return OM_TRANSFER_BT601;
    case AVCOL_TRC_SMPTE240M: return OM_TRANSFER_SMPTE240M;
    case AVCOL_TRC_LINEAR: return OM_TRANSFER_LINEAR;
    case AVCOL_TRC_SMPTE2084: return OM_TRANSFER_SMPTE2084;
    case AVCOL_TRC_ARIB_STD_B67: return OM_TRANSFER_HLG;
    case AVCOL_TRC_IEC61966_2_1: return OM_TRANSFER_SRGB;
    default: return OM_TRANSFER_UNKNOWN;
  }
}

auto avColorPrimariesToOmPrimaries(AVColorPrimaries av_pri) -> OMColorPrimaries {
  switch (av_pri) {
    case AVCOL_PRI_BT709: return OM_PRIMARIES_BT709;
    case AVCOL_PRI_BT470M: return OM_PRIMARIES_BT470M;
    case AVCOL_PRI_BT470BG: return OM_PRIMARIES_BT470BG;
    case AVCOL_PRI_SMPTE170M: return OM_PRIMARIES_BT601;
    case AVCOL_PRI_SMPTE240M: return OM_PRIMARIES_SMPTE240M;
    case AVCOL_PRI_FILM: return OM_PRIMARIES_FILM;
    case AVCOL_PRI_BT2020: return OM_PRIMARIES_BT2020;
    case AVCOL_PRI_SMPTE428: return OM_PRIMARIES_SMPTE428;
    case AVCOL_PRI_SMPTE431: return OM_PRIMARIES_SMPTE431;
    case AVCOL_PRI_SMPTE432: return OM_PRIMARIES_SMPTE432;
    case AVCOL_PRI_EBU3213: return OM_PRIMARIES_EBU3213;

    case AVCOL_PRI_UNSPECIFIED:
    case AVCOL_PRI_RESERVED0:
    case AVCOL_PRI_RESERVED:
    default:
      return OM_PRIMARIES_UNKNOWN;
  }
}

auto avColorRangeToOmRange(AVColorRange av_range) -> OMColorRange {
  switch (av_range) {
    case AVCOL_RANGE_MPEG: return OM_COLOR_RANGE_MPEG;
    case AVCOL_RANGE_JPEG: return OM_COLOR_RANGE_JPEG;
    default: return OM_COLOR_RANGE_UNSPECIFIED;
  }
}

auto omColorRangeToAvRange(OMColorRange om_range) -> AVColorRange {
  switch (om_range) {
    case OM_COLOR_RANGE_MPEG: return AVCOL_RANGE_MPEG;
    case OM_COLOR_RANGE_JPEG: return AVCOL_RANGE_JPEG;
    default: return AVCOL_RANGE_UNSPECIFIED;
  }
}
auto avSampleFormatToOmSampleFormat(AVSampleFormat av_fmt) -> OMSampleFormat {
  switch (av_fmt) {
    case AV_SAMPLE_FMT_U8:
    case AV_SAMPLE_FMT_U8P: return OM_SAMPLE_U8;
    case AV_SAMPLE_FMT_S16:
    case AV_SAMPLE_FMT_S16P: return OM_SAMPLE_S16;
    case AV_SAMPLE_FMT_S32:
    case AV_SAMPLE_FMT_S32P: return OM_SAMPLE_S32;
    case AV_SAMPLE_FMT_FLT:
    case AV_SAMPLE_FMT_FLTP: return OM_SAMPLE_F32;
    case AV_SAMPLE_FMT_DBL:
    case AV_SAMPLE_FMT_DBLP: return OM_SAMPLE_F64;
    default: return OM_SAMPLE_S16;
  }
}

auto omColorSpaceToAvColorSpace(OMColorSpace om_cs) -> AVColorSpace {
  switch (om_cs) {
    case OM_COLOR_SPACE_BT709: return AVCOL_SPC_BT709;
    case OM_COLOR_SPACE_BT601: return AVCOL_SPC_SMPTE170M;
    case OM_COLOR_SPACE_BT2020: return AVCOL_SPC_BT2020_NCL;
    case OM_COLOR_SPACE_SMPTE240M: return AVCOL_SPC_SMPTE240M;
    case OM_COLOR_SPACE_RGB: return AVCOL_SPC_RGB;
    default: return AVCOL_SPC_UNSPECIFIED;
  }
}

auto omColorTransferToAvTransfer(OMTransferCharacteristic om_trc) -> AVColorTransferCharacteristic {
  switch (om_trc) {
    case OM_TRANSFER_BT709: return AVCOL_TRC_BT709;
    case OM_TRANSFER_GAMMA22: return AVCOL_TRC_GAMMA22;
    case OM_TRANSFER_GAMMA28: return AVCOL_TRC_GAMMA28;
    case OM_TRANSFER_BT601: return AVCOL_TRC_SMPTE170M;
    case OM_TRANSFER_SMPTE240M: return AVCOL_TRC_SMPTE240M;
    case OM_TRANSFER_LINEAR: return AVCOL_TRC_LINEAR;
    case OM_TRANSFER_SMPTE2084: return AVCOL_TRC_SMPTE2084;
    case OM_TRANSFER_HLG: return AVCOL_TRC_ARIB_STD_B67;
    case OM_TRANSFER_SRGB: return AVCOL_TRC_IEC61966_2_1;
    default: return AVCOL_TRC_UNSPECIFIED;
  }
}

auto omColorPrimariesToAvPrimaries(OMColorPrimaries om_pri) -> AVColorPrimaries {
  switch (om_pri) {
    case OM_PRIMARIES_BT709: return AVCOL_PRI_BT709;
    case OM_PRIMARIES_BT470M: return AVCOL_PRI_BT470M;
    case OM_PRIMARIES_BT470BG: return AVCOL_PRI_BT470BG;
    case OM_PRIMARIES_BT601: return AVCOL_PRI_SMPTE170M;
    case OM_PRIMARIES_SMPTE240M: return AVCOL_PRI_SMPTE240M;
    case OM_PRIMARIES_FILM: return AVCOL_PRI_FILM;
    case OM_PRIMARIES_BT2020: return AVCOL_PRI_BT2020;
    case OM_PRIMARIES_SMPTE428: return AVCOL_PRI_SMPTE428;
    case OM_PRIMARIES_SMPTE431: return AVCOL_PRI_SMPTE431;
    case OM_PRIMARIES_SMPTE432: return AVCOL_PRI_SMPTE432;
    case OM_PRIMARIES_EBU3213: return AVCOL_PRI_EBU3213;
    default: return AVCOL_PRI_UNSPECIFIED;
  }
}

auto omPixelFormatToAvPixelFormat(OMPixelFormat om_fmt) -> AVPixelFormat {
  switch (om_fmt) {
    case OM_FORMAT_R8G8B8A8: return AV_PIX_FMT_RGBA;
    case OM_FORMAT_B8G8R8A8: return AV_PIX_FMT_BGRA;
    case OM_FORMAT_YUV420P: return AV_PIX_FMT_YUV420P;
    case OM_FORMAT_YUV422P: return AV_PIX_FMT_YUV422P;
    case OM_FORMAT_YUV444P: return AV_PIX_FMT_YUV444P;
    case OM_FORMAT_YUVJ420P: return AV_PIX_FMT_YUVJ420P;
    case OM_FORMAT_YUVJ422P: return AV_PIX_FMT_YUVJ422P;
    case OM_FORMAT_YUVJ444P: return AV_PIX_FMT_YUVJ444P;
    case OM_FORMAT_NV12: return AV_PIX_FMT_NV12;
    case AV_PIX_FMT_NV21: return AV_PIX_FMT_NV21;
    case OM_FORMAT_GRAY8: return AV_PIX_FMT_GRAY8;
    case OM_FORMAT_GRAY16: return AV_PIX_FMT_GRAY16LE;
    case OM_FORMAT_P010: return AV_PIX_FMT_P010LE;
    case OM_FORMAT_P012: return AV_PIX_FMT_P012LE;
    case OM_FORMAT_P016: return AV_PIX_FMT_P016LE;
    case OM_FORMAT_YUV420P10: return AV_PIX_FMT_YUV420P10LE;
    case OM_FORMAT_YUV420P12: return AV_PIX_FMT_YUV420P12LE;
    case OM_FORMAT_YUV420P16: return AV_PIX_FMT_YUV420P16LE;
    case OM_FORMAT_YUV422P10: return AV_PIX_FMT_YUV422P10LE;
    case OM_FORMAT_YUV422P12: return AV_PIX_FMT_YUV422P12LE;
    case OM_FORMAT_YUV422P16: return AV_PIX_FMT_YUV422P16LE;
    case OM_FORMAT_YUV444P10: return AV_PIX_FMT_YUV444P10LE;
    case OM_FORMAT_YUV444P12: return AV_PIX_FMT_YUV444P12LE;
    case OM_FORMAT_YUV444P16: return AV_PIX_FMT_YUV444P16LE;
    case OM_FORMAT_YUVA444P10: return AV_PIX_FMT_YUVA444P10LE;
    case OM_FORMAT_YUVA444P12: return AV_PIX_FMT_YUVA444P12LE;
    case OM_FORMAT_YUVA444P16: return AV_PIX_FMT_YUVA444P16LE;
    default: return AV_PIX_FMT_NONE;
  }
}

auto omSampleFormatToAvSampleFormat(OMSampleFormat om_fmt) -> AVSampleFormat {
  switch (om_fmt) {
    case OM_SAMPLE_U8: return AV_SAMPLE_FMT_U8;
    case OM_SAMPLE_S16: return AV_SAMPLE_FMT_S16;
    case OM_SAMPLE_S32: return AV_SAMPLE_FMT_S32;
    case OM_SAMPLE_F32: return AV_SAMPLE_FMT_FLT;
    case OM_SAMPLE_F64: return AV_SAMPLE_FMT_DBL;
    default: return AV_SAMPLE_FMT_NONE;
  }
}

auto av_make_q(int num, int den) -> AVRational {
  return {num, den};
}

// libavcodec/defs.h's values, spelled out: older headers name them FF_PROFILE_*.
constexpr int AV_UNKNOWN_PROFILE = -99;
constexpr int AV_HEVC_REXT = 4;
constexpr int AV_HEVC_SCC = 9;
constexpr int AV_MPEG2_AAC_LOW = 128;

auto omProfileToAvProfile(OMCodecId codec, OMProfile profile) -> int {
  if (profile == OM_PROFILE_NONE) return AV_UNKNOWN_PROFILE;
  const int p = static_cast<int>(profile);
  switch (codec) {
    case OM_CODEC_PRORES:
    case OM_CODEC_VC3: return p - 1;
    case OM_CODEC_AAC: return p >= OM_PROFILE_MPEG2_AAC_LOW ? p : p - 1;
    case OM_CODEC_H265:
      if (profile == OM_PROFILE_H265_SCC) return AV_HEVC_SCC;
      return p > OM_PROFILE_H265_REXT ? AV_HEVC_REXT : p;
    default: return p;
  }
}

auto avProfileToOmProfile(OMCodecId codec, int profile) -> OMProfile {
  if (profile < 0) return OM_PROFILE_NONE;
  switch (codec) {
    case OM_CODEC_PRORES:
    case OM_CODEC_VC3: return static_cast<OMProfile>(profile + 1);
    case OM_CODEC_AAC: return static_cast<OMProfile>(profile >= AV_MPEG2_AAC_LOW ? profile : profile + 1);
    case OM_CODEC_H265:
      if (profile == AV_HEVC_SCC) return OM_PROFILE_H265_SCC;
      return static_cast<OMProfile>(profile);
    default: return static_cast<OMProfile>(profile);
  }
}

template<>
void AVDeleter<::AVFrame>::operator()(::AVFrame* ptr) const {
  if (ptr) LibAVUtil::getInstance().av_frame_free(&ptr);
}

} // namespace openmedia
