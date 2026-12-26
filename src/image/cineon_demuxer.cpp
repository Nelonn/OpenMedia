#include <image/dpx_common.hpp>
#include <openmedia/metadata_keys.hpp>
#include <util/still_image_muxer.hpp>

namespace openmedia {

namespace {

auto describeCineon(std::span<const uint8_t> data, Track& track) -> bool {
  film::cineon::Info info;
  if (!film::cineon::parse(data, info)) return false;
  track.format.codec_id = OM_CODEC_CINEON;
  track.format.video.width = info.width;
  track.format.video.height = info.height;
  track.format.video.color_range = OM_COLOR_RANGE_FULL;
  Dictionary& m = track.metadata;
  m.setInt32(IMAGE_BIT_DEPTH, info.bits);
  m.setInt32(IMAGE_CHANNELS, info.channels);
  m.setBool(IMAGE_FLOAT, false);
  m.setBool(IMAGE_BIG_ENDIAN, info.big);
  m.setString(IMAGE_COMPRESSION, std::string_view("none"));
  m.setInt32("cineon.packing", info.packing_code);
  if (!info.input_device.empty()) m.setString(ENCODER, std::string_view(info.input_device));
  return true;
}

class CineonMuxer final : public StillImageMuxer {
public:
  CineonMuxer()
      : StillImageMuxer(OM_CODEC_CINEON) {}
  ~CineonMuxer() override { StillImageMuxer::close(); }
};

} // namespace

const FormatDescriptor FORMAT_CINEON = {
    .container_id = OM_CONTAINER_CINEON,
    .name = "cineon",
    .long_name = "Kodak Cineon",
    .demuxer_factory = [] { return std::make_unique<film::StillFileDemuxer>(describeCineon); },
    .muxer_factory = [] { return std::make_unique<CineonMuxer>(); },
    .extensions = "cin,cineon",
};

} // namespace openmedia
