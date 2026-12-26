#include <webp/demux.h>
#include <cstring>
#include <image/webp_common.hpp>
#include <openmedia/format_api.hpp>
#include <openmedia/packet.hpp>
#include <openmedia/track.hpp>
#include <util/demuxer_base.hpp>
#include <util/io_util.hpp>

namespace openmedia {

class WEBPDemuxer final : public BaseDemuxer {
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  int frame_count_ = 1;
  int64_t duration_ms_ = 0;
  bool is_animated_ = false;

  std::vector<uint8_t> file_buf_;
  WebPData webp_data_ = {};
  WebPDemuxer* demuxer_ = nullptr;

  std::unique_ptr<WebPAnimDecoder, decltype(&WebPAnimDecoderDelete)> animation_ {nullptr, WebPAnimDecoderDelete};
  std::vector<int64_t> times_ {0};
  int next_frame_n_ = 1;

public:
  ~WEBPDemuxer() override {
    animation_.reset();
    if (demuxer_) {
      WebPDemuxDelete(demuxer_);
      demuxer_ = nullptr;
    }
  }

  auto open(std::unique_ptr<InputStream> input) -> OMError override {
    input_ = std::move(input);
    if (!input_ || !input_->isValid()) {
      return OM_IO_INVALID_STREAM;
    }

    uint8_t header[12];
    if (input_->read(header) < 12) {
      return OM_IO_NOT_ENOUGH_DATA;
    }
    if (memcmp(header, "RIFF", 4) != 0 || memcmp(header + 8, "WEBP", 4) != 0) {
      return OM_FORMAT_PARSE_FAILED;
    }

    input_->seek(0, Whence::BEG);
    const int64_t file_size = input_->size();
    if (file_size <= 0) {
      return OM_IO_NOT_ENOUGH_DATA;
    }
    file_buf_.resize(static_cast<size_t>(file_size));
    const size_t bytes_read = input_->read(file_buf_);
    file_buf_.resize(bytes_read);

    webp_data_.bytes = file_buf_.data();
    webp_data_.size = file_buf_.size();

    demuxer_ = WebPDemux(&webp_data_);
    if (!demuxer_) {
      return OM_FORMAT_PARSE_FAILED;
    }

    width_ = WebPDemuxGetI(demuxer_, WEBP_FF_CANVAS_WIDTH);
    height_ = WebPDemuxGetI(demuxer_, WEBP_FF_CANVAS_HEIGHT);
    frame_count_ = static_cast<int>(WebPDemuxGetI(demuxer_, WEBP_FF_FRAME_COUNT));
    const uint32_t flags = WebPDemuxGetI(demuxer_, WEBP_FF_FORMAT_FLAGS);
    is_animated_ = (flags & ANIMATION_FLAG) != 0;

    if (width_ == 0 || height_ == 0 || frame_count_ == 0) {
      return OM_FORMAT_PARSE_FAILED;
    }

    if (is_animated_) {
      if (size_t(width_) * height_ > 4096 * 2160) return OM_FORMAT_PARSE_FAILED;
      animation_.reset(WebPAnimDecoderNew(&webp_data_, nullptr));
      if (!animation_) return OM_FORMAT_PARSE_FAILED;
      for (int i = 1; i <= frame_count_; ++i) {
        WebPIterator it {};
        if (!WebPDemuxGetFrame(demuxer_, i, &it)) return OM_FORMAT_PARSE_FAILED;
        times_.push_back(times_.back() + (it.duration > 0 ? it.duration : 100));
        WebPDemuxReleaseIterator(&it);
      }
      duration_ms_ = times_.back();
    }

    Track track;
    track.index = 0;
    track.format.type = is_animated_ ? OM_MEDIA_VIDEO : OM_MEDIA_IMAGE;
    track.format.codec_id = is_animated_ ? OM_CODEC_RAW_VIDEO : OM_CODEC_WEBP;
    if (is_animated_) track.format.video.format = OM_FORMAT_R8G8B8A8;
    track.time_base = {1, 1000}; // milliseconds
    track.duration = duration_ms_ > 0 ? duration_ms_ : frame_count_;
    track.format.video.width = width_;
    track.format.video.height = height_;

    tracks_.push_back(track);

    // Position iterator at first frame
    next_frame_n_ = 1;

    return OM_SUCCESS;
  }

  auto readPacket() -> Result<Packet, OMError> override {
    if (next_frame_n_ > frame_count_) {
      return Err(OM_FORMAT_END_OF_FILE);
    }

    Packet pkt;
    pkt.stream_index = 0;
    pkt.is_keyframe = true;
    pkt.pts = pkt.dts = times_[next_frame_n_ - 1];
    if (animation_) {
      uint8_t* rgba = nullptr;
      int end_ms = 0;
      if (!WebPAnimDecoderGetNext(animation_.get(), &rgba, &end_ms)) return Err(OM_FORMAT_PARSE_FAILED);
      pkt.duration = times_[next_frame_n_] - pkt.pts;
      const auto size = size_t(width_) * height_ * 4;
      pkt.allocate(size);
      std::memcpy(pkt.bytes.data(), rgba, size);
    } else {
      pkt.allocate(file_buf_.size());
      std::memcpy(pkt.bytes.data(), file_buf_.data(), file_buf_.size());
    }
    ++next_frame_n_;
    return Ok(std::move(pkt));
  }

  auto seek(int32_t stream, int64_t timestamp, SeekMode mode) -> OMError override {
    next_frame_n_ = 1;
    if (!animation_) return OM_SUCCESS;
    WebPAnimDecoderReset(animation_.get());
    const auto target = stream < 0 ? timestamp / 1000 : timestamp;
    while (next_frame_n_ < frame_count_ && times_[next_frame_n_ - 1] < target &&
           (times_[next_frame_n_] <= target || mode == SeekMode::NEXT_SYNC)) {
      uint8_t* rgba = nullptr;
      int end_ms = 0;
      if (!WebPAnimDecoderGetNext(animation_.get(), &rgba, &end_ms)) return OM_FORMAT_PARSE_FAILED;
      ++next_frame_n_;
    }
    return OM_SUCCESS;
  }
};

const FormatDescriptor FORMAT_WEBP = {
    .container_id = OM_CONTAINER_WEBP,
    .name = "webp",
    .long_name = "WebP",
    .demuxer_factory = [] { return std::make_unique<WEBPDemuxer>(); },
    .muxer_factory = [] { return createWEBPMuxer(); },
    .extensions = "webp",
};

} // namespace openmedia