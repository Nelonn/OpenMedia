#include <image/dpx_common.hpp>
#include <openmedia/metadata_keys.hpp>
#include <util/still_image_muxer.hpp>

namespace openmedia {

namespace {

auto describeDpx(std::span<const uint8_t> data, Track& track) -> bool {
  film::dpx::Info info;
  if (!film::dpx::parse(data, info)) return false;
  track.format.codec_id = OM_CODEC_DPX;
  track.format.video.width = info.width;
  track.format.video.height = info.height;
  track.format.video.color_range = OM_COLOR_RANGE_FULL;
  if (info.frame_rate > 0.0f) {
    // Rates like 23.976 as a thousandth-based fraction.
    track.format.video.framerate = {static_cast<int32_t>(info.frame_rate * 1000.0f + 0.5f), 1000};
  }
  Dictionary& m = track.metadata;
  m.setInt32(IMAGE_BIT_DEPTH, info.bits);
  m.setInt32(IMAGE_CHANNELS, info.channels);
  m.setBool(IMAGE_FLOAT, info.bits == 32);
  m.setBool(IMAGE_BIG_ENDIAN, info.big);
  m.setString(IMAGE_COMPRESSION, std::string_view("none"));
  m.setInt32(DPX_TRANSFER, info.transfer);
  m.setInt32(DPX_COLORIMETRIC, info.colorimetric);
  m.setInt32(DPX_PACKING, info.packing_code);
  if (!info.project.empty()) m.setString(DPX_PROJECT, std::string_view(info.project));
  if (!info.copyright.empty()) m.setString("dpx.copyright", std::string_view(info.copyright));
  if (!info.creator.empty()) m.setString(ENCODER, std::string_view(info.creator));
  if (!info.timecode.empty()) m.setString(TIMECODE, std::string_view(info.timecode));
  if (info.frame_rate > 0.0f) m.setFloat(DPX_FRAME_RATE, info.frame_rate);
  return true;
}

class DPXMuxer final : public StillImageMuxer {
public:
  DPXMuxer()
      : StillImageMuxer(OM_CODEC_DPX) {}
  ~DPXMuxer() override { StillImageMuxer::close(); }
};

} // namespace

const FormatDescriptor FORMAT_DPX = {
    .container_id = OM_CONTAINER_DPX,
    .name = "dpx",
    .long_name = "SMPTE 268M DPX (Digital Picture Exchange)",
    .demuxer_factory = [] { return std::make_unique<film::StillFileDemuxer>(describeDpx); },
    .muxer_factory = [] { return std::make_unique<DPXMuxer>(); },
    .extensions = "dpx",
};

} // namespace openmedia
