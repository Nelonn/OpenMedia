#pragma once

#include <memory>
#include <openmedia/codec_api.hpp>

namespace openmedia {

auto createBMPEncoder() -> std::unique_ptr<Encoder>;

} // namespace openmedia
