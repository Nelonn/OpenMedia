#include <image/pnm_common.hpp>
#include <util/still_image_muxer.hpp>

namespace openmedia {

const FormatDescriptor FORMAT_PFM = {
    .container_id = OM_CONTAINER_PFM,
    .name = "pfm",
    .long_name = "Portable Float Map",
    .demuxer_factory = [] { return std::make_unique<pnm::FileDemuxer>(true); },
    .muxer_factory = [] { return std::make_unique<StillImageMuxer>(OM_CODEC_PFM); },
    .extensions = "pfm",
};

} // namespace openmedia
