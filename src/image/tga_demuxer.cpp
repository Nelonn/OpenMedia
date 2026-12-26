#include <image/tga_common.hpp>
#include <openmedia/format_api.hpp>
#include <openmedia/metadata_keys.hpp>
#include <openmedia/packet.hpp>
#include <openmedia/track.hpp>
#include <util/demuxer_base.hpp>
#include <util/still_image_muxer.hpp>

namespace openmedia {

// TGA has no signature: FormatDetector takes it by extension (detect(data, path)); this demuxer
// checks the header is one the decoder reads.
class TGADemuxer final : public BaseDemuxer {
  bool packet_read_ = false;

public:
  auto open(std::unique_ptr<InputStream> input) -> OMError override {
    input_ = std::move(input);
    if (!input_ || !input_->isValid()) return OM_IO_INVALID_STREAM;

    uint8_t bytes[18];
    if (input_->read(bytes) < 18) return OM_IO_NOT_ENOUGH_DATA;
    tga::Header h;
    if (!tga::parseHeader(bytes, h)) return OM_FORMAT_PARSE_FAILED;

    Track track;
    track.index = 0;
    track.format.type = OM_MEDIA_IMAGE;
    track.format.codec_id = OM_CODEC_TGA;
    track.time_base = {1, 1};
    track.duration = 1;
    track.nb_frames = 1;
    track.format.video.width = h.width;
    track.format.video.height = h.height;
    track.format.video.format = OM_FORMAT_R8G8B8A8;
    track.format.video.color_space = OM_COLOR_SPACE_RGB;
    track.format.video.color_range = OM_COLOR_RANGE_FULL;
    track.metadata.setInt32(IMAGE_CHANNELS, tga::channelsOf(h));
    track.metadata.setInt32(IMAGE_BIT_DEPTH, h.type() == 2 && h.depth <= 16 ? 5 : 8);
    track.metadata.setString(IMAGE_COMPRESSION, std::string_view(h.rle() ? "rle" : "none"));
    tracks_.push_back(track);
    return OM_SUCCESS;
  }

  auto readPacket() -> Result<Packet, OMError> override {
    if (packet_read_) return Err(OM_FORMAT_END_OF_FILE);
    packet_read_ = true;

    Packet pkt;
    const auto size = static_cast<size_t>(input_->size());
    pkt.allocate(size);
    pkt.stream_index = 0;
    pkt.pos = 0;
    pkt.pts = 0;
    pkt.dts = 0;
    pkt.is_keyframe = true;

    input_->seek(0, Whence::BEG);
    const size_t bytes_read = input_->read(pkt.bytes);
    pkt.bytes = pkt.bytes.subspan(0, bytes_read);
    return Ok(std::move(pkt));
  }

  auto seek(int32_t, int64_t, SeekMode) -> OMError override {
    packet_read_ = false;
    return OM_SUCCESS; // single image
  }
};

const FormatDescriptor FORMAT_TGA = {
    .container_id = OM_CONTAINER_TGA,
    .name = "tga",
    .long_name = "TGA (Truevision TARGA)",
    .demuxer_factory = [] { return std::make_unique<TGADemuxer>(); },
    .muxer_factory = [] { return std::make_unique<StillImageMuxer>(OM_CODEC_TGA); },
    .extensions = "tga,targa",
};

} // namespace openmedia
