#pragma once

#if defined(__ANDROID__)
#include <openmedia/video.hpp>

#include <cstdint>
#include <memory>
#include <utility>

struct AHardwareBuffer;

namespace openmedia {

// DecoderOptions::hardware_output with an HWDevice of type MEDIACODEC returns
// these instead of HostPicture. getPicture() is an AHardwareBuffer* in a layout
// of the codec's own, to be sampled through the GPU; CPU planes are empty. The
// decoder has finished writing it.
//
// The buffer is at least as large as the picture: the picture is
// Picture::width x Picture::height from (crop_left, crop_top).
//
// The buffer goes back to the codec with the last reference to this object, so
// it has to be kept until the GPU has read it, and no longer: there are only a
// few, and with all of them held nothing more is decoded. Such a decoder is
// driven through sendPacket/receiveFrame: a packet it has no room for is
// refused with OM_CODEC_NEED_MORE_DATA until frames have been received.
class OPENMEDIA_ABI MediaCodecPicture final : public HardwarePicture {
  std::shared_ptr<void> lease_;

public:
  uint32_t crop_left = 0;
  uint32_t crop_top = 0;

  MediaCodecPicture(AHardwareBuffer* buffer, std::shared_ptr<void> lease)
      : HardwarePicture(HWDeviceType::MEDIACODEC, buffer), lease_(std::move(lease)) {}
  MediaCodecPicture(const MediaCodecPicture&) = delete;
  auto operator=(const MediaCodecPicture&) -> MediaCodecPicture& = delete;

  auto getHardwareBuffer() const noexcept -> AHardwareBuffer* { return static_cast<AHardwareBuffer*>(picture_); }
};

} // namespace openmedia
#endif
