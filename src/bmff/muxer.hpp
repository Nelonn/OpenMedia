#pragma once

#include <openmedia/format_api.hpp>

#include <memory>

namespace openmedia {

// The ISO BMFF muxer, writing `brand` ("mp4", "mov", "m4a", "3gp", "cmaf") unless the options
// name another; empty picks one from the tracks.
auto createBMFFMuxer(std::string_view default_brand = {}) -> std::unique_ptr<Muxer>;

} // namespace openmedia
