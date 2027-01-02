#pragma once

#include <openmedia/byte.h>
#include <openmedia/macro.h>
#include <cstdint>
#include <memory>
#include <openmedia/buffer.hpp>
#include <utility>
#include <variant>
#include <vector>

OM_ENUM(OMPixelFormat, uint32_t) {
    OM_FORMAT_UNKNOWN = 0,
    OM_FORMAT_R8G8B8A8 = OM_MAGIC('RGBA'),
    OM_FORMAT_B8G8R8A8 = OM_MAGIC('BGRA'),
    OM_FORMAT_YUV420P = OM_MAGIC('I420'),
    OM_FORMAT_YUV422P = OM_MAGIC('I422'),
    OM_FORMAT_YUV444P = OM_MAGIC('I444'),
    OM_FORMAT_YUV410P = OM_MAGIC('YUV9'),
    OM_FORMAT_YUV411P = OM_MAGIC('Y41B'),
    OM_FORMAT_YUVJ420P = OM_MAGIC('J420'),
    OM_FORMAT_YUVJ422P = OM_MAGIC('J422'),
    OM_FORMAT_YUVJ444P = OM_MAGIC('J444'),
    OM_FORMAT_NV12 = OM_MAGIC('NV12'),
    OM_FORMAT_NV21 = OM_MAGIC('NV21'),
    OM_FORMAT_NV16 = OM_MAGIC('NV16'),
    OM_FORMAT_NV24 = OM_MAGIC('NV24'),
    OM_FORMAT_GRAY8 = OM_MAGIC('Y800'),
    OM_FORMAT_GRAY16 = OM_MAGIC('Y16 '),
    OM_FORMAT_P010 = OM_MAGIC('P010'),
    OM_FORMAT_P012 = OM_MAGIC('P012'),
    OM_FORMAT_P016 = OM_MAGIC('P016'),
    // Semi-planar 4:2:2, 16-bit samples with the valid bits in the MSBs (P010's 4:2:2 sibling).
    OM_FORMAT_P216 = OM_MAGIC('P216'),
    OM_FORMAT_YUV420P10 = OM_MAGIC('I010'),
    OM_FORMAT_YUV420P12 = OM_MAGIC('I012'),
    OM_FORMAT_YUV420P16 = OM_MAGIC('I016'),
    OM_FORMAT_YUV422P10 = OM_MAGIC('I210'),
    OM_FORMAT_YUV422P12 = OM_MAGIC('I212'),
    OM_FORMAT_YUV422P16 = OM_MAGIC('I216'),
    OM_FORMAT_YUV444P10 = OM_MAGIC('I410'),
    OM_FORMAT_YUV444P12 = OM_MAGIC('I412'),
    OM_FORMAT_YUV444P16 = OM_MAGIC('I416'),
    // Planar 4:4:4 with a fourth, full-size alpha plane (ProRes 4444): Y, U, V, A, each sample
    // in a 16-bit little-endian word.
    OM_FORMAT_YUVA444P10 = OM_MAGIC('A410'),
    OM_FORMAT_YUVA444P12 = OM_MAGIC('A412'),
    OM_FORMAT_YUVA444P16 = OM_MAGIC('A416'),
    // Packed 4:4:4, one sample per pixel, as Direct3D decodes into them:
    // AYUV bytes V,U,Y,A; Y410 one 32-bit word, U in bits 0-9, Y 10-19, V 20-29;
    // Y416 16-bit U,Y,V,A with the valid bits in the MSBs.
    OM_FORMAT_AYUV = OM_MAGIC('AYUV'),
    OM_FORMAT_Y410 = OM_MAGIC('Y410'),
    OM_FORMAT_Y416 = OM_MAGIC('Y416'),
    // Packed 4:2:2, two pixels per Y0 U Y1 V group: 8-bit (YUY2), or 16-bit
    // samples with the valid bits in the MSBs (Y210 for 10 bits, Y216).
    OM_FORMAT_YUY2 = OM_MAGIC('YUY2'),
    OM_FORMAT_Y210 = OM_MAGIC('Y210'),
    OM_FORMAT_Y216 = OM_MAGIC('Y216'),
    OM_FORMAT_RGB32 = OM_MAGIC('BGR '),
    // Packed R, G, B, A, 16-bit unsigned samples in host order (0..65535 is 0..1), straight alpha.
    OM_FORMAT_RGBA64 = OM_MAGIC('RG64'),
    // Packed R, G, B, A in IEEE floats, straight alpha, values as the file holds them (scene-linear
    // EXR, PFM and float TIFF go above 1 and below 0): half floats (8 bytes a pixel) and 32-bit
    // floats (16 bytes a pixel), host order.
    OM_FORMAT_RGBA_F16 = OM_MAGIC('RGAh'),
    OM_FORMAT_RGBA_F32 = OM_MAGIC('RGAf'),
    OM_FORMAT_PAL8 = OM_MAGIC('PAL8'),
};

OM_ENUM(OMColorSpace, uint8_t) {
    OM_COLOR_SPACE_UNKNOWN = 0,
    OM_COLOR_SPACE_BT601 = 1,
    OM_COLOR_SPACE_BT709 = 2,
    OM_COLOR_SPACE_BT2020 = 3,
    OM_COLOR_SPACE_BT2020_CL = 4,
    OM_COLOR_SPACE_SMPTE240M = 5,
    OM_COLOR_SPACE_FCC = 6,
    OM_COLOR_SPACE_GB2312 = 7,
    OM_COLOR_SPACE_YCGCO = 8,
    OM_COLOR_SPACE_SMPTE428 = 9,
    OM_COLOR_SPACE_CHROMA_DERIVED_NCL = 10,
    OM_COLOR_SPACE_CHROMA_DERIVED_CL = 11,
    OM_COLOR_SPACE_ICTCP = 12,
    OM_COLOR_SPACE_RGB = 13,
};

OM_ENUM(OMColorRange, uint8_t) {
    OM_COLOR_RANGE_UNSPECIFIED = 0,
    OM_COLOR_RANGE_MPEG = 1,
    OM_COLOR_RANGE_LIMITED = OM_COLOR_RANGE_MPEG,
    OM_COLOR_RANGE_JPEG = 2,
    OM_COLOR_RANGE_FULL = OM_COLOR_RANGE_JPEG,
};

// Interlacing, named the way the container reports it: the first letter is the
// field that comes first in coding order, the second the one displayed first.
OM_ENUM(OMFieldOrder, uint8_t) {
    OM_FIELD_UNKNOWN = 0,
    OM_FIELD_PROGRESSIVE = 1,
    OM_FIELD_TT = 2, // top coded first, top displayed first
    OM_FIELD_BB = 3, // bottom coded first, bottom displayed first
    OM_FIELD_TB = 4, // top coded first, bottom displayed first
    OM_FIELD_BT = 5, // bottom coded first, top displayed first
};

OM_ENUM(OMTransferCharacteristic, uint8_t) {
    OM_TRANSFER_UNKNOWN = 0,
    OM_TRANSFER_BT709 = 1,
    OM_TRANSFER_GAMMA22 = 2, // Gamma 2.2
    OM_TRANSFER_BT470M = OM_TRANSFER_GAMMA22,
    OM_TRANSFER_GAMMA28 = 3, // Gamma 2.8
    OM_TRANSFER_BT470BG = OM_TRANSFER_GAMMA28,
    OM_TRANSFER_BT601 = 4,
    OM_TRANSFER_SMPTE240M = 5,
    OM_TRANSFER_LINEAR = 6,
    OM_TRANSFER_LOG = 7,
    OM_TRANSFER_LOG_SQRT = 8,
    OM_TRANSFER_IEC61966_2_4 = 9, // xvYCC
    OM_TRANSFER_BT1361_ECG = 10,
    OM_TRANSFER_IEC61966_2_1 = 11, // sRGB / sYCC
    OM_TRANSFER_SRGB = OM_TRANSFER_IEC61966_2_1,
    OM_TRANSFER_BT2020_10 = 12,
    OM_TRANSFER_BT2020_12 = 13,
    OM_TRANSFER_SMPTE2084 = 14, // PQ / HDR10
    OM_TRANSFER_PQ = OM_TRANSFER_SMPTE2084,
    OM_TRANSFER_SMPTE428 = 15,     // DCI Cinema
    OM_TRANSFER_ARIB_STD_B67 = 16, // HLG
    OM_TRANSFER_HLG = OM_TRANSFER_ARIB_STD_B67,
};

OM_ENUM(OMColorPrimaries, uint8_t) {
    OM_PRIMARIES_UNKNOWN = 0,
    OM_PRIMARIES_BT709 = 1,
    OM_PRIMARIES_BT470M = 4,
    OM_PRIMARIES_BT470BG = 5,
    OM_PRIMARIES_BT601 = 6,
    OM_PRIMARIES_SMPTE240M = 7,
    OM_PRIMARIES_FILM = 8,
    OM_PRIMARIES_BT2020 = 9,
    OM_PRIMARIES_SMPTE428 = 10,
    OM_PRIMARIES_SMPTE431 = 11,
    OM_PRIMARIES_SMPTE432 = 12,
    OM_PRIMARIES_EBU3213 = 22,
};

struct OPENMEDIA_ABI OMMasteringDisplayMetadata {
  uint16_t display_primaries[3][2];         // 0.00002 units
  uint16_t white_point[2];                  // 0.00002 units
  uint32_t max_display_mastering_luminance; // 0.0001 units
  uint32_t min_display_mastering_luminance; // 0.0001 units
  bool has_value = false;
};

struct OPENMEDIA_ABI OMContentLightLevel {
  uint16_t max_content_light_level;
  uint16_t max_pic_average_light_level;
  bool has_value = false;
};

// How one component of a Dolby Vision base layer is reshaped: the range of the signal is cut at the
// pivots, and each piece has a polynomial of the component itself or a regression over all three.
struct OPENMEDIA_ABI OMDolbyVisionCurve {
  struct Piece {
    float polynomial[3] = {};   // x^0, x^1, x^2
    uint8_t mmr_order = 0;      // 1..3, or 0 where the polynomial is what applies
    float mmr_constant = 0.0f;
    float mmr[3][7] = {};       // per order: x, y, z, xy, xz, yz, xyz, each to that power
  };

  uint8_t num_pivots = 0;       // 2..9
  float pivots[9] = {};         // ascending; 0..1 over the code values of the base layer
  Piece pieces[8] = {};         // num_pivots - 1 of them
};

// The dynamic metadata of a Dolby Vision picture. The sample, 0..1 over all the code values, goes
// through the curves, then ycc_to_rgb * (sample - ycc_offset), the PQ EOTF and rgb_to_lms, which
// gives linear BT.2020 LMS without crosstalk. Light levels are 12-bit PQ codes.
struct OPENMEDIA_ABI OMDolbyVisionMetadata {
  OMDolbyVisionCurve curves[3];
  float ycc_to_rgb[3][3] = {};
  float ycc_offset[3] = {};
  float rgb_to_lms[3][3] = {};
  uint16_t source_min_pq = 0; // of the mastering display
  uint16_t source_max_pq = 0;
  bool has_light = false;     // whether the levels of this very picture follow
  uint16_t min_pq = 0;
  uint16_t max_pq = 0;
  uint16_t avg_pq = 0;
};

// How the colour of a coded picture is sampled against its luma.
enum OMChromaFormat : uint8_t {
  OM_CHROMA_UNKNOWN = 0,
  OM_CHROMA_400, // no colour
  OM_CHROMA_420,
  OM_CHROMA_422,
  OM_CHROMA_444,
};

// In stored pixels. All zero means "nothing signalled" and "show the whole picture" alike.
struct OPENMEDIA_ABI OMCrop {
  uint32_t left;
  uint32_t top;
  uint32_t right;
  uint32_t bottom;

  constexpr auto empty() const noexcept -> bool {
    return (left | top | right | bottom) == 0;
  }
};

namespace openmedia {

inline auto getBytesPerPixel(OMPixelFormat fmt, uint8_t plane_idx) noexcept -> uint32_t {
  switch (fmt) {
    case OM_FORMAT_GRAY8:
    case OM_FORMAT_YUV420P:
    case OM_FORMAT_YUV422P:
    case OM_FORMAT_YUV444P:
    case OM_FORMAT_YUVJ420P:
    case OM_FORMAT_YUVJ422P:
    case OM_FORMAT_YUVJ444P:
    case OM_FORMAT_NV12:
    case OM_FORMAT_NV21:
    case OM_FORMAT_NV16:
    case OM_FORMAT_NV24:
    case OM_FORMAT_YUV410P:
    case OM_FORMAT_YUV411P:
      return 1;
    case OM_FORMAT_GRAY16:
      return 2;
    case OM_FORMAT_P010:
    case OM_FORMAT_P012:
    case OM_FORMAT_P016:
    case OM_FORMAT_P216:
    case OM_FORMAT_YUY2:
    case OM_FORMAT_YUV420P10:
    case OM_FORMAT_YUV420P12:
    case OM_FORMAT_YUV420P16:
    case OM_FORMAT_YUV422P10:
    case OM_FORMAT_YUV422P12:
    case OM_FORMAT_YUV422P16:
    case OM_FORMAT_YUV444P10:
    case OM_FORMAT_YUV444P12:
    case OM_FORMAT_YUV444P16:
    case OM_FORMAT_YUVA444P10:
    case OM_FORMAT_YUVA444P12:
    case OM_FORMAT_YUVA444P16:
      return 2;
    case OM_FORMAT_R8G8B8A8:
    case OM_FORMAT_B8G8R8A8:
    case OM_FORMAT_RGB32:
    case OM_FORMAT_AYUV:
    case OM_FORMAT_Y410:
    case OM_FORMAT_Y210:
    case OM_FORMAT_Y216:
      return 4;
    case OM_FORMAT_RGBA64:
    case OM_FORMAT_RGBA_F16:
    case OM_FORMAT_Y416:
      return 8;
    case OM_FORMAT_RGBA_F32:
      return 16;
    case OM_FORMAT_PAL8:
      return plane_idx == 0 ? 1 : 4;
    default:
      return 1;
  }
}

inline auto getNumPlanes(OMPixelFormat fmt) noexcept -> uint32_t {
  switch (fmt) {
    // Packed RGB / grayscale
    case OM_FORMAT_R8G8B8A8:
    case OM_FORMAT_B8G8R8A8:
    case OM_FORMAT_RGB32:
    case OM_FORMAT_RGBA64:
    case OM_FORMAT_RGBA_F16:
    case OM_FORMAT_RGBA_F32:
    case OM_FORMAT_GRAY8:
    case OM_FORMAT_GRAY16:
    case OM_FORMAT_AYUV:
    case OM_FORMAT_Y410:
    case OM_FORMAT_Y416:
    case OM_FORMAT_YUY2:
    case OM_FORMAT_Y210:
    case OM_FORMAT_Y216:
      return 1;

      // Palette (index + palette)
    case OM_FORMAT_PAL8:
      return 2;

      // Semi-planar (Y + interleaved UV)
    case OM_FORMAT_NV12:
    case OM_FORMAT_NV21:
    case OM_FORMAT_NV16:
    case OM_FORMAT_NV24:
    case OM_FORMAT_P010:
    case OM_FORMAT_P012:
    case OM_FORMAT_P016:
    case OM_FORMAT_P216:
      return 2;

      // Planar (Y, U, V separate)
    case OM_FORMAT_YUV420P:
    case OM_FORMAT_YUVJ420P:
    case OM_FORMAT_YUV422P:
    case OM_FORMAT_YUVJ422P:
    case OM_FORMAT_YUV444P:
    case OM_FORMAT_YUVJ444P:
    case OM_FORMAT_YUV410P:
    case OM_FORMAT_YUV411P:
    case OM_FORMAT_YUV420P10:
    case OM_FORMAT_YUV420P12:
    case OM_FORMAT_YUV420P16:
    case OM_FORMAT_YUV422P10:
    case OM_FORMAT_YUV422P12:
    case OM_FORMAT_YUV422P16:
    case OM_FORMAT_YUV444P10:
    case OM_FORMAT_YUV444P12:
    case OM_FORMAT_YUV444P16:
      return 3;

      // Planar with alpha (Y, U, V, A)
    case OM_FORMAT_YUVA444P10:
    case OM_FORMAT_YUVA444P12:
    case OM_FORMAT_YUVA444P16:
      return 4;

    default:
      return 1;
  }
}

inline auto getPlaneDimensions(OMPixelFormat format, uint32_t plane_idx, uint32_t width, uint32_t height) noexcept -> std::pair<uint32_t, uint32_t> {
  if (plane_idx >= getNumPlanes(format))
    return {0, 0};

  switch (format) {
    // 4:2:0 planar + variants
    case OM_FORMAT_YUV420P:
    case OM_FORMAT_YUVJ420P:
    case OM_FORMAT_YUV420P10:
    case OM_FORMAT_YUV420P12:
    case OM_FORMAT_YUV420P16:
      if (plane_idx == 0)
        return {width, height};
      else
        return {(width + 1) / 2, (height + 1) / 2};

      // 4:2:0 semi-planar
    case OM_FORMAT_NV12:
    case OM_FORMAT_NV21:
    case OM_FORMAT_P010:
    case OM_FORMAT_P012:
    case OM_FORMAT_P016:
      if (plane_idx == 0)
        return {width, height};
      else
        return {width, (height + 1) / 2};

      // 4:2:2 planar + variants
    case OM_FORMAT_YUV422P:
    case OM_FORMAT_YUVJ422P:
    case OM_FORMAT_YUV422P10:
    case OM_FORMAT_YUV422P12:
    case OM_FORMAT_YUV422P16:
      if (plane_idx == 0)
        return {width, height};
      else
        return {(width + 1) / 2, height};

      // 4:2:2 semi-planar
    case OM_FORMAT_NV16:
    case OM_FORMAT_P216:
      if (plane_idx == 0)
        return {width, height};
      else
        return {width, height};

      // 4:4:4 planar + variants
    case OM_FORMAT_YUV444P:
    case OM_FORMAT_YUVJ444P:
    case OM_FORMAT_YUV444P10:
    case OM_FORMAT_YUV444P12:
    case OM_FORMAT_YUV444P16:
    case OM_FORMAT_YUVA444P10:
    case OM_FORMAT_YUVA444P12:
    case OM_FORMAT_YUVA444P16:
      return {width, height};

      // 4:4:4 semi-planar
    case OM_FORMAT_NV24:
      return {width, height};

      // 4:1:1
    case OM_FORMAT_YUV411P:
      if (plane_idx == 0)
        return {width, height};
      else
        return {(width + 3) / 4, height};

      // 4:1:0
    case OM_FORMAT_YUV410P:
      if (plane_idx == 0)
        return {width, height};
      else
        return {(width + 3) / 4, (height + 3) / 4};

      // Palette
    case OM_FORMAT_PAL8:
      if (plane_idx == 0)
        return {width, height};
      else
        return {256, 1};

    default:
      return {width, height};
  }
}

enum class HWDeviceType : uint8_t {
  NONE = 0,
  VULKAN,
  DX11,
  DX12,
  VAAPI,
  AMF,
  CUDA,
  QSV,
  VIDEOTOOLBOX,
  DRM_PRIME, // Linux DMA-BUF planes (DrmPrimePicture)
  MEDIACODEC, // Android hardware buffers (MediaCodecPicture)
};

struct OPENMEDIA_ABI HWDevice {
  HWDeviceType type = HWDeviceType::NONE;
  void* context = nullptr;
};

struct OPENMEDIA_ABI HostPicture {
  std::shared_ptr<Buffer> buffer;
};

class OPENMEDIA_ABI HardwarePicture {
protected:
  HWDeviceType type_ = HWDeviceType::NONE;
  void* picture_ = nullptr;

public:
  explicit HardwarePicture(HWDeviceType type, void* picture = nullptr)
      : type_(type), picture_(picture) {}
  virtual ~HardwarePicture() = default;

  auto getType() const noexcept -> HWDeviceType { return type_; }

  auto getPicture() const noexcept -> void* { return picture_; }
};

using PictureBuffer = std::variant<HostPicture, std::shared_ptr<HardwarePicture>>;

struct OPENMEDIA_ABI VideoFormat {
  OMPixelFormat format;
  uint32_t width;
  uint32_t height;
  OMColorSpace color_space;
  OMTransferCharacteristic transfer_char;
  OMColorPrimaries color_primaries;
  OMColorRange color_range;
  OMMasteringDisplayMetadata mastering_display;
  OMContentLightLevel content_light_level;
};

struct OPENMEDIA_ABI Picture {
  PictureBuffer buffer;

  bool is_keyframe = false;

  OMPixelFormat format;
  uint32_t width;
  uint32_t height;
  OMColorSpace color_space;
  OMTransferCharacteristic transfer_char;
  OMColorPrimaries color_primaries;
  OMColorRange color_range;

  OMMasteringDisplayMetadata mastering_display;
  OMContentLightLevel content_light_level;
  // Null for a picture without any.
  std::shared_ptr<const OMDolbyVisionMetadata> dolby_vision;

  PlaneSpan<4> planes;

  Picture() noexcept
      : format(OM_FORMAT_NV12), width(0), height(0), color_space(OM_COLOR_SPACE_BT709), transfer_char(OM_TRANSFER_BT709), color_primaries(OM_PRIMARIES_BT709), color_range(OM_COLOR_RANGE_UNSPECIFIED) {}

  Picture(OMPixelFormat fmt, uint32_t w, uint32_t h)
      : format(fmt), width(w), height(h), color_space(OM_COLOR_SPACE_BT709), transfer_char(OM_TRANSFER_BT709), color_primaries(OM_PRIMARIES_BT709), color_range(OM_COLOR_RANGE_UNSPECIFIED) {
    allocate();
  }

  void allocate() {
    const uint32_t num_planes = getNumPlanes(format);
    const auto plane_layout = [this](uint32_t plane) -> std::pair<uint32_t, size_t> {
      const auto dims = getPlaneDimensions(plane);
      const uint32_t stride = getPlaneInfo(plane, dims.first).second;
      return {stride, static_cast<size_t>(stride) * dims.second};
    };

    size_t total_size = 0;
    for (uint32_t i = 0; i < num_planes; ++i) total_size += plane_layout(i).second;

    HostPicture& host_picture = buffer.emplace<HostPicture>();
    host_picture.buffer = BufferPool::getInstance().get(total_size);

    uint8_t* raw_ptr = host_picture.buffer->bytes().data();
    size_t offset = 0;
    planes.count = 0;
    for (uint32_t i = 0; i < num_planes; ++i) {
      const auto [stride, size] = plane_layout(i);
      planes.setData(i, raw_ptr + offset, stride);
      offset += size;
    }
  }

  void unref() noexcept {
    buffer.emplace<HostPicture>();
    planes = PlaneSpan<4> {};
  }

  auto getPlaneDimensions(uint32_t plane_idx) const noexcept -> std::pair<uint32_t, uint32_t> {
    return openmedia::getPlaneDimensions(format, plane_idx, width, height);
  }

  auto getPlaneInfo(uint32_t plane_idx, uint32_t plane_width) const noexcept -> std::pair<uint32_t, uint32_t> {
    uint32_t bpp = getBytesPerPixel(format, plane_idx);
    uint32_t plane_stride = plane_width * bpp;
    plane_stride = (plane_stride + 15) & ~15;
    return {bpp, plane_stride};
  }
};

} // namespace openmedia
