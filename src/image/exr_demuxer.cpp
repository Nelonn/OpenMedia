#include <cstring>
#include <image/exr_common.hpp>
#include <openmedia/format_api.hpp>
#include <openmedia/metadata_keys.hpp>
#include <openmedia/packet.hpp>
#include <openmedia/track.hpp>
#include <util/demuxer_base.hpp>
#include <util/io_util.hpp>
#include <util/still_image_muxer.hpp>
#include <vector>

namespace openmedia {

// The file is one image: one track, one packet holding the whole file (the decoder reads the
// header again; it is small).
class EXRDemuxer final : public BaseDemuxer {
  std::vector<uint8_t> raw_;
  bool packet_read_ = false;

public:
  auto open(std::unique_ptr<InputStream> input) -> OMError override {
    input_ = std::move(input);
    if (!input_ || !input_->isValid()) {
      return OM_IO_INVALID_STREAM;
    }
    raw_ = readAll(*input_);
    if (raw_.size() < 8) {
      return OM_IO_NOT_ENOUGH_DATA;
    }

    exr::Header h;
    std::string error;
    if (!exr::parseHeader(raw_, h, error)) {
      log(OM_CATEGORY_DEMUXER, OM_LEVEL_WARNING, "OpenEXR: {}", error);
      return OM_FORMAT_PARSE_FAILED;
    }

    bool any_float = false, any_half = false, color = false, alpha = false;
    for (const auto& c : h.channels) {
      any_float |= c.type == exr::FLOAT;
      any_half |= c.type == exr::HALF;
      color |= c.target >= 0 && c.target < 3;
      alpha |= c.target == 3;
    }

    Track track;
    track.index = 0;
    track.format.type = OM_MEDIA_IMAGE;
    track.format.codec_id = OM_CODEC_EXR;
    track.time_base = {1, 1};
    track.duration = 1;
    track.format.video.width = static_cast<uint32_t>(h.width());
    track.format.video.height = static_cast<uint32_t>(h.height());
    track.format.video.format = any_float || !any_half ? OM_FORMAT_RGBA_F32 : OM_FORMAT_RGBA_F16;
    // Scene-linear by the format's definition.
    track.format.video.transfer_char = OM_TRANSFER_LINEAR;
    track.format.video.color_space = OM_COLOR_SPACE_RGB;
    track.format.video.color_range = OM_COLOR_RANGE_FULL;
    track.format.video.color_primaries = OM_PRIMARIES_BT709;

    Dictionary& m = track.metadata;
    m.setInt32(IMAGE_BIT_DEPTH, any_float || !any_half ? 32 : 16);
    m.setInt32(IMAGE_CHANNELS, (color ? 3 : 1) + (alpha ? 1 : 0));
    m.setBool(IMAGE_FLOAT, any_float || any_half);
    m.setString(IMAGE_COMPRESSION, std::string_view(exr::compressionName(h.compression)));
    if (h.have_chromaticities) m.setString(EXR_CHROMATICITIES, exr::chromaticitiesText(h.chromaticities));
    for (const auto& [name, text] : h.strings) {
      if (name == "comments") m.setString(DESCRIPTION, std::string_view(text));
      else if (name == "software") m.setString(ENCODER, std::string_view(text));
      else m.setString(exr::internKey("exr." + name), std::string_view(text));
    }
    m.setString(Key("exr.lineOrder"), std::string_view(h.line_order == 0 ? "increasing" : h.line_order == 1 ? "decreasing" : "random"));
    if (h.tiled) m.setString(Key("exr.tiles"), std::to_string(h.tile_width) + "x" + std::to_string(h.tile_height));
    if (h.data_window[0] != 0 || h.data_window[1] != 0) {
      m.setString(Key("exr.dataWindowOrigin"), std::to_string(h.data_window[0]) + "," + std::to_string(h.data_window[1]));
    }
    tracks_.push_back(std::move(track));
    return OM_SUCCESS;
  }

  auto readPacket() -> Result<Packet, OMError> override {
    if (packet_read_) {
      return Err(OM_FORMAT_END_OF_FILE);
    }
    packet_read_ = true;

    Packet pkt;
    pkt.allocate(raw_.size());
    memcpy(pkt.bytes.data(), raw_.data(), raw_.size());
    pkt.bytes = pkt.bytes.subspan(0, raw_.size());
    pkt.stream_index = 0;
    pkt.pos = 0;
    pkt.pts = 0;
    pkt.dts = 0;
    pkt.is_keyframe = true;
    return Ok(std::move(pkt));
  }

  auto seek(int32_t /*stream_idx*/, int64_t timestamp, SeekMode /*mode*/) -> OMError override {
    if (timestamp <= 0) {
      packet_read_ = false;
    }
    return OM_SUCCESS;
  }
};

// The encoder's packet is the finished file.
auto createEXRMuxer() -> std::unique_ptr<Muxer> {
  class EXRMuxer final : public StillImageMuxer {
  public:
    EXRMuxer()
        : StillImageMuxer(OM_CODEC_EXR) {}
    ~EXRMuxer() override { StillImageMuxer::close(); }
  };
  return std::make_unique<EXRMuxer>();
}

const FormatDescriptor FORMAT_EXR = {
    .container_id = OM_CONTAINER_EXR,
    .name = "exr",
    .long_name = "OpenEXR",
    .demuxer_factory = [] { return std::make_unique<EXRDemuxer>(); },
    .muxer_factory = [] { return createEXRMuxer(); },
    .extensions = "exr",
};

} // namespace openmedia
