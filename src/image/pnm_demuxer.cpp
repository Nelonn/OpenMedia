#include <image/pnm_common.hpp>
#include <util/still_image_muxer.hpp>

namespace openmedia {

const FormatDescriptor FORMAT_PNM = {
    .container_id = OM_CONTAINER_PNM,
    .name = "pnm",
    .long_name = "Netpbm PGM / PPM",
    .demuxer_factory = [] { return std::make_unique<pnm::FileDemuxer>(false); },
    .muxer_factory = [] { return std::make_unique<StillImageMuxer>(OM_CODEC_PNM); },
    .extensions = "ppm,pgm,pnm",
};

} // namespace openmedia
