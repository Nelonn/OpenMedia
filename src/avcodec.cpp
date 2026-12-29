#include "avcodec.hpp"
#include "ffmpeg_loader.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <string_view>
#include <memory>
#include <openmedia/codec_api.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/codec_registry.hpp>
#include <vector>
#include <format>
#include <codecs.hpp>

namespace openmedia {

auto LibAVCodec::getInstance() -> LibAVCodec& {
  static LibAVCodec instance;
  return instance;
}

auto LibAVCodec::load() -> bool {
  if (loaded_) return true;

  std::lock_guard<std::mutex> lock(load_mutex_);
  if (loaded_) return true;

  if (!LibAVUtil::getInstance().isLoaded()) {
    if (!LibAVUtil::getInstance().load()) {
      return false;
    }
  }

  if (!loadFFmpegLibrary(library_, "avcodec", LIBAVCODEC_VERSION_MAJOR, [&](auto resolve) {
        return resolve(avcodec_find_decoder, "avcodec_find_decoder") &&
               resolve(avcodec_find_encoder, "avcodec_find_encoder") &&
               resolve(avcodec_alloc_context3, "avcodec_alloc_context3") &&
               resolve(avcodec_open2, "avcodec_open2") &&
               resolve(avcodec_free_context, "avcodec_free_context") &&
               resolve(avcodec_send_packet, "avcodec_send_packet") &&
               resolve(avcodec_receive_frame, "avcodec_receive_frame") &&
               resolve(avcodec_send_frame, "avcodec_send_frame") &&
               resolve(avcodec_receive_packet, "avcodec_receive_packet") &&
               resolve(avcodec_flush_buffers, "avcodec_flush_buffers") &&
               resolve(avcodec_get_type, "avcodec_get_type") &&
               resolve(avcodec_get_name, "avcodec_get_name") &&
               resolve(av_codec_iterate, "av_codec_iterate") &&
               resolve(av_codec_is_decoder, "av_codec_is_decoder") &&
               resolve(av_codec_is_encoder, "av_codec_is_encoder") &&
               resolve(av_packet_alloc, "av_packet_alloc") &&
               resolve(av_packet_free, "av_packet_free") &&
               resolve(av_packet_unref, "av_packet_unref") &&
               resolve(av_packet_ref, "av_packet_ref") &&
               resolve(av_packet_clone, "av_packet_clone") &&
               resolve(av_packet_move_ref, "av_packet_move_ref") &&
               resolve(av_new_packet, "av_new_packet") &&
               resolve(av_grow_packet, "av_grow_packet") &&
               resolve(av_shrink_packet, "av_shrink_packet") &&
               resolve(av_parser_init, "av_parser_init") &&
               resolve(av_parser_parse2, "av_parser_parse2") &&
               resolve(av_parser_close, "av_parser_close");
      })) {
    return false;
  }

  loaded_ = true;
  return true;
}

auto LibAVCodec::isLoaded() const -> bool {
  return loaded_;
}

template<>
void AVDeleter<::AVCodecContext>::operator()(::AVCodecContext* ptr) const {
  if (ptr) LibAVCodec::getInstance().avcodec_free_context(&ptr);
}

template<>
void AVDeleter<::AVPacket>::operator()(::AVPacket* ptr) const {
  if (ptr) LibAVCodec::getInstance().av_packet_free(&ptr);
}

template<>
void AVDeleter<::AVCodecParserContext>::operator()(::AVCodecParserContext* ptr) const {
  if (ptr) LibAVCodec::getInstance().av_parser_close(ptr);
}

// `value` in units of 1/scale. In 64 bits: FFmpeg writes 1000 nits as 10000000/10000, which times
// the scale does not fit in an int.
template <class T>
static auto scaleRational(const AVRational& value, int64_t scale) -> T {
  return value.den != 0 ? static_cast<T>(value.num * scale / value.den) : T {0};
}

// The QuickTime four-CC of a ProRes profile, as FFmpeg keeps it in codec_tag; 0 when not stated.
static auto proresCodecTag(OMProfile profile) -> unsigned {
  switch (profile) {
    case OM_PROFILE_PRORES_PROXY: return MKTAG('a', 'p', 'c', 'o');
    case OM_PROFILE_PRORES_LT: return MKTAG('a', 'p', 'c', 's');
    case OM_PROFILE_PRORES_STANDARD: return MKTAG('a', 'p', 'c', 'n');
    case OM_PROFILE_PRORES_HQ: return MKTAG('a', 'p', 'c', 'h');
    case OM_PROFILE_PRORES_4444: return MKTAG('a', 'p', '4', 'h');
    case OM_PROFILE_PRORES_XQ: return MKTAG('a', 'p', '4', 'x');
    default: return 0;
  }
}

class FFmpegDecoder final : public Decoder {
public:
  explicit FFmpegDecoder(const AVCodec* codec)
      : av_codec_(codec) {}

  ~FFmpegDecoder() override {
    release();
  }

  auto configure(const DecoderOptions& options) -> OMError override {
    auto& codec_loader = LibAVCodec::getInstance();
    auto& util_loader = LibAVUtil::getInstance();

    if (!util_loader.isLoaded()) {
      if (!util_loader.load()) {
        return OM_CODEC_NOT_SUPPORTED;
      }
    }
    if (!codec_loader.isLoaded()) {
      if (!codec_loader.load()) {
        return OM_CODEC_NOT_SUPPORTED;
      }
    }

    const AVCodec* codec = av_codec_;
    if (!codec) {
      return OM_CODEC_NOT_SUPPORTED;
    }

    auto configure_context = [&](bool minimal) -> OMError {
      codec_ctx_.reset(codec_loader.avcodec_alloc_context3(codec));
      if (!codec_ctx_) {
        return OM_COMMON_OUT_OF_MEMORY;
      }

      if (!minimal) {
        if (options.time_base.den > 0) {
          codec_ctx_->pkt_timebase.num = options.time_base.num;
          codec_ctx_->pkt_timebase.den = options.time_base.den;
        }

        if (options.format.type == OM_MEDIA_VIDEO) {
          if (options.format.video.framerate.den > 0) {
            codec_ctx_->framerate.num = options.format.video.framerate.num;
            codec_ctx_->framerate.den = options.format.video.framerate.den;
          }
          codec_ctx_->coded_width = options.format.video.width;
          codec_ctx_->coded_height = options.format.video.height;
          // FFmpeg's ProRes decoder works at 12 bits only for the 4444 four-CCs it is given; without
          // one it decodes everything at 10.
          if (options.format.codec_id == OM_CODEC_PRORES) {
            codec_ctx_->codec_tag = proresCodecTag(options.format.profile);
          }
        }

        if (!options.extradata.empty()) {
          codec_ctx_->extradata_size = static_cast<int>(options.extradata.size());
          codec_ctx_->extradata = static_cast<uint8_t*>(
              util_loader.av_malloc(options.extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
          if (!codec_ctx_->extradata) {
            return OM_COMMON_OUT_OF_MEMORY;
          }
          memcpy(codec_ctx_->extradata, options.extradata.data(), options.extradata.size());
          memset(codec_ctx_->extradata + options.extradata.size(), 0, AV_INPUT_BUFFER_PADDING_SIZE);
        }
      }

      // Decoding threads (CODEC_THREADS: absent = FFmpeg's default of one thread, 0 = as many as
      // FFmpeg picks for this machine, n = n). Frame threads decode n pictures at once and hand
      // them out in order, n - 1 packets later; CODEC_DEC_LOW_DELAY keeps to slice threads (no
      // delay, parallel only where the stream has slices). Either way the pictures are the same
      // as with one thread: FFmpeg's threading is exact.
      if (options.extra.contains(CODEC_THREADS) &&
          (codec->capabilities & (AV_CODEC_CAP_FRAME_THREADS | AV_CODEC_CAP_SLICE_THREADS)) != 0) {
        const int threads = std::max(0, options.extra.getInt32(CODEC_THREADS, 1));
        codec_ctx_->thread_count = threads;
        codec_ctx_->thread_type = options.extra.getBool(CODEC_DEC_LOW_DELAY, false)
                                      ? FF_THREAD_SLICE
                                      : FF_THREAD_FRAME | FF_THREAD_SLICE;
      }

      const int ret = codec_loader.avcodec_open2(codec_ctx_.get(), codec, nullptr);
      if (ret < 0) {
        codec_ctx_.reset();
        return avErrorToOmError(ret);
      }

      return OM_SUCCESS;
    };

    OMError err = configure_context(false);
    if (err != OM_SUCCESS) {
      err = configure_context(true);
      if (err != OM_SUCCESS) {
        return err;
      }
    }

    frame_.reset(util_loader.av_frame_alloc());
    packet_.reset(codec_loader.av_packet_alloc());

    if (!frame_ || !packet_) {
      return OM_COMMON_OUT_OF_MEMORY;
    }

    initialized_ = true;
    return OM_SUCCESS;
  }

  auto getInfo() -> std::optional<DecodingInfo> override {
    if (!initialized_ || !codec_ctx_) {
      return std::nullopt;
    }

    DecodingInfo info;
    info.media_type = (codec_ctx_->codec_type == AVMEDIA_TYPE_VIDEO)
                          ? OM_MEDIA_VIDEO
                      : (codec_ctx_->codec_type == AVMEDIA_TYPE_AUDIO) ? OM_MEDIA_AUDIO
                                                                       : OM_MEDIA_NONE;

    if (info.media_type == OM_MEDIA_VIDEO) {
      info.video_format = VideoFormat {
          .format = avPixelFormatToOmPixelFormat(codec_ctx_->pix_fmt),
          .width = static_cast<uint32_t>(codec_ctx_->width),
          .height = static_cast<uint32_t>(codec_ctx_->height),
          .color_space = avColorSpaceToOmColorSpace(codec_ctx_->colorspace),
          .transfer_char = avColorTransferToOmTransfer(codec_ctx_->color_trc),
          .color_primaries = avColorPrimariesToOmPrimaries(codec_ctx_->color_primaries),
          .color_range = avColorRangeToOmRange(codec_ctx_->color_range),
      };
    } else if (info.media_type == OM_MEDIA_AUDIO) {
      auto& util = LibAVUtil::getInstance();
      info.audio_format = AudioFormat {
          .sample_format = avSampleFormatToOmSampleFormat(codec_ctx_->sample_fmt),
          .bits_per_sample = static_cast<uint8_t>(codec_ctx_->bits_per_coded_sample),
          .sample_rate = static_cast<uint32_t>(codec_ctx_->sample_rate),
          .channels = static_cast<uint32_t>(codec_ctx_->ch_layout.nb_channels),
          .planar = (util.av_sample_fmt_is_planar &&
                     util.av_sample_fmt_is_planar(codec_ctx_->sample_fmt) != 0),
      };
    }

    return info;
  }

  auto decode(const Packet& packet) -> Result<std::vector<Frame>, OMError> override {
    if (!initialized_ || !codec_ctx_ || !frame_ || !packet_) {
      return Err(OM_COMMON_NOT_INITIALIZED);
    }

    auto& codec_loader = LibAVCodec::getInstance();
    auto& util_loader = LibAVUtil::getInstance();

    std::vector<Frame> frames;

    int ret = 0;
    if (packet.bytes.empty()) {
      // An empty AVPacket is rejected; only a null one starts the drain, without which
      // the pictures still held for reordering are lost at the end of the stream.
      ret = codec_loader.avcodec_send_packet(codec_ctx_.get(), nullptr);
      if (ret < 0 && ret != AVERROR_EOF) return Err(avErrorToOmError(ret));
    } else {
      auto pkt_data = packet.bytes;
      ret = codec_loader.av_new_packet(packet_.get(), static_cast<int>(pkt_data.size()));
      if (ret < 0) {
        return Err(avErrorToOmError(ret));
      }
      memcpy(packet_->data, pkt_data.data(), pkt_data.size());
      packet_->pts = packet.pts;
      packet_->dts = packet.dts;
      packet_->stream_index = packet.stream_index;

      ret = codec_loader.avcodec_send_packet(codec_ctx_.get(), packet_.get());
      codec_loader.av_packet_unref(packet_.get());
      if (ret < 0) {
        return Err(avErrorToOmError(ret));
      }
    }

    while (true) {
      int ret = codec_loader.avcodec_receive_frame(codec_ctx_.get(), frame_.get());
      if (ret == AVERROR_EOF || ret == AVERROR(EAGAIN)) {
        break;
      }
      if (ret < 0) {
        return Err(avErrorToOmError(ret));
      }

      auto frame = convertAVFrameToFrame(codec_ctx_->codec_type, frame_.get());
      if (frame.has_value()) {
        frames.push_back(std::move(*frame));
      }

      util_loader.av_frame_unref(frame_.get());
    }

    return Ok(std::move(frames));
  }

  void flush() override {
    if (initialized_ && codec_ctx_) {
      auto& codec_loader = LibAVCodec::getInstance();
      if (codec_loader.avcodec_flush_buffers) {
        codec_loader.avcodec_flush_buffers(codec_ctx_.get());
      }
    }
  }

private:
  static auto toDolbyVision(const AVDOVIMetadata& in) -> std::shared_ptr<const OMDolbyVisionMetadata> {
    const auto toFloat = [](AVRational r) { return r.den != 0 ? static_cast<float>(av_q2d(r)) : 0.0f; };
    const AVDOVIRpuDataHeader& header = *av_dovi_get_header(&in);
    const AVDOVIDataMapping& mapping = *av_dovi_get_mapping(&in);
    const AVDOVIColorMetadata& color = *av_dovi_get_color(&in);
    const auto coefficient = [&](int64_t value) {
      return static_cast<float>(std::ldexp(static_cast<double>(value), -header.coef_log2_denom));
    };

    auto out = std::make_shared<OMDolbyVisionMetadata>();
    for (int c = 0; c < 3; ++c) {
      const AVDOVIReshapingCurve& from = mapping.curves[c];
      OMDolbyVisionCurve& to = out->curves[c];
      if (from.num_pivots < 2 || from.num_pivots > std::size(to.pivots)) return nullptr;
      to.num_pivots = from.num_pivots;
      for (int i = 0; i < from.num_pivots; ++i) {
        to.pivots[i] = std::ldexp(static_cast<float>(from.pivots[i]), -header.bl_bit_depth);
      }
      for (int i = 0; i + 1 < from.num_pivots; ++i) {
        OMDolbyVisionCurve::Piece& piece = to.pieces[i];
        if (from.mapping_idc[i] == AV_DOVI_MAPPING_MMR) {
          piece.mmr_order = from.mmr_order[i];
          piece.mmr_constant = coefficient(from.mmr_constant[i]);
          for (int j = 0; j < std::min<int>(from.mmr_order[i], 3); ++j) {
            for (int k = 0; k < 7; ++k) piece.mmr[j][k] = coefficient(from.mmr_coef[i][j][k]);
          }
        } else {
          for (int k = 0; k <= std::min<int>(from.poly_order[i], 2); ++k) {
            piece.polynomial[k] = coefficient(from.poly_coef[i][k]);
          }
        }
      }
    }
    for (int i = 0; i < 9; ++i) {
      out->ycc_to_rgb[i / 3][i % 3] = toFloat(color.ycc_to_rgb_matrix[i]);
      out->rgb_to_lms[i / 3][i % 3] = toFloat(color.rgb_to_lms_matrix[i]);
    }
    for (int i = 0; i < 3; ++i) out->ycc_offset[i] = toFloat(color.ycc_to_rgb_offset[i]);
    out->source_min_pq = color.source_min_pq;
    out->source_max_pq = color.source_max_pq;
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(59, 12, 100)
    for (int i = 0; i < in.num_ext_blocks; ++i) {
      const AVDOVIDmData& block = *av_dovi_get_ext(&in, i);
      if (block.level != 1) continue;
      out->min_pq = block.l1.min_pq;
      out->max_pq = block.l1.max_pq;
      out->avg_pq = block.l1.avg_pq;
      out->has_light = block.l1.max_pq > 0;
    }
#endif
    return out;
  }

  static auto convertAVFrameToFrame(AVMediaType media_type, AVFrame* av_frame) -> std::optional<Frame> {
    if (!av_frame) return std::nullopt;

    auto& util = LibAVUtil::getInstance();

    Frame frame;
    frame.pts = (av_frame->pts != AV_NOPTS_VALUE) ? static_cast<uint64_t>(av_frame->pts) : 0;
    frame.dts = (av_frame->pkt_dts != AV_NOPTS_VALUE) ? static_cast<uint64_t>(av_frame->pkt_dts) : 0;

    if (media_type == AVMEDIA_TYPE_VIDEO) {
      Picture picture;
      picture.format = avPixelFormatToOmPixelFormat(static_cast<AVPixelFormat>(av_frame->format));
      picture.width = static_cast<uint32_t>(av_frame->width);
      picture.height = static_cast<uint32_t>(av_frame->height);
      picture.color_space = avColorSpaceToOmColorSpace(av_frame->colorspace);
      picture.transfer_char = avColorTransferToOmTransfer(av_frame->color_trc);
      picture.color_primaries = avColorPrimariesToOmPrimaries(av_frame->color_primaries);
      picture.color_range = avColorRangeToOmRange(av_frame->color_range);
      picture.is_keyframe = (av_frame->flags & AV_FRAME_FLAG_KEY) != 0;

      // HDR metadata
      if (auto* sd = util.av_frame_get_side_data(av_frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA)) {
        auto* md = reinterpret_cast<AVMasteringDisplayMetadata*>(sd->data);
        picture.mastering_display.has_value = md->has_primaries && md->has_luminance;
        if (picture.mastering_display.has_value) {
          for (int i = 0; i < 3; ++i) {
            picture.mastering_display.display_primaries[i][0] = scaleRational<uint16_t>(md->display_primaries[i][0], 50000);
            picture.mastering_display.display_primaries[i][1] = scaleRational<uint16_t>(md->display_primaries[i][1], 50000);
          }
          picture.mastering_display.white_point[0] = scaleRational<uint16_t>(md->white_point[0], 50000);
          picture.mastering_display.white_point[1] = scaleRational<uint16_t>(md->white_point[1], 50000);
          picture.mastering_display.max_display_mastering_luminance = scaleRational<uint32_t>(md->max_luminance, 10000);
          picture.mastering_display.min_display_mastering_luminance = scaleRational<uint32_t>(md->min_luminance, 10000);
        }
      }

      if (auto* sd = util.av_frame_get_side_data(av_frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL)) {
        auto* cll = reinterpret_cast<AVContentLightMetadata*>(sd->data);
        picture.content_light_level.has_value = true;
        picture.content_light_level.max_content_light_level = static_cast<uint16_t>(cll->MaxCLL);
        picture.content_light_level.max_pic_average_light_level = static_cast<uint16_t>(cll->MaxFALL);
      }

      if (auto* sd = util.av_frame_get_side_data(av_frame, AV_FRAME_DATA_DOVI_METADATA)) {
        picture.dolby_vision = toDolbyVision(*reinterpret_cast<const AVDOVIMetadata*>(sd->data));
      }

      picture.allocate();

      int buffer_size = util.av_image_get_buffer_size(
          static_cast<AVPixelFormat>(av_frame->format),
          av_frame->width, av_frame->height, 1);

      if (buffer_size > 0) {
        int num_planes = getNumPlanes(picture.format);
        for (int i = 0; i < num_planes && i < 4; ++i) {
          if (av_frame->data[i] && picture.planes.getData(i)) {
            uint32_t plane_height = picture.getPlaneDimensions(i).second;
            int bytes_per_row = std::min(static_cast<uint32_t>(av_frame->linesize[i]), picture.planes.getLinesize(i));
            if (bytes_per_row > 0 && plane_height > 0) {
              for (uint32_t y = 0; y < plane_height; ++y) {
                memcpy(
                    picture.planes.getData(i) + static_cast<size_t>(y) * picture.planes.getLinesize(i),
                    av_frame->data[i] + static_cast<size_t>(y) * av_frame->linesize[i],
                    static_cast<size_t>(bytes_per_row));
              }
            }
          }
        }
      }

      frame.data = std::move(picture);

    } else if (media_type == AVMEDIA_TYPE_AUDIO) {
      AudioSamples samples;
      samples.format.sample_format = avSampleFormatToOmSampleFormat(static_cast<AVSampleFormat>(av_frame->format));
      samples.format.bits_per_sample = static_cast<uint8_t>(util.av_get_bytes_per_sample(static_cast<AVSampleFormat>(av_frame->format)) * 8);
      samples.format.sample_rate = static_cast<uint32_t>(av_frame->sample_rate);
      samples.format.channels = static_cast<uint32_t>(av_frame->ch_layout.nb_channels);
      samples.format.planar = (util.av_sample_fmt_is_planar &&
                               util.av_sample_fmt_is_planar(static_cast<AVSampleFormat>(av_frame->format)) != 0);
      samples.nb_samples = static_cast<uint32_t>(av_frame->nb_samples);

      samples.allocate();

      int bytes_per_sample = util.av_get_bytes_per_sample(static_cast<AVSampleFormat>(av_frame->format));
      size_t total_samples = static_cast<size_t>(av_frame->nb_samples) * av_frame->ch_layout.nb_channels;
      size_t buffer_size = total_samples * static_cast<size_t>(bytes_per_sample);

      if (buffer_size > 0 && samples.buffer && samples.buffer->bytes().size() >= buffer_size) {
        uint8_t* dst_ptr = samples.buffer->bytes().data();

        if (samples.format.planar) {
          size_t plane_samples = static_cast<size_t>(av_frame->nb_samples) * bytes_per_sample;
          for (int i = 0; i < av_frame->ch_layout.nb_channels && i < 8; ++i) {
            if (av_frame->data[i]) {
              memcpy(dst_ptr + i * plane_samples, av_frame->data[i], plane_samples);
              samples.planes.setData(i, dst_ptr + i * plane_samples, static_cast<uint32_t>(plane_samples));
            }
          }
        } else if (av_frame->data[0]) {
          memcpy(dst_ptr, av_frame->data[0], buffer_size);
        }
      }

      frame.data = std::move(samples);
    }

    return frame;
  }

  void release() {
    codec_ctx_.reset();
    frame_.reset();
    packet_.reset();
    initialized_ = false;
  }

  const AVCodec* av_codec_;
  AVPtr<AVCodecContext> codec_ctx_;
  AVPtr<AVFrame> frame_;
  AVPtr<AVPacket> packet_;
  bool initialized_ = false;
};

class FFmpegEncoder final : public Encoder {
public:
  explicit FFmpegEncoder(const AVCodec* codec)
      : av_codec_(codec) {}

  ~FFmpegEncoder() override {
    release();
  }

  auto configure(const EncoderOptions& options) -> OMError override {
    force_keyframe_ = false;
    is_video_ = options.format.type == OM_MEDIA_VIDEO;
    auto& codec_loader = LibAVCodec::getInstance();
    auto& util_loader = LibAVUtil::getInstance();

    if (!util_loader.isLoaded()) {
      if (!util_loader.load()) {
        return OM_CODEC_NOT_SUPPORTED;
      }
    }
    if (!codec_loader.isLoaded()) {
      if (!codec_loader.load()) {
        return OM_CODEC_NOT_SUPPORTED;
      }
    }

    const AVCodec* codec = av_codec_;
    if (!codec) {
      return OM_CODEC_NOT_SUPPORTED;
    }

    codec_ctx_.reset(codec_loader.avcodec_alloc_context3(codec));
    if (!codec_ctx_) {
      return OM_COMMON_OUT_OF_MEMORY;
    }

    if (options.format.type == OM_MEDIA_VIDEO) {
      configured_video_format_ = options.video_format;
      codec_ctx_->width = static_cast<int>(options.video_format.width);
      codec_ctx_->height = static_cast<int>(options.video_format.height);
      codec_ctx_->time_base.num = 1;
      codec_ctx_->time_base.den = 1000;
      if (options.format.video.framerate.den > 0) {
        codec_ctx_->framerate.num = options.format.video.framerate.num;
        codec_ctx_->framerate.den = options.format.video.framerate.den;
      }
      codec_ctx_->pix_fmt = omPixelFormatToAvPixelFormat(options.video_format.format);
      codec_ctx_->colorspace = omColorSpaceToAvColorSpace(options.video_format.color_space);
      codec_ctx_->color_trc = omColorTransferToAvTransfer(options.video_format.transfer_char);
      codec_ctx_->color_primaries = omColorPrimariesToAvPrimaries(options.video_format.color_primaries);
    } else if (options.format.type == OM_MEDIA_AUDIO) {
      codec_ctx_->sample_rate = static_cast<int>(options.audio_format.sample_rate);
      codec_ctx_->sample_fmt = omSampleFormatToAvSampleFormat(options.audio_format.sample_format);
      codec_ctx_->ch_layout.nb_channels = static_cast<int>(options.audio_format.channels);
      codec_ctx_->time_base.num = 1;
      codec_ctx_->time_base.den = codec_ctx_->sample_rate;
    }

    // The profile asked for. prores_ks and dnxhd take it as their own "profile" option (DNxHR is
    // only written when told dnxhr_lb .. dnxhr_444); prores_aw, libfdk_aac and others read the
    // context's. Encoders whose own option is a name (libx264's "high") refuse the number and
    // keep reading the context.
    if (const int profile = omProfileToAvProfile(options.format.codec_id, options.format.profile);
        profile != omProfileToAvProfile(options.format.codec_id, OM_PROFILE_NONE)) {
      codec_ctx_->profile = profile;
      // Only an encoder with a priv_class has an AVClass at the head of priv_data to set it on.
      if (codec->priv_class && codec_ctx_->priv_data) {
        util_loader.av_opt_set_int(codec_ctx_->priv_data, "profile", profile, 0);
      }
    }

    auto apply_rc = [&](const RateControlParams& rc) {
      std::visit([&]<typename T0>(T0&& p) {
        using T = std::decay_t<T0>;
        if constexpr (std::is_same_v<T, CbrParams>) {
          codec_ctx_->bit_rate = p.bitrate.target_bitrate;
          codec_ctx_->rc_min_rate = p.bitrate.target_bitrate;
          codec_ctx_->rc_max_rate = p.bitrate.target_bitrate;
          if (p.bitrate.vbv) {
            codec_ctx_->rc_buffer_size = static_cast<int>(p.bitrate.vbv->buffer_size);
          }
        } else if constexpr (std::is_same_v<T, VbrParams>) {
          codec_ctx_->bit_rate = p.bitrate.target_bitrate;
          if (p.bitrate.max_bitrate) {
            codec_ctx_->rc_max_rate = *p.bitrate.max_bitrate;
          }
          if (p.bitrate.vbv) {
            codec_ctx_->rc_buffer_size = static_cast<int>(p.bitrate.vbv->buffer_size);
          }
        } else if constexpr (std::is_same_v<T, CrfParams>) {
          util_loader.av_dict_set(&options_dict_, "crf", std::to_string(p.quality).c_str(), 0);
        } else if constexpr (std::is_same_v<T, CqpParams>) {
          codec_ctx_->global_quality = p.qp_i;
        } else if constexpr (std::is_same_v<T, AbrParams>) {
          codec_ctx_->bit_rate = p.target_bitrate;
        }
      },
                 rc.params);
    };

    apply_rc(options.rate_control);

    int ret = codec_loader.avcodec_open2(codec_ctx_.get(), codec, &options_dict_);
    if (ret < 0) {
      codec_ctx_.reset();
      return avErrorToOmError(ret);
    }

    packet_.reset(codec_loader.av_packet_alloc());
    if (!packet_) {
      return OM_COMMON_OUT_OF_MEMORY;
    }

    initialized_ = true;
    return OM_SUCCESS;
  }

  auto getInfo() -> EncodingInfo override {
    EncodingInfo info;
    if (initialized_ && codec_ctx_ && codec_ctx_->extradata_size > 0) {
      info.extradata.assign(codec_ctx_->extradata, codec_ctx_->extradata + codec_ctx_->extradata_size);
    }
    info.mastering_display = configured_video_format_.mastering_display;
    info.content_light_level = configured_video_format_.content_light_level;
    if (initialized_ && codec_ctx_ && codec_ctx_->codec_type == AVMEDIA_TYPE_AUDIO) {
      info.encoder_delay = static_cast<uint32_t>(std::max(codec_ctx_->initial_padding, 0));
    }
    return info;
  }

  auto encode(const Frame& frame) -> Result<std::vector<Packet>, OMError> override {
    if (!initialized_ || !codec_ctx_ || !packet_) {
      return Err(OM_COMMON_NOT_INITIALIZED);
    }

    auto& codec_loader = LibAVCodec::getInstance();
    auto& util_loader = LibAVUtil::getInstance();

    std::vector<Packet> packets;

    AVFrame* av_frame = nullptr;
    AVPtr<AVFrame> raii_frame;

    if (!frame.data.valueless_by_exception()) {
      raii_frame.reset(util_loader.av_frame_alloc());
      av_frame = raii_frame.get();

      if (std::holds_alternative<Picture>(frame.data)) {
        const auto& pic = std::get<Picture>(frame.data);
        av_frame->format = omPixelFormatToAvPixelFormat(pic.format);
        av_frame->width = static_cast<int>(pic.width);
        av_frame->height = static_cast<int>(pic.height);
        av_frame->pts = static_cast<int64_t>(frame.pts);
        if (force_keyframe_) {
          av_frame->pict_type = AV_PICTURE_TYPE_I;
          av_frame->flags |= AV_FRAME_FLAG_KEY;
        }
        av_frame->colorspace = omColorSpaceToAvColorSpace(pic.color_space);
        av_frame->color_trc = omColorTransferToAvTransfer(pic.transfer_char);
        av_frame->color_primaries = omColorPrimariesToAvPrimaries(pic.color_primaries);
        av_frame->color_range = omColorRangeToAvRange(pic.color_range);

        if (pic.mastering_display.has_value) {
          if (auto* sd = util_loader.av_frame_new_side_data(av_frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA, sizeof(AVMasteringDisplayMetadata))) {
            auto* md = reinterpret_cast<AVMasteringDisplayMetadata*>(sd->data);
            for (int i = 0; i < 3; ++i) {
              md->display_primaries[i][0] = av_make_q(pic.mastering_display.display_primaries[i][0], 50000);
              md->display_primaries[i][1] = av_make_q(pic.mastering_display.display_primaries[i][1], 50000);
            }
            md->white_point[0] = av_make_q(pic.mastering_display.white_point[0], 50000);
            md->white_point[1] = av_make_q(pic.mastering_display.white_point[1], 50000);
            md->max_luminance = av_make_q(pic.mastering_display.max_display_mastering_luminance, 10000);
            md->min_luminance = av_make_q(pic.mastering_display.min_display_mastering_luminance, 10000);
            md->has_primaries = 1;
            md->has_luminance = 1;
          }
        }

        if (pic.content_light_level.has_value) {
          if (auto* sd = util_loader.av_frame_new_side_data(av_frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL, sizeof(AVContentLightMetadata))) {
            auto* cll = reinterpret_cast<AVContentLightMetadata*>(sd->data);
            cll->MaxCLL = pic.content_light_level.max_content_light_level;
            cll->MaxFALL = pic.content_light_level.max_pic_average_light_level;
          }
        }

        int num_planes = getNumPlanes(pic.format);
        for (int i = 0; i < num_planes && i < 4; ++i) {
          av_frame->data[i] = pic.planes.data[i];
          av_frame->linesize[i] = static_cast<int>(pic.planes.linesize[i]);
        }
      } else if (std::holds_alternative<AudioSamples>(frame.data)) {
        const auto& samples = std::get<AudioSamples>(frame.data);
        av_frame->format = omSampleFormatToAvSampleFormat(samples.format.sample_format);
        av_frame->nb_samples = static_cast<int>(samples.nb_samples);
        av_frame->ch_layout.nb_channels = static_cast<int>(samples.format.channels);
        av_frame->sample_rate = static_cast<int>(samples.format.sample_rate);
        av_frame->pts = static_cast<int64_t>(frame.pts);

        if (samples.format.planar) {
          for (int i = 0; i < samples.format.channels && i < 8; ++i) {
            av_frame->data[i] = samples.planes.data[i];
          }
        } else {
          av_frame->data[0] = samples.planes.data[0];
        }
      }
    }

    int ret = codec_loader.avcodec_send_frame(codec_ctx_.get(), av_frame);
    if (ret < 0) {
      return Err(avErrorToOmError(ret));
    }
    if (av_frame && std::holds_alternative<Picture>(frame.data)) force_keyframe_ = false;

    while (true) {
      ret = codec_loader.avcodec_receive_packet(codec_ctx_.get(), packet_.get());
      if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
        break;
      }
      if (ret < 0) {
        return Err(avErrorToOmError(ret));
      }

      Packet pkt;
      pkt.allocate(static_cast<size_t>(packet_->size));
      memcpy(pkt.bytes.data(), packet_->data, packet_->size);
      pkt.pts = packet_->pts;
      pkt.dts = packet_->dts;
      pkt.duration = packet_->duration;
      pkt.is_keyframe = (packet_->flags & AV_PKT_FLAG_KEY) != 0;
      packets.push_back(std::move(pkt));

      codec_loader.av_packet_unref(packet_.get());
    }

    return Ok(std::move(packets));
  }

  auto updateBitrate(const RateControlParams& rc) -> OMError override {
    if (!initialized_ || !codec_ctx_) {
      return OM_COMMON_NOT_INITIALIZED;
    }

    std::visit([&](auto&& p) {
      using T = std::decay_t<decltype(p)>;
      if constexpr (std::is_same_v<T, CbrParams>) {
        codec_ctx_->bit_rate = p.bitrate.target_bitrate;
        codec_ctx_->rc_min_rate = p.bitrate.target_bitrate;
        codec_ctx_->rc_max_rate = p.bitrate.target_bitrate;
      } else if constexpr (std::is_same_v<T, VbrParams>) {
        codec_ctx_->bit_rate = p.bitrate.target_bitrate;
        if (p.bitrate.max_bitrate) {
          codec_ctx_->rc_max_rate = *p.bitrate.max_bitrate;
        }
      } else if constexpr (std::is_same_v<T, AbrParams>) {
        codec_ctx_->bit_rate = p.target_bitrate;
      }
    },
               rc.params);

    return OM_SUCCESS;
  }

  auto requestKeyframe() -> OMError override {
    if (!initialized_ || !codec_ctx_) return OM_COMMON_NOT_INITIALIZED;
    if (!is_video_) return OM_COMMON_NOT_SUPPORTED;
    force_keyframe_ = true;
    return OM_SUCCESS;
  }

private:
  void release() {
    auto& util_loader = LibAVUtil::getInstance();
    codec_ctx_.reset();
    packet_.reset();
    if (options_dict_) {
      util_loader.av_dict_free(&options_dict_);
    }
    initialized_ = false;
  }

  const AVCodec* av_codec_;
  AVPtr<AVCodecContext> codec_ctx_;
  AVPtr<AVPacket> packet_;
  VideoFormat configured_video_format_ = {};
  AVDictionary* options_dict_ = nullptr;
  bool initialized_ = false;
  bool is_video_ = false;
  bool force_keyframe_ = false;
};

// Minimal bump allocator for strings. Blocks are never moved or freed until
// destruction, so returned string_views stay valid forever.
class StringArena {
public:
  auto concat(std::string_view a, std::string_view b = {}) -> std::string_view {
    const size_t size = a.size() + b.size();
    if (size > left_) {
      const size_t block_size = std::max(size, BLOCK_SIZE);
      blocks_.push_back(std::make_unique_for_overwrite<char[]>(block_size));
      cur_ = blocks_.back().get();
      left_ = block_size;
    }
    char* out = cur_;
    memcpy(out, a.data(), a.size());
    memcpy(out + a.size(), b.data(), b.size());
    cur_ += size;
    left_ -= size;
    return {out, size};
  }

private:
  static constexpr size_t BLOCK_SIZE = 4096;
  std::vector<std::unique_ptr<char[]>> blocks_;
  char* cur_ = nullptr;
  size_t left_ = 0;
};

struct DynamicFFmpegDescriptors {
  std::vector<std::unique_ptr<CodecDescriptor>> descriptors;
  StringArena strings;
};

static auto collectFFmpegCodecs(LibAVCodec& loader) -> DynamicFFmpegDescriptors {
  DynamicFFmpegDescriptors result;
  void* opaque = nullptr;
  while (const AVCodec* codec = loader.av_codec_iterate(&opaque)) {
    OMCodecId om_id = avCodecIdToOmCodecId(codec->id);
    if (om_id == OM_CODEC_NONE) continue;

    const bool is_decoder = loader.av_codec_is_decoder(codec) != 0;
    const bool is_encoder = loader.av_codec_is_encoder(codec) != 0;
    if (!is_decoder && !is_encoder) continue;

    // FFmpeg lists a decoder and an encoder of the same name ("dca", "aac", ...) as two separate
    // AVCodecs. The registry keys descriptors by name and rejects the second, so fold them into
    // one descriptor or the decoder is lost whenever the encoder is iterated first.
    const std::string key = std::string("ffmpeg_") + codec->name;
    auto existing = std::find_if(result.descriptors.begin(), result.descriptors.end(), [&](const auto& d) {
      return d->name == key;
    });
    CodecDescriptor* desc = nullptr;
    std::unique_ptr<CodecDescriptor> fresh;
    if (existing != result.descriptors.end()) {
      desc = existing->get();
    } else {
      fresh = std::make_unique<CodecDescriptor>();
      desc = fresh.get();
      desc->codec_id = om_id;

      if (om_id == OM_CODEC_JPEG || om_id == OM_CODEC_PNG || om_id == OM_CODEC_WEBP ||
          om_id == OM_CODEC_BMP || om_id == OM_CODEC_TIFF || om_id == OM_CODEC_GIF ||
          om_id == OM_CODEC_TGA) {
        desc->type = OM_MEDIA_IMAGE;
      } else {
        desc->type = (codec->type == AVMEDIA_TYPE_VIDEO) ? OM_MEDIA_VIDEO : (codec->type == AVMEDIA_TYPE_AUDIO)  ? OM_MEDIA_AUDIO
                                                                        : (codec->type == AVMEDIA_TYPE_SUBTITLE) ? OM_MEDIA_SUBTITLE
                                                                                                                 : OM_MEDIA_NONE;
      }
      if (desc->type == OM_MEDIA_NONE) continue;

      desc->name = result.strings.concat("ffmpeg_", codec->name);
      if (codec->long_name) {
        desc->long_name = result.strings.concat(codec->long_name, " (FFmpeg)");
      }
      desc->vendor = "FFmpeg";
      desc->flags = FALLBACK;
    }
    if (codec->capabilities & (AV_CODEC_CAP_HARDWARE | AV_CODEC_CAP_HYBRID)) {
      desc->flags = static_cast<CodecFlags>(desc->flags | HARDWARE);
    }

    // av_codec_iterate yields each implementation ("vvc", "libvvenc"), so a descriptor opens
    // exactly its own AVCodec rather than the id's default.
    if (is_decoder) {
      // Decoders FFmpeg runs on several threads take CODEC_THREADS / CODEC_DEC_LOW_DELAY.
      if ((codec->capabilities & (AV_CODEC_CAP_FRAME_THREADS | AV_CODEC_CAP_SLICE_THREADS)) != 0 &&
          std::find(desc->options.begin(), desc->options.end(), CODEC_THREADS) == desc->options.end()) {
        desc->options.push_back(CODEC_THREADS);
        desc->options.push_back(CODEC_DEC_LOW_DELAY);
      }
      desc->decoder_factory = [codec] {
        return std::make_unique<FFmpegDecoder>(codec);
      };
    }
    if (is_encoder) {
      desc->encoder_factory = [codec] {
        return std::make_unique<FFmpegEncoder>(codec);
      };
    }

    if (fresh) result.descriptors.push_back(std::move(fresh));
  }
  return result;
}

void registerFFmpegCodecs(CodecRegistry* registry) noexcept {
  auto& loader = LibAVCodec::getInstance();
  if (!loader.load()) return;

  static const auto codecs = collectFFmpegCodecs(loader);
  for (const auto& desc : codecs.descriptors) {
    registry->registerCodec(desc.get());
  }
}

} // namespace openmedia
