#include <codecs.hpp>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <format>
#include <openmedia/hw_videotoolbox.hpp>
#include <openmedia/video.hpp>
#include <span>
#include <unordered_map>
#include <vector>

#include <video/parser/h264_parser.hpp>
#include <video/parser/h265_parser.hpp>

#include <util/color_codes.hpp>
#include "enc_preset.hpp"

namespace openmedia {

namespace {

constexpr int32_t kDefaultTimeScale = 1'000'000;

template<typename T>
class CFPtr {
public:
  CFPtr() = default;

  explicit CFPtr(T ref)
      : ref_(ref) {}

  CFPtr(const CFPtr&) = delete;
  auto operator=(const CFPtr&) -> CFPtr& = delete;

  CFPtr(CFPtr&& other) noexcept
      : ref_(other.ref_) {
    other.ref_ = nullptr;
  }

  auto operator=(CFPtr&& other) noexcept -> CFPtr& {
    if (this != &other) {
      reset(other.ref_);
      other.ref_ = nullptr;
    }
    return *this;
  }

  ~CFPtr() {
    reset();
  }

  auto get() const noexcept -> T { return ref_; }
  explicit operator bool() const noexcept { return ref_ != nullptr; }

  void reset(T ref = nullptr) noexcept {
    if (ref_) {
      CFRelease(ref_);
    }
    ref_ = ref;
  }

private:
  T ref_ = nullptr;
};

auto codecIdToVideoToolboxFormat(OMCodecId codec_id, OMProfile profile) noexcept -> CMVideoCodecType {
  switch (codec_id) {
    case OM_CODEC_H263:
      return kCMVideoCodecType_H263;
    case OM_CODEC_H264:
      return kCMVideoCodecType_H264;
    case OM_CODEC_H265:
      return kCMVideoCodecType_HEVC;
    case OM_CODEC_H262:
      return kCMVideoCodecType_MPEG2Video;
    case OM_CODEC_MPEG4:
      return kCMVideoCodecType_MPEG4Video;
    case OM_CODEC_AV1:
      return kCMVideoCodecType_AV1;
    case OM_CODEC_PRORES:
      switch (profile) {
        case OM_PROFILE_PRORES_PROXY: return kCMVideoCodecType_AppleProRes422Proxy;
        case OM_PROFILE_PRORES_LT: return kCMVideoCodecType_AppleProRes422LT;
        case OM_PROFILE_PRORES_STANDARD: return kCMVideoCodecType_AppleProRes422;
        case OM_PROFILE_PRORES_HQ: return kCMVideoCodecType_AppleProRes422HQ;
        case OM_PROFILE_PRORES_4444: return kCMVideoCodecType_AppleProRes4444;
        case OM_PROFILE_PRORES_XQ: return kCMVideoCodecType_AppleProRes4444XQ;
        default: return kCMVideoCodecType_AppleProRes422;
      }
    default:
      return 0;
  }
}

auto isParameterSetCodec(OMCodecId codec_id) noexcept -> bool {
  return codec_id == OM_CODEC_H264 || codec_id == OM_CODEC_H265;
}

auto isAnnexB(std::span<const uint8_t> bytes) noexcept -> bool {
  if (bytes.size() < 3) return false;
  if (bytes[0] == 0x00 && bytes[1] == 0x00 && bytes[2] == 0x01) return true;
  if (bytes.size() >= 4 && bytes[0] == 0x00 && bytes[1] == 0x00 && bytes[2] == 0x00 && bytes[3] == 0x01) return true;
  return false;
}

auto nextStartCode(std::span<const uint8_t> bytes, size_t offset) noexcept -> size_t {
  for (size_t i = offset; i + 3 <= bytes.size(); ++i) {
    if (bytes[i] == 0x00 && bytes[i + 1] == 0x00) {
      if (bytes[i + 2] == 0x01) {
        return i;
      }
      if (i + 4 <= bytes.size() && bytes[i + 2] == 0x00 && bytes[i + 3] == 0x01) {
        return i;
      }
    }
  }
  return bytes.size();
}

auto startCodeLength(std::span<const uint8_t> bytes, size_t offset) noexcept -> size_t {
  if (offset + 3 <= bytes.size() &&
      bytes[offset] == 0x00 &&
      bytes[offset + 1] == 0x00 &&
      bytes[offset + 2] == 0x01) {
    return 3;
  }
  if (offset + 4 <= bytes.size() &&
      bytes[offset] == 0x00 &&
      bytes[offset + 1] == 0x00 &&
      bytes[offset + 2] == 0x00 &&
      bytes[offset + 3] == 0x01) {
    return 4;
  }
  return 0;
}

template<typename Fn>
void forEachAnnexBNal(std::span<const uint8_t> bytes, Fn&& fn) {
  size_t start = nextStartCode(bytes, 0);
  while (start < bytes.size()) {
    const size_t prefix = startCodeLength(bytes, start);
    if (prefix == 0) {
      break;
    }

    const size_t nal_start = start + prefix;
    size_t next = nextStartCode(bytes, nal_start);

    if (next > nal_start) {
      fn(bytes.subspan(nal_start, next - nal_start));
    }
    start = next;
  }
}

auto annexBToLengthPrefixed(std::span<const uint8_t> bytes, size_t length_size = 4) -> std::vector<uint8_t> {
  std::vector<uint8_t> out;
  out.reserve(bytes.size());

  forEachAnnexBNal(bytes, [&](std::span<const uint8_t> nal) {
    const auto size = static_cast<uint32_t>(nal.size());
    for (size_t i = 0; i < length_size; ++i) {
      const size_t shift = 8 * (length_size - i - 1);
      out.push_back(static_cast<uint8_t>((size >> shift) & 0xFF));
    }
    out.insert(out.end(), nal.begin(), nal.end());
  });

  return out;
}

auto h264NalType(std::span<const uint8_t> nal) noexcept -> uint8_t {
  return nal.empty() ? 0 : (nal[0] & 0x1Fu);
}

auto hevcNalType(std::span<const uint8_t> nal) noexcept -> uint8_t {
  return nal.empty() ? 0 : ((nal[0] >> 1u) & 0x3Fu);
}

struct ParameterSets {
  std::vector<std::vector<uint8_t>> sets;
  int nal_length_size = 4;
};

auto isAVCC(std::span<const uint8_t> bytes) noexcept -> bool {
  if (bytes.size() < 7) return false;
  return bytes[0] == 1; // version
}

auto parseH264ParameterSets(std::span<const uint8_t> extradata) -> ParameterSets {
  ParameterSets result;

  if (isAVCC(extradata)) {
    result.nal_length_size = (extradata[4] & 0x03u) + 1;
    size_t offset = 5;
    const uint8_t sps_count = extradata[offset++] & 0x1Fu;
    for (uint8_t i = 0; i < sps_count && offset + 2 <= extradata.size(); ++i) {
      const size_t size = (static_cast<size_t>(extradata[offset]) << 8u) | extradata[offset + 1];
      offset += 2;
      if (offset + size > extradata.size()) break;
      result.sets.emplace_back(extradata.begin() + offset, extradata.begin() + offset + size);
      offset += size;
    }
    if (offset < extradata.size()) {
      const uint8_t pps_count = extradata[offset++];
      for (uint8_t i = 0; i < pps_count && offset + 2 <= extradata.size(); ++i) {
        const size_t size = (static_cast<size_t>(extradata[offset]) << 8u) | extradata[offset + 1];
        offset += 2;
        if (offset + size > extradata.size()) break;
        result.sets.emplace_back(extradata.begin() + offset, extradata.begin() + offset + size);
        offset += size;
      }
    }
  } else if (isAnnexB(extradata)) {
    forEachAnnexBNal(extradata, [&](std::span<const uint8_t> nal) {
      const uint8_t type = h264NalType(nal);
      if (type == 7 || type == 8 || type == 13) {
        result.sets.emplace_back(nal.begin(), nal.end());
      }
    });
  }

  return result;
}

auto parseHEVCParameterSets(std::span<const uint8_t> extradata) -> ParameterSets {
  ParameterSets result;

  if (extradata.size() >= 23 && extradata[0] == 1) { // HVCC
    result.nal_length_size = (extradata[21] & 0x03u) + 1;
    size_t offset = 22;
    const uint8_t array_count = extradata[offset++];
    for (uint8_t i = 0; i < array_count && offset + 3 <= extradata.size(); ++i) {
      offset += 1; // nal_unit_type
      const uint16_t nal_count = static_cast<uint16_t>((extradata[offset] << 8u) | extradata[offset + 1]);
      offset += 2;
      for (uint16_t j = 0; j < nal_count && offset + 2 <= extradata.size(); ++j) {
        const size_t size = (static_cast<size_t>(extradata[offset]) << 8u) | extradata[offset + 1];
        offset += 2;
        if (offset + size > extradata.size()) break;
        result.sets.emplace_back(extradata.begin() + offset, extradata.begin() + offset + size);
        offset += size;
      }
    }
  } else if (isAnnexB(extradata)) {
    forEachAnnexBNal(extradata, [&](std::span<const uint8_t> nal) {
      const uint8_t type = hevcNalType(nal);
      if (type == 32 || type == 33 || type == 34 || type == 39 || type == 40) {
        result.sets.emplace_back(nal.begin(), nal.end());
      }
    });
  }

  return result;
}

auto makeExtradataExtensions(OMCodecId codec_id, std::span<const uint8_t> extradata) -> CFPtr<CFDictionaryRef> {
  if (extradata.empty()) {
    return {};
  }

  const char* atom = nullptr;
  switch (codec_id) {
    case OM_CODEC_AV1: atom = "av1C"; break;
    case OM_CODEC_MPEG4: atom = "esds"; break;
    default: break;
  }
  if (!atom) {
    return {};
  }

  CFPtr<CFStringRef> atom_key(CFStringCreateWithCString(kCFAllocatorDefault, atom, kCFStringEncodingASCII));
  CFPtr<CFDataRef> atom_data(CFDataCreate(kCFAllocatorDefault,
                                          reinterpret_cast<const UInt8*>(extradata.data()),
                                          static_cast<CFIndex>(extradata.size())));
  if (!atom_key || !atom_data) {
    return {};
  }

  CFTypeRef atom_keys[] = {atom_key.get()};
  CFTypeRef atom_values[] = {atom_data.get()};
  CFPtr<CFDictionaryRef> atoms(CFDictionaryCreate(kCFAllocatorDefault,
                                                  atom_keys,
                                                  atom_values,
                                                  1,
                                                  &kCFTypeDictionaryKeyCallBacks,
                                                  &kCFTypeDictionaryValueCallBacks));
  if (!atoms) {
    return {};
  }

  CFTypeRef extension_keys[] = {kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms};
  CFTypeRef extension_values[] = {atoms.get()};
  return CFPtr<CFDictionaryRef>(CFDictionaryCreate(kCFAllocatorDefault,
                                                   extension_keys,
                                                   extension_values,
                                                   1,
                                                   &kCFTypeDictionaryKeyCallBacks,
                                                   &kCFTypeDictionaryValueCallBacks));
}

auto createFormatDescription(OMCodecId codec_id,
                             OMProfile profile,
                             uint32_t width,
                             uint32_t height,
                             std::span<const uint8_t> extradata,
                             int* nal_length_size) -> CFPtr<CMVideoFormatDescriptionRef> {
  if (nal_length_size) {
    *nal_length_size = 4;
  }

  CMFormatDescriptionRef raw_parameter_format = nullptr;
  if (codec_id == OM_CODEC_H264) {
    auto parameter_sets = parseH264ParameterSets(extradata);
    if (nal_length_size) {
      *nal_length_size = parameter_sets.nal_length_size;
    }
    if (parameter_sets.sets.size() >= 2) {
      std::vector<const uint8_t*> pointers;
      std::vector<size_t> sizes;
      pointers.reserve(parameter_sets.sets.size());
      sizes.reserve(parameter_sets.sets.size());
      for (const auto& set : parameter_sets.sets) {
        pointers.push_back(set.data());
        sizes.push_back(set.size());
      }
      OSStatus status = CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault,
                                                                            pointers.size(),
                                                                            pointers.data(),
                                                                            sizes.data(),
                                                                            parameter_sets.nal_length_size,
                                                                            &raw_parameter_format);
      if (status == noErr && raw_parameter_format) {
        log(OM_CATEGORY_DECODER, OM_LEVEL_INFO, std::format("VideoToolbox H.264 format description created successfully, nal_length_size={}", parameter_sets.nal_length_size));
        return CFPtr<CMVideoFormatDescriptionRef>(static_cast<CMVideoFormatDescriptionRef>(raw_parameter_format));
      }
      log(OM_CATEGORY_DECODER,
          OM_LEVEL_ERROR,
          std::format("VideoToolbox H.264 parameter-set format creation failed: {}", static_cast<int32_t>(status)));
    } else {
      log(OM_CATEGORY_DECODER, OM_LEVEL_ERROR, std::format("VideoToolbox H.264: Not enough parameter sets found ({})", parameter_sets.sets.size()));
    }
  }

  if (codec_id == OM_CODEC_H265) {
    auto parameter_sets = parseHEVCParameterSets(extradata);
    if (nal_length_size) {
      *nal_length_size = parameter_sets.nal_length_size;
    }
    if (parameter_sets.sets.size() >= 3) {
      std::vector<const uint8_t*> pointers;
      std::vector<size_t> sizes;
      pointers.reserve(parameter_sets.sets.size());
      sizes.reserve(parameter_sets.sets.size());
      for (const auto& set : parameter_sets.sets) {
        pointers.push_back(set.data());
        sizes.push_back(set.size());
      }
      OSStatus status = CMVideoFormatDescriptionCreateFromHEVCParameterSets(kCFAllocatorDefault,
                                                                            pointers.size(),
                                                                            pointers.data(),
                                                                            sizes.data(),
                                                                            parameter_sets.nal_length_size,
                                                                            nullptr,
                                                                            &raw_parameter_format);
      if (status == noErr && raw_parameter_format) {
        log(OM_CATEGORY_DECODER, OM_LEVEL_INFO, std::format("VideoToolbox HEVC format description created successfully, nal_length_size={}", parameter_sets.nal_length_size));
        return CFPtr<CMVideoFormatDescriptionRef>(static_cast<CMVideoFormatDescriptionRef>(raw_parameter_format));
      }
      log(OM_CATEGORY_DECODER,
          OM_LEVEL_ERROR,
          std::format("VideoToolbox HEVC parameter-set format creation failed: {}", static_cast<int32_t>(status)));
    } else {
      log(OM_CATEGORY_DECODER, OM_LEVEL_ERROR, std::format("VideoToolbox HEVC: Not enough parameter sets found ({})", parameter_sets.sets.size()));
    }
  }

  CMVideoFormatDescriptionRef raw_format = nullptr;
  auto extensions = makeExtradataExtensions(codec_id, extradata);
  OSStatus status = CMVideoFormatDescriptionCreate(kCFAllocatorDefault,
                                                   codecIdToVideoToolboxFormat(codec_id, profile),
                                                   static_cast<int32_t>(width),
                                                   static_cast<int32_t>(height),
                                                   extensions.get(),
                                                   &raw_format);
  if (status != noErr || !raw_format) {
    log(OM_CATEGORY_DECODER,
        OM_LEVEL_ERROR,
        std::format("VideoToolbox format creation failed: {}", static_cast<int32_t>(status)));
    return {};
  }

  return CFPtr<CMVideoFormatDescriptionRef>(raw_format);
}

auto makeOutputAttributes(bool hardware_output) -> CFPtr<CFDictionaryRef> {
  int32_t formats[] = {
      kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
      kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
      kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,
      kCVPixelFormatType_420YpCbCr10BiPlanarFullRange,
      kCVPixelFormatType_422YpCbCr16BiPlanarVideoRange,
      kCVPixelFormatType_444YpCbCr16BiPlanarVideoRange};
  constexpr size_t num_formats = sizeof(formats) / sizeof(formats[0]);
  std::vector<CFNumberRef> numbers;
  numbers.reserve(num_formats);
  std::vector<const void*> values;
  values.reserve(num_formats);

  for (size_t i = 0; i < num_formats; ++i) {
    CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &formats[i]);
    if (num) {
      numbers.push_back(num);
      values.push_back(num);
    }
  }

  CFPtr<CFArrayRef> formats_array(CFArrayCreate(kCFAllocatorDefault, values.data(), values.size(), &kCFTypeArrayCallBacks));
  for (CFNumberRef num : numbers) {
    CFRelease(num);
  }

  if (!formats_array) {
    return {};
  }

  CFPtr<CFDictionaryRef> surface_properties(CFDictionaryCreate(kCFAllocatorDefault,
                                                               nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
  if (!surface_properties) return {};
  CFTypeRef keys[] = {kCVPixelBufferPixelFormatTypeKey,
                      kCVPixelBufferMetalCompatibilityKey, kCVPixelBufferIOSurfacePropertiesKey};
  CFTypeRef array_val[] = {formats_array.get(), kCFBooleanTrue, surface_properties.get()};
  // CPU output keeps its previous requirements. Native output requests buffers
  // which CVMetalTextureCache can map directly, without locking their base address.
  return CFPtr<CFDictionaryRef>(CFDictionaryCreate(kCFAllocatorDefault, keys, array_val,
                                                   hardware_output ? 3 : 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
}

auto makeDecoderSpecification() -> CFPtr<CFDictionaryRef> {
  CFTypeRef keys[] = {kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder};
  CFTypeRef values[] = {kCFBooleanTrue};
  return CFPtr<CFDictionaryRef>(CFDictionaryCreate(kCFAllocatorDefault,
                                                   keys,
                                                   values,
                                                   1,
                                                   &kCFTypeDictionaryKeyCallBacks,
                                                   &kCFTypeDictionaryValueCallBacks));
}

auto makeTime(int64_t value, int32_t timescale) -> CMTime {
  return value >= 0 ? CMTimeMake(value, timescale) : kCMTimeInvalid;
}

void copyPlaneWithStride(uint8_t* dst,
                         size_t dst_stride,
                         const uint8_t* src,
                         size_t src_stride,
                         size_t row_bytes,
                         size_t height) {
  for (size_t y = 0; y < height; ++y) {
    std::memcpy(dst, src, row_bytes);
    dst += dst_stride;
    src += src_stride;
  }
}

auto cvPixelFormatToOpenMedia(OSType pixel_format) noexcept -> OMPixelFormat {
  switch (pixel_format) {
    case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
    case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
      return OM_FORMAT_NV12;
    case kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange:
    case kCVPixelFormatType_420YpCbCr10BiPlanarFullRange:
      return OM_FORMAT_P010;
    case kCVPixelFormatType_422YpCbCr16BiPlanarVideoRange:
      return OM_FORMAT_YUV422P16;
    case kCVPixelFormatType_444YpCbCr16BiPlanarVideoRange:
      return OM_FORMAT_YUV444P16;
    case kCVPixelFormatType_32BGRA:
      return OM_FORMAT_B8G8R8A8;
    default:
      return OM_FORMAT_UNKNOWN;
  }
}

struct FrameTiming {
  int64_t pts = -1;
  int64_t dts = -1;
  bool is_keyframe = false;
};

class VideoToolboxDecoder final : public Decoder {
public:
  explicit VideoToolboxDecoder(OMCodecId codec_id)
      : codec_id_(codec_id) {}

  ~VideoToolboxDecoder() override {
    closeSession();
  }

  auto configure(const DecoderOptions& options) -> OMError override {
    closeSession();

    if (options.format.type != OM_MEDIA_VIDEO || options.format.codec_id != codec_id_) {
      return OM_CODEC_INVALID_PARAMS;
    }
    if (options.format.video.width == 0 || options.format.video.height == 0) {
      return OM_CODEC_INVALID_PARAMS;
    }
    if (codecIdToVideoToolboxFormat(codec_id_, options.format.profile) == 0) {
      return OM_CODEC_NOT_SUPPORTED;
    }

    if (options.hardware_output && options.hw_device && options.hw_device->type != HWDeviceType::NONE && options.hw_device->type != HWDeviceType::VIDEOTOOLBOX) return OM_CODEC_HWACCEL_FAILED;
    hardware_output_ = options.hardware_output;
    profile_ = options.format.profile;
    output_format_ = {};
    output_format_.width = options.format.video.width;
    output_format_.height = options.format.video.height;
    output_format_.color_space = options.format.video.color_space;
    output_format_.transfer_char = options.format.video.transfer_char;
    output_format_.color_primaries = options.format.video.color_primaries;
    output_format_.color_range = options.format.video.color_range;
    output_format_.mastering_display = options.format.video.mastering_display;
    output_format_.content_light_level = options.format.video.content_light_level;
    if (codec_id_ == OM_CODEC_H264 && !options.extradata.empty()) {
      video_parser::H264AccessUnitParser parser;
      parser.parseExtradata(options.extradata);
      if (const auto* sps = parser.state().sps.first()) {
        const auto& s = *sps;
        if (s.vui_parameters_present_flag && s.vui.colour_description_present_flag) {
          output_format_.color_primaries = color_codes::primariesFromCode(s.vui.colour_primaries);
          output_format_.transfer_char = color_codes::transferFromCode(s.vui.transfer_characteristics);
          output_format_.color_space = color_codes::colorSpaceFromMatrix(s.vui.matrix_coefficients);
        }
        if (s.vui_parameters_present_flag && s.vui.video_signal_type_present_flag) {
          output_format_.color_range = s.vui.video_full_range_flag ? OM_COLOR_RANGE_FULL : OM_COLOR_RANGE_LIMITED;
        }
      }
    } else if (codec_id_ == OM_CODEC_H265 && !options.extradata.empty()) {
      video_parser::H265AccessUnitParser parser;
      parser.parseExtradata(options.extradata);
      if (parser.hasSps()) {
        for (int i = 0; i < 16; ++i) {
          const auto& s = parser.sps(i);
          if (!s.valid) continue;
          if (s.vui_parameters_present_flag && s.vui.colour_description_present_flag) {
            output_format_.color_primaries = color_codes::primariesFromCode(s.vui.colour_primaries);
            output_format_.transfer_char = color_codes::transferFromCode(s.vui.transfer_characteristics);
            output_format_.color_space = color_codes::colorSpaceFromMatrix(s.vui.matrix_coeffs);
          }
          if (s.vui_parameters_present_flag && s.vui.video_signal_type_present_flag) {
            output_format_.color_range = s.vui.video_full_range_flag ? OM_COLOR_RANGE_FULL : OM_COLOR_RANGE_LIMITED;
          }
          break;
        }
      }
    }
    bool is_10_bit = (profile_ == OM_PROFILE_H265_MAIN_10 ||
                      profile_ == OM_PROFILE_H265_MAIN_4_2_2_10 ||
                      profile_ == OM_PROFILE_H265_MAIN_4_4_4_10 ||
                      profile_ == OM_PROFILE_AV1_HIGH ||
                      profile_ == OM_PROFILE_AV1_PROFESSIONAL);
    bool is_12_bit = (profile_ == OM_PROFILE_H265_MAIN_12 ||
                      profile_ == OM_PROFILE_H265_MAIN_4_2_2_12 ||
                      profile_ == OM_PROFILE_H265_MAIN_4_4_4_12);
    bool is_16_bit = (profile_ == OM_PROFILE_H265_REXT);
    if (is_16_bit) {
      output_format_.format = OM_FORMAT_P016;
    } else if (is_12_bit) {
      output_format_.format = OM_FORMAT_P012;
    } else if (is_10_bit) {
      output_format_.format = OM_FORMAT_P010;
    } else {
      output_format_.format = OM_FORMAT_NV12;
    }
    timescale_ = (options.time_base.num > 0 && options.time_base.den > 0)
                     ? options.time_base.den
                     : kDefaultTimeScale;

    format_description_ = createFormatDescription(codec_id_,
                                                  profile_,
                                                  output_format_.width,
                                                  output_format_.height,
                                                  options.extradata,
                                                  &nal_length_size_);
    if (!format_description_) {
      return OM_CODEC_OPEN_FAILED;
    }

    auto err = openSession();
    if (err != OM_SUCCESS) {
      return err;
    }

    initialized_ = true;
    return OM_SUCCESS;
  }

  auto getInfo() -> std::optional<DecodingInfo> override {
    if (!initialized_) {
      return std::nullopt;
    }

    DecodingInfo info = {};
    info.media_type = OM_MEDIA_VIDEO;
    info.video_format = output_format_;
    return info;
  }

  auto decode(const Packet& packet) -> Result<std::vector<Frame>, OMError> override {
    if (!initialized_ || !session_) {
      return Err(OM_COMMON_NOT_INITIALIZED);
    }

    if (packet.bytes.empty()) {
      VTDecompressionSessionFinishDelayedFrames(session_.get());
      VTDecompressionSessionWaitForAsynchronousFrames(session_.get());
      return Ok(collectFrames());
    }

    std::span<const uint8_t> payload(packet.bytes.data(), packet.bytes.size());
    std::vector<uint8_t> converted;
    if (isParameterSetCodec(codec_id_) && isAnnexB(payload)) {
      converted = annexBToLengthPrefixed(payload, 4);
      if (!converted.empty()) {
        payload = converted;
      }
    }

    auto block_buffer = makeBlockBuffer(payload);
    if (!block_buffer) {
      return Err(OM_CODEC_DECODE_FAILED);
    }

    CMSampleTimingInfo timing = {};
    timing.duration = packet.duration > 0 ? CMTimeMake(packet.duration, timescale_) : kCMTimeInvalid;
    timing.presentationTimeStamp = makeTime(packet.pts, timescale_);
    timing.decodeTimeStamp = makeTime(packet.dts, timescale_);

    const size_t sample_size = payload.size();
    CMSampleBufferRef raw_sample_buffer = nullptr;
    OSStatus status = CMSampleBufferCreateReady(kCFAllocatorDefault,
                                                block_buffer.get(),
                                                format_description_.get(),
                                                1,
                                                1,
                                                &timing,
                                                1,
                                                &sample_size,
                                                &raw_sample_buffer);
    CFPtr<CMSampleBufferRef> sample_buffer(raw_sample_buffer);
    if (status != noErr || !sample_buffer) {
      logStatus(OM_LEVEL_ERROR, "CMSampleBufferCreateReady", status);
      return Err(OM_CODEC_DECODE_FAILED);
    }

    if (auto attachments = CMSampleBufferGetSampleAttachmentsArray(sample_buffer.get(), true)) {
      auto attachment = const_cast<CFMutableDictionaryRef>(
          static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0)));
      if (attachment) {
        if (!packet.is_keyframe) {
          CFDictionarySetValue(attachment, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
        }
        CFDictionarySetValue(attachment,
                             kCMSampleAttachmentKey_DependsOnOthers,
                             packet.is_keyframe ? kCFBooleanFalse : kCFBooleanTrue);
      }
    }

    auto* frame_timing = new FrameTiming();
    frame_timing->pts = packet.pts;
    frame_timing->dts = packet.dts;
    frame_timing->is_keyframe = packet.is_keyframe;

    VTDecodeInfoFlags info_flags = 0;
    status = VTDecompressionSessionDecodeFrame(session_.get(),
                                               sample_buffer.get(),
                                               kVTDecodeFrame_EnableAsynchronousDecompression,
                                               frame_timing,
                                               &info_flags);
    if (status != noErr) {
      logStatus(OM_LEVEL_ERROR, "VTDecompressionSessionDecodeFrame", status);
      delete frame_timing;
    }

    return Ok(collectFrames());
  }

  void flush() override {
    if (session_) {
      VTDecompressionSessionFinishDelayedFrames(session_.get());
      VTDecompressionSessionWaitForAsynchronousFrames(session_.get());
    }
    std::lock_guard<std::mutex> lock(frames_mutex_);
    decoded_frames_.clear();
    resetReceiveState();
  }

  void handleOutput(OSStatus status, CVImageBufferRef image_buffer, FrameTiming* timing, CMTime pts, CMTime duration) {
    std::unique_ptr<FrameTiming> timing_ptr(timing);
    if (status != noErr || !image_buffer) {
      if (status != noErr) {
        log(OM_CATEGORY_DECODER,
            OM_LEVEL_ERROR,
            std::format("VideoToolbox decode callback failed: {}", static_cast<int32_t>(status)));
      }
      return;
    }

    auto pixel_buffer = static_cast<CVPixelBufferRef>(image_buffer);
    const OSType cv_format = CVPixelBufferGetPixelFormatType(pixel_buffer);
    const OMPixelFormat cv_om_format = cvPixelFormatToOpenMedia(cv_format);
    if (cv_om_format == OM_FORMAT_UNKNOWN) {
      return;
    }

    const auto width = static_cast<uint32_t>(CVPixelBufferGetWidth(pixel_buffer));
    const auto height = static_cast<uint32_t>(CVPixelBufferGetHeight(pixel_buffer));

    OMPixelFormat om_format = cv_om_format;
    if (!hardware_output_ && cv_om_format == OM_FORMAT_P010 && (output_format_.format == OM_FORMAT_P012 || output_format_.format == OM_FORMAT_P016)) {
      om_format = output_format_.format;
    }
    output_format_.format = om_format;

    Picture picture;
    picture.format = om_format;
    picture.width = width;
    picture.height = height;
    picture.color_space = output_format_.color_space;
    picture.transfer_char = output_format_.transfer_char;
    picture.color_primaries = output_format_.color_primaries;
    picture.color_range = output_format_.color_range;
    picture.mastering_display = output_format_.mastering_display;
    picture.content_light_level = output_format_.content_light_level;
    if (picture.color_range == OM_COLOR_RANGE_UNSPECIFIED) picture.color_range = OM_COLOR_RANGE_MPEG;
    if (cv_format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
        cv_format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange) {
      picture.color_range = OM_COLOR_RANGE_JPEG;
    }
    picture.is_keyframe = timing_ptr ? timing_ptr->is_keyframe : false;

    if (hardware_output_) {
      picture.buffer = std::make_shared<VideoToolboxPicture>(pixel_buffer);
    } else {
      picture.allocate();
      if (CVPixelBufferLockBaseAddress(pixel_buffer, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        log(OM_CATEGORY_DECODER, OM_LEVEL_ERROR, "VideoToolbox: could not lock CPU output buffer");
        return;
      }
      if (CVPixelBufferIsPlanar(pixel_buffer)) {
        if (om_format == OM_FORMAT_YUV422P16 || om_format == OM_FORMAT_YUV444P16) {
          // Plane 0: Y
          const auto* src_y = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 0));
          const size_t stride_y = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0);
          const size_t height_y = CVPixelBufferGetHeightOfPlane(pixel_buffer, 0);
          const size_t width_y = CVPixelBufferGetWidthOfPlane(pixel_buffer, 0);
          copyPlaneWithStride(picture.planes.data[0], picture.planes.linesize[0], src_y, stride_y, width_y * 2, height_y);

          // Plane 1: Interleaved CbCr -> deinterleave to U (plane 1) and V (plane 2)
          const auto* src_uv = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 1));
          const size_t stride_uv = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1);
          const size_t height_uv = CVPixelBufferGetHeightOfPlane(pixel_buffer, 1);
          const size_t width_uv = CVPixelBufferGetWidthOfPlane(pixel_buffer, 1); // width in terms of Cb-Cr pairs

          for (size_t y = 0; y < height_uv; ++y) {
            const uint16_t* src_row = reinterpret_cast<const uint16_t*>(src_uv + y * stride_uv);
            uint16_t* dst_u_row = reinterpret_cast<uint16_t*>(picture.planes.data[1] + y * picture.planes.linesize[1]);
            uint16_t* dst_v_row = reinterpret_cast<uint16_t*>(picture.planes.data[2] + y * picture.planes.linesize[2]);
            for (size_t x = 0; x < width_uv; ++x) {
              dst_u_row[x] = src_row[2 * x];
              dst_v_row[x] = src_row[2 * x + 1];
            }
          }
        } else {
          const size_t plane_count = CVPixelBufferGetPlaneCount(pixel_buffer);
          for (size_t i = 0; i < plane_count && i < 2; ++i) {
            const auto* src = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, i));
            const size_t src_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, i);
            const size_t plane_height = CVPixelBufferGetHeightOfPlane(pixel_buffer, i);
            const size_t plane_width = CVPixelBufferGetWidthOfPlane(pixel_buffer, i);
            size_t bpp = getBytesPerPixel(om_format, static_cast<uint8_t>(i));
            if (i == 1) {
              if (om_format == OM_FORMAT_NV12)
                bpp = 2;
              else if (om_format == OM_FORMAT_P010 || om_format == OM_FORMAT_P012 || om_format == OM_FORMAT_P016)
                bpp = 4;
            }
            copyPlaneWithStride(picture.planes.data[i], picture.planes.linesize[i], src, src_stride, plane_width * bpp, plane_height);
          }
        }
      } else {
        const auto* src = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(pixel_buffer));
        const size_t src_stride = CVPixelBufferGetBytesPerRow(pixel_buffer);
        copyPlaneWithStride(picture.planes.data[0], picture.planes.linesize[0], src, src_stride, width * getBytesPerPixel(om_format, 0), height);
      }
      CVPixelBufferUnlockBaseAddress(pixel_buffer, kCVPixelBufferLock_ReadOnly);
    }

    Frame frame = {};
    if (CMTIME_IS_VALID(pts)) {
      frame.pts = static_cast<uint64_t>(CMTimeGetSeconds(pts) * timescale_);
    } else {
      frame.pts = timing_ptr && timing_ptr->pts >= 0 ? static_cast<uint64_t>(timing_ptr->pts) : 0;
    }
    frame.dts = frame.pts; // VideoToolbox handles reordering, so we return frames in presentation order
    frame.data = std::move(picture);

    std::lock_guard<std::mutex> lock(frames_mutex_);
    decoded_frames_.push_back(std::move(frame));
  }

private:
  auto openSession() -> OMError {
    auto output_attributes = makeOutputAttributes(hardware_output_);
    auto decoder_specification = makeDecoderSpecification();
    VTDecompressionOutputCallbackRecord callback = {};
    callback.decompressionOutputCallback = [](void* refcon, void* source, OSStatus status, VTDecodeInfoFlags, CVImageBufferRef img, CMTime pts, CMTime dur) {
      static_cast<VideoToolboxDecoder*>(refcon)->handleOutput(status, img, static_cast<FrameTiming*>(source), pts, dur);
    };
    callback.decompressionOutputRefCon = this;

    VTDecompressionSessionRef raw_session = nullptr;
    OSStatus status = VTDecompressionSessionCreate(kCFAllocatorDefault,
                                                   format_description_.get(),
                                                   decoder_specification.get(),
                                                   output_attributes.get(),
                                                   &callback,
                                                   &raw_session);
    if (status != noErr || !raw_session) {
      logStatus(OM_LEVEL_ERROR, "VTDecompressionSessionCreate", status);
      return OM_CODEC_OPEN_FAILED;
    }

    session_.reset(raw_session);
    return OM_SUCCESS;
  }

  void closeSession() {
    initialized_ = false;
    if (session_) {
      VTDecompressionSessionWaitForAsynchronousFrames(session_.get());
      VTDecompressionSessionInvalidate(session_.get());
      session_.reset();
    }
    format_description_.reset();
    output_format_ = {};
    profile_ = OM_PROFILE_NONE;
    nal_length_size_ = 4;
    timescale_ = kDefaultTimeScale;
    std::lock_guard<std::mutex> lock(frames_mutex_);
    decoded_frames_.clear();
    resetReceiveState();
  }

  auto collectFrames() -> std::vector<Frame> {
    std::lock_guard<std::mutex> lock(frames_mutex_);
    return std::move(decoded_frames_);
  }

  auto makeBlockBuffer(std::span<const uint8_t> payload) const -> CFPtr<CMBlockBufferRef> {
    CMBlockBufferRef raw_block_buffer = nullptr;
    OSStatus status = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault,
                                                         nullptr,
                                                         payload.size(),
                                                         kCFAllocatorDefault,
                                                         nullptr,
                                                         0,
                                                         payload.size(),
                                                         0,
                                                         &raw_block_buffer);
    CFPtr<CMBlockBufferRef> block_buffer(raw_block_buffer);
    if (status != noErr || !block_buffer) {
      logStatus(OM_LEVEL_ERROR, "CMBlockBufferCreateWithMemoryBlock", status);
      return {};
    }

    status = CMBlockBufferReplaceDataBytes(payload.data(), block_buffer.get(), 0, payload.size());
    if (status != noErr) {
      logStatus(OM_LEVEL_ERROR, "CMBlockBufferReplaceDataBytes", status);
      return {};
    }

    return block_buffer;
  }

  void logStatus(OMLogLevel level, std::string_view operation, OSStatus status) const {
    log(OM_CATEGORY_DECODER,
        level,
        std::format("VideoToolbox {} failed: {}", operation, static_cast<int32_t>(status)));
  }

  OMCodecId codec_id_ = OM_CODEC_NONE;
  OMProfile profile_ = OM_PROFILE_NONE;
  CFPtr<CMVideoFormatDescriptionRef> format_description_;
  CFPtr<VTDecompressionSessionRef> session_;
  VideoFormat output_format_ = {};
  int nal_length_size_ = 4;
  int32_t timescale_ = kDefaultTimeScale;
  bool initialized_ = false;
  bool hardware_output_ = false;

  std::mutex frames_mutex_;
  std::vector<Frame> decoded_frames_;
};

auto h264CMSampleBufferToAnnexB(CMSampleBufferRef avcc_sample_buffer, bool is_keyframe, std::vector<uint8_t>& annexb_buffer) -> bool {
  CMVideoFormatDescriptionRef description = CMSampleBufferGetFormatDescription(avcc_sample_buffer);
  if (description == nullptr) {
    return false;
  }

  OSStatus code;

  int nalu_header_size = 0;
  size_t param_set_count = 0;
  code = CMVideoFormatDescriptionGetH264ParameterSetAtIndex(description, 0, nullptr, nullptr, &param_set_count, &nalu_header_size);
  if (code != noErr) {
    return false;
  }

  if (is_keyframe) {
    size_t param_set_size = 0;
    const uint8_t* param_set = nullptr;
    for (size_t i = 0; i < param_set_count; ++i) {
      code = CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
          description, i, &param_set, &param_set_size, nullptr, nullptr);
      if (code != noErr) {
        return false;
      }
      annexb_buffer.insert(annexb_buffer.end(), {0, 0, 0, 1});
      annexb_buffer.insert(annexb_buffer.end(), param_set, param_set + param_set_size);
    }
  }

  CMBlockBufferRef block_buffer = CMSampleBufferGetDataBuffer(avcc_sample_buffer);
  if (block_buffer == nullptr) {
    return false;
  }

  size_t block_buffer_size = CMBlockBufferGetDataLength(block_buffer);
  std::vector<uint8_t> tmp(block_buffer_size);
  code = CMBlockBufferCopyDataBytes(block_buffer, 0, block_buffer_size, tmp.data());
  if (code != noErr) {
    return false;
  }

  size_t offset = 0;
  while (offset + nalu_header_size <= block_buffer_size) {
    uint32_t nalu_size = 0;
    for (int i = 0; i < nalu_header_size; ++i) {
      nalu_size = (nalu_size << 8) | tmp[offset + i];
    }
    offset += nalu_header_size;
    if (offset + nalu_size > block_buffer_size) break;

    annexb_buffer.insert(annexb_buffer.end(), {0, 0, 0, 1});
    annexb_buffer.insert(annexb_buffer.end(), tmp.data() + offset, tmp.data() + offset + nalu_size);
    offset += nalu_size;
  }

  return true;
}

auto hevcCMSampleBufferToAnnexB(CMSampleBufferRef hvcc_sample_buffer, bool is_keyframe, std::vector<uint8_t>& annexb_buffer) -> bool {
  CMVideoFormatDescriptionRef description = CMSampleBufferGetFormatDescription(hvcc_sample_buffer);
  if (description == nullptr) {
    return false;
  }

  OSStatus code;

  int nalu_header_size = 0;
  size_t param_set_count = 0;
  code = CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(description, 0, nullptr, nullptr, &param_set_count, &nalu_header_size);
  if (code != noErr) {
    return false;
  }

  if (is_keyframe) {
    size_t param_set_size = 0;
    const uint8_t* param_set = nullptr;
    for (size_t i = 0; i < param_set_count; ++i) {
      code = CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
          description, i, &param_set, &param_set_size, nullptr, nullptr);
      if (code != noErr) {
        return false;
      }
      annexb_buffer.insert(annexb_buffer.end(), {0, 0, 0, 1});
      annexb_buffer.insert(annexb_buffer.end(), param_set, param_set + param_set_size);
    }
  }

  CMBlockBufferRef block_buffer = CMSampleBufferGetDataBuffer(hvcc_sample_buffer);
  if (block_buffer == nullptr) {
    return false;
  }

  size_t block_buffer_size = CMBlockBufferGetDataLength(block_buffer);
  std::vector<uint8_t> tmp(block_buffer_size);
  code = CMBlockBufferCopyDataBytes(block_buffer, 0, block_buffer_size, tmp.data());
  if (code != noErr) {
    return false;
  }

  size_t offset = 0;
  while (offset + nalu_header_size <= block_buffer_size) {
    uint32_t nalu_size = 0;
    for (int i = 0; i < nalu_header_size; ++i) {
      nalu_size = (nalu_size << 8) | tmp[offset + i];
    }
    offset += nalu_header_size;
    if (offset + nalu_size > block_buffer_size) break;

    annexb_buffer.insert(annexb_buffer.end(), {0, 0, 0, 1});
    annexb_buffer.insert(annexb_buffer.end(), tmp.data() + offset, tmp.data() + offset + nalu_size);
    offset += nalu_size;
  }

  return true;
}

struct EncoderCallbackContext {
  std::mutex mutex;
  std::vector<Packet> packets;
  std::vector<uint8_t> extradata;
  OMCodecId codec_id;
  int32_t timescale;
  OMError error = OM_SUCCESS;
  std::unordered_map<uintptr_t, std::shared_ptr<HardwarePicture>> in_flight;
  // Frames VideoToolbox has called back for, encoded or dropped. A
  // low-latency encode() waits on `completed_changed` for its own frame.
  uint64_t completed = 0;
  std::condition_variable completed_changed;
};

// Counts the callback as done however it returns.
struct CompletionMark {
  EncoderCallbackContext* context;
  ~CompletionMark() {
    {
      std::lock_guard<std::mutex> lock(context->mutex);
      ++context->completed;
    }
    context->completed_changed.notify_all();
  }
};

void compressionCallback(void* compression_output_ref_con,
                         void* source_frame_ref_con,
                         OSStatus status,
                         VTEncodeInfoFlags info_flags,
                         CMSampleBufferRef sample_buffer) {
  auto* context = static_cast<EncoderCallbackContext*>(compression_output_ref_con);
  if (!context) return;
  const CompletionMark mark {context};
  {
    std::lock_guard<std::mutex> lock(context->mutex);
    context->in_flight.erase(reinterpret_cast<uintptr_t>(source_frame_ref_con));
    if (status != noErr) context->error = OM_CODEC_ENCODE_FAILED;
  }
  if (status != noErr || !sample_buffer || (info_flags & kVTEncodeInfo_FrameDropped)) return;

  {
    std::lock_guard<std::mutex> lock(context->mutex);
    if (context->extradata.empty()) {
      CMVideoFormatDescriptionRef desc = CMSampleBufferGetFormatDescription(sample_buffer);
      if (desc) {
        CFDictionaryRef extensions = CMFormatDescriptionGetExtensions(desc);
        if (extensions) {
          CFTypeRef atoms = CFDictionaryGetValue(extensions, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
          if (atoms && CFGetTypeID(atoms) == CFDictionaryGetTypeID()) {
            CFStringRef key = context->codec_id == OM_CODEC_H264 ? CFSTR("avcC") : CFSTR("hvcC");
            CFTypeRef atom = CFDictionaryGetValue(static_cast<CFDictionaryRef>(atoms), key);
            if (atom && CFGetTypeID(atom) == CFDataGetTypeID()) {
              auto data = static_cast<CFDataRef>(atom);
              context->extradata.assign(CFDataGetBytePtr(data), CFDataGetBytePtr(data) + CFDataGetLength(data));
            }
          }
        }
      }
    }
  }

  bool is_keyframe = false;
  CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample_buffer, false);
  if (attachments != nullptr && CFArrayGetCount(attachments)) {
    CFDictionaryRef attachment = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0));
    is_keyframe = !CFDictionaryContainsKey(attachment, kCMSampleAttachmentKey_NotSync);
  }

  std::vector<uint8_t> annexb;
  bool ok = false;
  if (context->codec_id == OM_CODEC_H264) {
    ok = h264CMSampleBufferToAnnexB(sample_buffer, is_keyframe, annexb);
  } else if (context->codec_id == OM_CODEC_H265) {
    ok = hevcCMSampleBufferToAnnexB(sample_buffer, is_keyframe, annexb);
  } else {
    // For ProRes, we can probably just use the raw data
    CMBlockBufferRef block_buffer = CMSampleBufferGetDataBuffer(sample_buffer);
    if (block_buffer) {
      size_t length = CMBlockBufferGetDataLength(block_buffer);
      annexb.resize(length);
      ok = CMBlockBufferCopyDataBytes(block_buffer, 0, length, annexb.data()) == noErr;
    }
  }

  if (!ok) {
    std::lock_guard<std::mutex> lock(context->mutex);
    context->error = OM_CODEC_ENCODE_FAILED;
    return;
  }
  if (ok) {
    Packet packet;
    packet.allocate(annexb.size());
    std::memcpy(packet.bytes.data(), annexb.data(), annexb.size());
    const CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample_buffer);
    const CMTime dts = CMSampleBufferGetDecodeTimeStamp(sample_buffer);
    const CMTime duration = CMSampleBufferGetDuration(sample_buffer);
    packet.pts = CMTIME_IS_NUMERIC(pts) ? CMTimeConvertScale(pts, context->timescale, kCMTimeRoundingMethod_Default).value : 0;
    packet.dts = CMTIME_IS_NUMERIC(dts) ? CMTimeConvertScale(dts, context->timescale, kCMTimeRoundingMethod_Default).value : packet.pts;
    packet.duration = CMTIME_IS_NUMERIC(duration) ? CMTimeConvertScale(duration, context->timescale, kCMTimeRoundingMethod_Default).value : 0;
    packet.is_keyframe = is_keyframe;
    std::lock_guard<std::mutex> lock(context->mutex);
    context->packets.push_back(std::move(packet));
  }
}

class VideoToolboxEncoder final : public Encoder {
public:
  explicit VideoToolboxEncoder(OMCodecId codec_id)
      : codec_id_(codec_id) {}

  ~VideoToolboxEncoder() override {
    closeSession();
  }

  auto configure(const EncoderOptions& options) -> OMError override {
    closeSession();
    force_keyframe_ = false;
    finished_ = false;

    if (options.format.type != OM_MEDIA_VIDEO || options.format.codec_id != codec_id_) {
      return OM_CODEC_INVALID_PARAMS;
    }

    width_ = options.format.video.width;
    height_ = options.format.video.height;
    if (!width_ || !height_ || width_ > INT32_MAX || height_ > INT32_MAX) return OM_CODEC_INVALID_PARAMS;
    if (options.hw_device && options.hw_device->type != HWDeviceType::NONE && options.hw_device->type != HWDeviceType::VIDEOTOOLBOX) return OM_CODEC_INVALID_PARAMS;
    input_format_ = options.video_format;
    timescale_ = kDefaultTimeScale;

    const bool require_hardware = options.extra.getBool("videotoolbox.require_hardware", false);
    low_latency_ = options.extra.getBool("low_latency", false);
    CFPtr<CFMutableDictionaryRef> specification(CFDictionaryCreateMutable(kCFAllocatorDefault, 3, &kCFTypeDictionaryKeyCallBacks,
                                                                          &kCFTypeDictionaryValueCallBacks));
    if (!specification) return OM_COMMON_OUT_OF_MEMORY;
    CFDictionarySetValue(specification.get(), kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder, kCFBooleanTrue);
    if (require_hardware) {
      CFDictionarySetValue(specification.get(), kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder, kCFBooleanTrue);
    }
    // The rate control made for conferencing and game streaming (macOS 11.3+):
    // every frame near its share of the bitrate instead of a smoothed average
    // that lets a scene change burst, no frame reordering, and an encoder that
    // returns each frame before taking the next. Not every codec and machine
    // has it; the session is made without it when it is refused.
    bool low_latency_rate_control = false;
    if (low_latency_) {
      if (__builtin_available(macOS 11.3, iOS 14.5, *)) {
        CFDictionarySetValue(specification.get(), kVTVideoEncoderSpecification_EnableLowLatencyRateControl, kCFBooleanTrue);
        low_latency_rate_control = true;
      }
    }
    // Chosen at creation: an unspecified 8-bit session first can make Main10 unavailable.
    OSType source_format = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    switch (input_format_.format) {
      case OM_FORMAT_P010:
      case OM_FORMAT_P012:
      case OM_FORMAT_P016: source_format = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange; break;
      case OM_FORMAT_YUV422P16: source_format = kCVPixelFormatType_422YpCbCr16BiPlanarVideoRange; break;
      case OM_FORMAT_YUV444P16: source_format = kCVPixelFormatType_444YpCbCr16BiPlanarVideoRange; break;
      case OM_FORMAT_B8G8R8A8: source_format = kCVPixelFormatType_32BGRA; break;
      default: break;
    }
    if (input_format_.color_range == OM_COLOR_RANGE_FULL) {
      if (source_format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) source_format = kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
      if (source_format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange) source_format = kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
    }
    CFPtr<CFNumberRef> source_number(CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &source_format));
    if (!source_number) return OM_COMMON_OUT_OF_MEMORY;
    const void* source_keys[] = {kCVPixelBufferPixelFormatTypeKey};
    const void* source_values[] = {source_number.get()};
    CFPtr<CFDictionaryRef> source_attributes(CFDictionaryCreate(kCFAllocatorDefault, source_keys,
                                                                source_values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
    if (!source_attributes) return OM_COMMON_OUT_OF_MEMORY;
    const auto create_session = [&](CFDictionaryRef encoder_specification) -> OSStatus {
      return VTCompressionSessionCreate(kCFAllocatorDefault,
                                        static_cast<int32_t>(width_),
                                        static_cast<int32_t>(height_),
                                        codecIdToVideoToolboxFormat(codec_id_, options.format.profile),
                                        encoder_specification,
                                        source_attributes.get(),
                                        nullptr,
                                        compressionCallback,
                                        &callback_context_,
                                        &session_);
    };
    OSStatus status = create_session(specification.get());
    if ((status != noErr || !session_) && low_latency_rate_control) {
      if (__builtin_available(macOS 11.3, iOS 14.5, *)) {
        CFDictionaryRemoveValue(specification.get(), kVTVideoEncoderSpecification_EnableLowLatencyRateControl);
      }
      if (session_) {
        CFRelease(session_);
        session_ = nullptr;
      }
      log(OM_CATEGORY_ENCODER, OM_LEVEL_INFO, "VideoToolbox: no low-latency rate control for this codec, using the regular one");
      status = create_session(specification.get());
    }
    if (status != noErr || !session_) {
      return OM_CODEC_OPEN_FAILED;
    }

    if (codec_id_ == OM_CODEC_H265) {
      bool is_high_bit_depth = (options.format.profile == OM_PROFILE_H265_MAIN_10 ||
                                options.format.profile == OM_PROFILE_H265_MAIN_4_2_2_10 ||
                                options.format.profile == OM_PROFILE_H265_MAIN_4_4_4_10 ||
                                options.format.profile == OM_PROFILE_H265_MAIN_12 ||
                                options.format.profile == OM_PROFILE_H265_MAIN_4_2_2_12 ||
                                options.format.profile == OM_PROFILE_H265_MAIN_4_4_4_12 ||
                                options.format.profile == OM_PROFILE_H265_REXT);
      if (options.video_format.format == OM_FORMAT_P010 ||
          options.video_format.format == OM_FORMAT_P012 ||
          options.video_format.format == OM_FORMAT_P016 ||
          options.video_format.format == OM_FORMAT_YUV422P16 ||
          options.video_format.format == OM_FORMAT_YUV444P16) {
        is_high_bit_depth = true;
      }
      if (is_high_bit_depth) {
        OSStatus err = VTSessionSetProperty(session_, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_HEVC_Main10_AutoLevel);
        if (err != noErr && !require_hardware) {
          // Some Intel Macs pick an 8-bit-only hardware component though software supports Main10.
          closeSession();
          CFPtr<CFMutableDictionaryRef> software(CFDictionaryCreateMutable(kCFAllocatorDefault, 1,
                                                                           &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
          if (!software) return OM_COMMON_OUT_OF_MEMORY;
          CFDictionarySetValue(software.get(), kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder, kCFBooleanFalse);
          err = create_session(software.get());
          if (err == noErr && session_) {
            err = VTSessionSetProperty(session_, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_HEVC_Main10_AutoLevel);
          }
          if (err == noErr) log(OM_CATEGORY_ENCODER, OM_LEVEL_INFO,
                                "HEVC Main10: using the system software encoder; native CVPixelBuffer input is preserved");
        }
        if (err != noErr) {
          log(OM_CATEGORY_ENCODER, OM_LEVEL_WARNING, std::format("HEVC Main10 is unavailable: {}", static_cast<int32_t>(err)));
          closeSession();
          return OM_CODEC_NOT_SUPPORTED;
        }
      }
    }

    // Real time is the shape of the session rather than a hint: the encoder
    // gives a frame back per frame instead of filling a pipeline first.
    VTSessionSetProperty(session_, kVTCompressionPropertyKey_RealTime,
                         options.extra.getBool("low_latency", false) ? kCFBooleanTrue : kCFBooleanFalse);

    if (options.extra.getBool("low_latency", false)) {
      VTSessionSetProperty(session_, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    }
    // gop_size, as the other encoders take it: the most frames between two key
    // frames. Without it VideoToolbox picks its own interval.
    if (const int64_t gop = options.extra.getInt64("gop_size", 0); gop > 0) {
      const int32_t frames = static_cast<int32_t>(std::min<int64_t>(gop, INT32_MAX));
      CFPtr<CFNumberRef> interval(CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &frames));
      if (interval) VTSessionSetProperty(session_, kVTCompressionPropertyKey_MaxKeyFrameInterval, interval.get());
    }
    CFStringRef primaries = nullptr;
    switch (input_format_.color_primaries) {
      case OM_PRIMARIES_BT709: primaries = kCVImageBufferColorPrimaries_ITU_R_709_2; break;
      case OM_PRIMARIES_BT2020: primaries = kCVImageBufferColorPrimaries_ITU_R_2020; break;
      case OM_PRIMARIES_SMPTE432: primaries = kCVImageBufferColorPrimaries_P3_D65; break;
      default: break;
    }
    if (primaries) VTSessionSetProperty(session_, kVTCompressionPropertyKey_ColorPrimaries, primaries);
    CFStringRef transfer = nullptr;
    switch (input_format_.transfer_char) {
      case OM_TRANSFER_BT709: transfer = kCVImageBufferTransferFunction_ITU_R_709_2; break;
      case OM_TRANSFER_SMPTE2084: transfer = kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ; break;
      case OM_TRANSFER_ARIB_STD_B67: transfer = kCVImageBufferTransferFunction_ITU_R_2100_HLG; break;
      case OM_TRANSFER_LINEAR: transfer = kCVImageBufferTransferFunction_Linear; break;
      case OM_TRANSFER_SRGB: transfer = kCVImageBufferTransferFunction_sRGB; break;
      default: break;
    }
    if (transfer) VTSessionSetProperty(session_, kVTCompressionPropertyKey_TransferFunction, transfer);
    CFStringRef matrix = nullptr;
    switch (input_format_.color_space) {
      case OM_COLOR_SPACE_BT709: matrix = kCVImageBufferYCbCrMatrix_ITU_R_709_2; break;
      case OM_COLOR_SPACE_BT2020: matrix = kCVImageBufferYCbCrMatrix_ITU_R_2020; break;
      case OM_COLOR_SPACE_BT601: matrix = kCVImageBufferYCbCrMatrix_ITU_R_601_4; break;
      default: break;
    }
    if (matrix) VTSessionSetProperty(session_, kVTCompressionPropertyKey_YCbCrMatrix, matrix);
    if (input_format_.mastering_display.has_value) {
      std::vector<uint8_t> bytes;
      const auto word = [&](uint16_t value) { bytes.push_back(value >> 8); bytes.push_back(value & 0xff); };
      const auto dword = [&](uint32_t value) { word(value >> 16); word(value & 0xffff); };
      for (const auto& primary : input_format_.mastering_display.display_primaries) {
        word(primary[0]);
        word(primary[1]);
      }
      for (uint16_t value : input_format_.mastering_display.white_point) word(value);
      dword(input_format_.mastering_display.max_display_mastering_luminance);
      dword(input_format_.mastering_display.min_display_mastering_luminance);
      CFPtr<CFDataRef> data(CFDataCreate(kCFAllocatorDefault, bytes.data(), bytes.size()));
      if (data) VTSessionSetProperty(session_, kVTCompressionPropertyKey_MasteringDisplayColorVolume, data.get());
    }
    if (input_format_.content_light_level.has_value) {
      const auto& light = input_format_.content_light_level;
      const uint8_t bytes[] = {uint8_t(light.max_content_light_level >> 8), uint8_t(light.max_content_light_level),
                               uint8_t(light.max_pic_average_light_level >> 8), uint8_t(light.max_pic_average_light_level)};
      CFPtr<CFDataRef> data(CFDataCreate(kCFAllocatorDefault, bytes, sizeof(bytes)));
      if (data) VTSessionSetProperty(session_, kVTCompressionPropertyKey_ContentLightLevelInfo, data.get());
    }

    // VideoToolbox only offers a side of the trade-off, so the scale collapses to it. macOS 11+.
    if (const auto preset = enc_preset::requested(options.extra)) {
      if (__builtin_available(macOS 11.0, *)) {
        VTSessionSetProperty(session_, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality,
                             *preset < enc_preset::kBalanced ? kCFBooleanTrue : kCFBooleanFalse);
      }
    }

    callback_context_.codec_id = codec_id_;
    callback_context_.timescale = timescale_;

    updateBitrate(options.rate_control);

    if (VTCompressionSessionPrepareToEncodeFrames(session_) != noErr) {
      closeSession();
      return OM_CODEC_OPEN_FAILED;
    }

    initialized_ = true;
    return OM_SUCCESS;
  }

  auto getInfo() -> EncodingInfo override {
    EncodingInfo info = {};
    std::vector<uint8_t> extra;
    {
      std::lock_guard<std::mutex> lock(callback_context_.mutex);
      extra = callback_context_.extradata;
    }
    if (extradata_.empty() && !extra.empty()) {
      extradata_ = std::move(extra);
    }
    info.extradata = extradata_;
    info.mastering_display = input_format_.mastering_display;
    info.content_light_level = input_format_.content_light_level;
    return info;
  }

  auto encode(const Frame& frame) -> Result<std::vector<Packet>, OMError> override {
    if (!initialized_ || !session_) {
      return Err(OM_COMMON_NOT_INITIALIZED);
    }

    if (finished_) return Err(OM_COMMON_NOT_INITIALIZED);
    {
      std::lock_guard<std::mutex> lock(callback_context_.mutex);
      if (callback_context_.error != OM_SUCCESS) return Err(callback_context_.error);
    }

    const auto* picture = std::get_if<Picture>(&frame.data);
    if (!picture || picture->width != width_ || picture->height != height_) {
      return Err(OM_CODEC_INVALID_PARAMS);
    }
    std::shared_ptr<HardwarePicture> hardware;
    if (const auto* value = std::get_if<std::shared_ptr<HardwarePicture>>(&picture->buffer)) {
      hardware = *value;
      if (!hardware || hardware->getType() != HWDeviceType::VIDEOTOOLBOX) return Err(OM_CODEC_INVALID_PARAMS);
    }

    OSType cv_format = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    if (picture->format == OM_FORMAT_NV12) {
      cv_format = (picture->color_range == OM_COLOR_RANGE_JPEG) ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    } else if (picture->format == OM_FORMAT_P010 || picture->format == OM_FORMAT_P012 || picture->format == OM_FORMAT_P016) {
      cv_format = (picture->color_range == OM_COLOR_RANGE_JPEG) ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
    } else if (picture->format == OM_FORMAT_YUV422P16) {
      cv_format = kCVPixelFormatType_422YpCbCr16BiPlanarVideoRange;
    } else if (picture->format == OM_FORMAT_YUV444P16) {
      cv_format = kCVPixelFormatType_444YpCbCr16BiPlanarVideoRange;
    } else if (picture->format == OM_FORMAT_B8G8R8A8) {
      cv_format = kCVPixelFormatType_32BGRA;
    } else {
      return Err(OM_CODEC_INVALID_PARAMS);
    }

    CVPixelBufferRef pixel_buffer = nullptr;
    OSStatus status = noErr;
    if (hardware) {
      pixel_buffer = static_cast<CVPixelBufferRef>(hardware->getPicture());
      if (!pixel_buffer || CVPixelBufferGetWidth(pixel_buffer) != width_ || CVPixelBufferGetHeight(pixel_buffer) != height_ || cvPixelFormatToOpenMedia(CVPixelBufferGetPixelFormatType(pixel_buffer)) != picture->format) {
        return Err(OM_CODEC_INVALID_PARAMS);
      }
      // Native input: no allocation, base-address lock, readback or plane copy.
      CVPixelBufferRetain(pixel_buffer);
    } else {
      const uint32_t expected_planes = picture->format == OM_FORMAT_B8G8R8A8                                                ? 1
                                       : (picture->format == OM_FORMAT_YUV422P16 || picture->format == OM_FORMAT_YUV444P16) ? 3
                                                                                                                            : 2;
      if (picture->planes.count != expected_planes) return Err(OM_CODEC_INVALID_PARAMS);
      for (uint32_t i = 0; i < expected_planes; ++i) {
        const auto dimensions = picture->getPlaneDimensions(i);
        const size_t row_bytes = size_t(dimensions.first) * getBytesPerPixel(picture->format, i);
        if (!picture->planes.data[i] || picture->planes.linesize[i] < row_bytes) return Err(OM_CODEC_INVALID_PARAMS);
      }
      status = CVPixelBufferCreate(kCFAllocatorDefault,
                                   picture->width,
                                   picture->height,
                                   cv_format,
                                   nullptr,
                                   &pixel_buffer);
      if (status != noErr || !pixel_buffer) {
        return Err(OM_CODEC_ENCODE_FAILED);
      }

      if (CVPixelBufferLockBaseAddress(pixel_buffer, 0) != kCVReturnSuccess) {
        CFRelease(pixel_buffer);
        return Err(OM_CODEC_ENCODE_FAILED);
      }
      if (picture->format == OM_FORMAT_YUV422P16 || picture->format == OM_FORMAT_YUV444P16) {
        // Plane 0: Y
        uint8_t* dst_y = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 0));
        size_t dst_stride_y = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0);
        auto dims_y = picture->getPlaneDimensions(0);
        copyPlaneWithStride(dst_y, dst_stride_y, picture->planes.data[0], picture->planes.linesize[0], dims_y.first * 2, dims_y.second);

        // Plane 1: Interleaved CbCr
        uint8_t* dst_uv = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 1));
        size_t dst_stride_uv = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1);
        auto dims_uv = picture->getPlaneDimensions(1); // width/height of chroma plane

        for (size_t y = 0; y < dims_uv.second; ++y) {
          uint16_t* dst_row = reinterpret_cast<uint16_t*>(dst_uv + y * dst_stride_uv);
          const uint16_t* src_u_row = reinterpret_cast<const uint16_t*>(picture->planes.data[1] + y * picture->planes.linesize[1]);
          const uint16_t* src_v_row = reinterpret_cast<const uint16_t*>(picture->planes.data[2] + y * picture->planes.linesize[2]);
          for (size_t x = 0; x < dims_uv.first; ++x) {
            dst_row[2 * x] = src_u_row[x];
            dst_row[2 * x + 1] = src_v_row[x];
          }
        }
      } else if (picture->format == OM_FORMAT_B8G8R8A8) {
        copyPlaneWithStride(static_cast<uint8_t*>(CVPixelBufferGetBaseAddress(pixel_buffer)),
                            CVPixelBufferGetBytesPerRow(pixel_buffer), picture->planes.data[0], picture->planes.linesize[0],
                            picture->width * 4, picture->height);
      } else {
        for (uint32_t i = 0; i < picture->planes.count && i < 2; ++i) {
          uint8_t* dst = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, i));
          size_t dst_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, i);
          auto dims = picture->getPlaneDimensions(i);
          size_t bpp = getBytesPerPixel(picture->format, i);
          copyPlaneWithStride(dst, dst_stride, picture->planes.data[i], picture->planes.linesize[i], dims.first * bpp, dims.second);
        }
      }
      CVPixelBufferUnlockBaseAddress(pixel_buffer, 0);
    }

    CMTime pts = CMTimeMake(frame.pts, timescale_);

    std::vector<Packet> packets;
    CFMutableDictionaryRef frame_properties = nullptr;
    if (force_keyframe_) {
      frame_properties = CFDictionaryCreateMutable(kCFAllocatorDefault, 1,
                                                   &kCFTypeDictionaryKeyCallBacks,
                                                   &kCFTypeDictionaryValueCallBacks);
      if (!frame_properties) {
        CFRelease(pixel_buffer);
        return Err(OM_COMMON_OUT_OF_MEMORY);
      }
      CFDictionarySetValue(frame_properties, kVTEncodeFrameOptionKey_ForceKeyFrame, kCFBooleanTrue);
    }
    uintptr_t source_id = 0;
    if (hardware) {
      source_id = next_source_id_++;
      std::lock_guard<std::mutex> lock(callback_context_.mutex);
      callback_context_.in_flight.emplace(source_id, hardware);
    }
    status = VTCompressionSessionEncodeFrame(session_, pixel_buffer, pts, kCMTimeInvalid,
                                             frame_properties, reinterpret_cast<void*>(source_id), nullptr);
    if (frame_properties) CFRelease(frame_properties);
    CFRelease(pixel_buffer);

    if (status != noErr) {
      std::lock_guard<std::mutex> lock(callback_context_.mutex);
      callback_context_.in_flight.erase(source_id);
      return Err(OM_CODEC_ENCODE_FAILED);
    }
    force_keyframe_ = false;
    ++submitted_;

    {
      std::unique_lock<std::mutex> lock(callback_context_.mutex);
      // VideoToolbox calls back on a thread of its own. A low-latency caller
      // wants this frame's packet now, not with the next frame -- which, on a
      // still screen, may never come. Bounded, so a stuck encoder costs a
      // frame rather than the caller.
      if (low_latency_) {
        callback_context_.completed_changed.wait_for(lock, std::chrono::milliseconds(200), [&] {
          return callback_context_.completed >= submitted_;
        });
      }
      packets = std::move(callback_context_.packets);
      callback_context_.packets.clear();
      if (callback_context_.error != OM_SUCCESS) return Err(callback_context_.error);
    }

    std::vector<uint8_t> extra;
    {
      std::lock_guard<std::mutex> lock(callback_context_.mutex);
      extra = callback_context_.extradata;
    }
    if (extradata_.empty() && !extra.empty()) {
      extradata_ = std::move(extra);
    }

    return Ok(std::move(packets));
  }

  auto finish() -> Result<std::vector<Packet>, OMError> override {
    if (!initialized_ || !session_) return Err(OM_COMMON_NOT_INITIALIZED);
    if (!finished_ && VTCompressionSessionCompleteFrames(session_, kCMTimeInvalid) != noErr) {
      return Err(OM_CODEC_ENCODE_FAILED);
    }
    finished_ = true;
    std::lock_guard<std::mutex> lock(callback_context_.mutex);
    callback_context_.in_flight.clear();
    if (callback_context_.error != OM_SUCCESS) return Err(callback_context_.error);
    auto packets = std::move(callback_context_.packets);
    callback_context_.packets.clear();
    return Ok(std::move(packets));
  }

  auto updateBitrate(const RateControlParams& rc) -> OMError override {
    if (!session_) return OM_COMMON_NOT_INITIALIZED;

    int64_t target_bitrate = 0;
    int64_t max_bitrate = 0;
    int64_t vbv_bits = 0;

    switch (rc.getMode()) {
      case RateControlMode::CBR: {
        const auto& bitrate = std::get<CbrParams>(rc.params).bitrate;
        target_bitrate = bitrate.target_bitrate;
        max_bitrate = bitrate.max_bitrate.value_or(target_bitrate);
        if (bitrate.vbv) vbv_bits = bitrate.vbv->buffer_size;
        break;
      }
      case RateControlMode::VBR: {
        const auto& bitrate = std::get<VbrParams>(rc.params).bitrate;
        target_bitrate = bitrate.target_bitrate;
        max_bitrate = bitrate.max_bitrate.value_or(target_bitrate * 2);
        if (bitrate.vbv) vbv_bits = bitrate.vbv->buffer_size;
        break;
      }
      case RateControlMode::ABR:
        target_bitrate = std::get<AbrParams>(rc.params).target_bitrate;
        break;
      default:
        break;
    }

    if (target_bitrate > 0) {
      CFNumberRef br = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &target_bitrate);
      VTSessionSetProperty(session_, kVTCompressionPropertyKey_AverageBitRate, br);
      CFRelease(br);
    }

    if (max_bitrate > 0) {
      // Pairs of (bytes, seconds): the peak over a second, and, when the caller
      // sized a VBV, the buffer over the time it takes to drain at the peak --
      // VideoToolbox's way of saying how much one burst may hold.
      int64_t bytes_per_second = max_bitrate / 8;
      double one = 1.0;
      int64_t vbv_bytes = vbv_bits / 8;
      double vbv_seconds = static_cast<double>(vbv_bits) / static_cast<double>(max_bitrate);
      CFPtr<CFNumberRef> second_bytes(CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &bytes_per_second));
      CFPtr<CFNumberRef> second(CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &one));
      CFPtr<CFNumberRef> window_bytes(CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &vbv_bytes));
      CFPtr<CFNumberRef> window(CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &vbv_seconds));
      const void* values[] = {second_bytes.get(), second.get(), window_bytes.get(), window.get()};
      const CFIndex count = vbv_bytes > 0 && vbv_seconds < 1.0 ? 4 : 2;
      CFPtr<CFArrayRef> limits(CFArrayCreate(kCFAllocatorDefault, values, count, &kCFTypeArrayCallBacks));
      if (limits) VTSessionSetProperty(session_, kVTCompressionPropertyKey_DataRateLimits, limits.get());
    }

    return OM_SUCCESS;
  }

  auto requestKeyframe() -> OMError override {
    if (!initialized_ || !session_) return OM_COMMON_NOT_INITIALIZED;
    force_keyframe_ = true;
    return OM_SUCCESS;
  }

private:
  void closeSession() {
    initialized_ = false;
    if (session_) {
      VTCompressionSessionCompleteFrames(session_, kCMTimeInvalid);
      VTCompressionSessionInvalidate(session_);
      CFRelease(session_);
      session_ = nullptr;
    }
    extradata_.clear();
    std::lock_guard<std::mutex> lock(callback_context_.mutex);
    callback_context_.extradata.clear();
    callback_context_.packets.clear();
    callback_context_.in_flight.clear();
    callback_context_.error = OM_SUCCESS;
    // CompleteFrames above has called back for everything submitted.
    callback_context_.completed = 0;
    submitted_ = 0;
  }

  OMCodecId codec_id_;
  VTCompressionSessionRef session_ = nullptr;
  EncoderCallbackContext callback_context_;
  std::vector<uint8_t> extradata_;
  VideoFormat input_format_ = {};
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  int32_t timescale_ = kDefaultTimeScale;
  bool initialized_ = false;
  bool force_keyframe_ = false;
  bool finished_ = false;
  bool low_latency_ = false;
  uint64_t submitted_ = 0; // Frames handed to VideoToolbox; see EncoderCallbackContext::completed.
  uintptr_t next_source_id_ = 1;
};

auto createVideoToolboxDecoder(OMCodecId codec_id) -> std::unique_ptr<Decoder> {
  return std::make_unique<VideoToolboxDecoder>(codec_id);
}

auto createVideoToolboxEncoder(OMCodecId codec_id) -> std::unique_ptr<Encoder> {
  return std::make_unique<VideoToolboxEncoder>(codec_id);
}

} // namespace

const CodecDescriptor CODEC_VIDEOTOOLBOX_H263 = {
    .codec_id = OM_CODEC_H263,
    .type = OM_MEDIA_VIDEO,
    .name = "videotoolbox_h263",
    .long_name = "H.263 (VideoToolbox)",
    .vendor = "Apple",
    .flags = HARDWARE,
    .caps = CodecCaps {.video = VideoCodecCaps {.pix_fmts = {OM_FORMAT_NV12}}},
    .decoder_factory = [] { return createVideoToolboxDecoder(OM_CODEC_H263); },
};

const CodecDescriptor CODEC_VIDEOTOOLBOX_H264 = {
    .codec_id = OM_CODEC_H264,
    .type = OM_MEDIA_VIDEO,
    .name = "videotoolbox_h264",
    .long_name = "H.264 / AVC (VideoToolbox)",
    .vendor = "Apple",
    .flags = HARDWARE,
    .caps = CodecCaps {
        .profiles = {OM_PROFILE_H264_BASELINE,
                     OM_PROFILE_H264_CONSTRAINED_BASELINE,
                     OM_PROFILE_H264_MAIN,
                     OM_PROFILE_H264_EXTENDED,
                     OM_PROFILE_H264_HIGH},
        .video = VideoCodecCaps {.pix_fmts = {OM_FORMAT_NV12}},
    },
    .decoder_factory = [] { return createVideoToolboxDecoder(OM_CODEC_H264); },
    .encoder_factory = [] { return createVideoToolboxEncoder(OM_CODEC_H264); },
};

const CodecDescriptor CODEC_VIDEOTOOLBOX_H265 = {
    .codec_id = OM_CODEC_H265,
    .type = OM_MEDIA_VIDEO,
    .name = "videotoolbox_hevc",
    .long_name = "H.265 / HEVC (VideoToolbox)",
    .vendor = "Apple",
    .flags = HARDWARE,
    .caps = CodecCaps {
        .profiles = {OM_PROFILE_H265_MAIN,
                     OM_PROFILE_H265_MAIN_10,
                     OM_PROFILE_H265_MAIN_STILL_PICTURE,
                     OM_PROFILE_H265_REXT},
        .video = VideoCodecCaps {.pix_fmts = {OM_FORMAT_NV12, OM_FORMAT_P010, OM_FORMAT_P012, OM_FORMAT_P016}},
    },
    .decoder_factory = [] { return createVideoToolboxDecoder(OM_CODEC_H265); },
    .encoder_factory = [] { return createVideoToolboxEncoder(OM_CODEC_H265); },
};

const CodecDescriptor CODEC_VIDEOTOOLBOX_MPEG2 = {
    .codec_id = OM_CODEC_MPEG2,
    .type = OM_MEDIA_VIDEO,
    .name = "videotoolbox_mpeg2",
    .long_name = "MPEG-2 Video (VideoToolbox)",
    .vendor = "Apple",
    .flags = HARDWARE,
    .caps = CodecCaps {.video = VideoCodecCaps {.pix_fmts = {OM_FORMAT_NV12}}},
    .decoder_factory = [] { return createVideoToolboxDecoder(OM_CODEC_MPEG2); },
};

const CodecDescriptor CODEC_VIDEOTOOLBOX_MPEG4 = {
    .codec_id = OM_CODEC_MPEG4,
    .type = OM_MEDIA_VIDEO,
    .name = "videotoolbox_mpeg4",
    .long_name = "MPEG-4 Part 2 Video (VideoToolbox)",
    .vendor = "Apple",
    .flags = HARDWARE,
    .caps = CodecCaps {.video = VideoCodecCaps {.pix_fmts = {OM_FORMAT_NV12}}},
    .decoder_factory = [] { return createVideoToolboxDecoder(OM_CODEC_MPEG4); },
};

const CodecDescriptor CODEC_VIDEOTOOLBOX_AV1 = {
    .codec_id = OM_CODEC_AV1,
    .type = OM_MEDIA_VIDEO,
    .name = "videotoolbox_av1",
    .long_name = "AV1 (VideoToolbox)",
    .vendor = "Apple",
    .flags = HARDWARE,
    .caps = CodecCaps {
        .profiles = {OM_PROFILE_AV1_MAIN, OM_PROFILE_AV1_HIGH, OM_PROFILE_AV1_PROFESSIONAL},
        .video = VideoCodecCaps {.pix_fmts = {OM_FORMAT_NV12, OM_FORMAT_P010, OM_FORMAT_P012, OM_FORMAT_P016}},
    },
    .decoder_factory = [] { return createVideoToolboxDecoder(OM_CODEC_AV1); },
};

const CodecDescriptor CODEC_VIDEOTOOLBOX_PRORES = {
    .codec_id = OM_CODEC_PRORES,
    .type = OM_MEDIA_VIDEO,
    .name = "videotoolbox_prores",
    .long_name = "Apple ProRes (VideoToolbox)",
    .vendor = "Apple",
    .flags = HARDWARE,
    .caps = CodecCaps {
        .profiles = {OM_PROFILE_PRORES_PROXY,
                     OM_PROFILE_PRORES_LT,
                     OM_PROFILE_PRORES_STANDARD,
                     OM_PROFILE_PRORES_HQ,
                     OM_PROFILE_PRORES_4444,
                     OM_PROFILE_PRORES_XQ},
        .video = VideoCodecCaps {.pix_fmts = {OM_FORMAT_NV12}},
    },
    .decoder_factory = [] { return createVideoToolboxDecoder(OM_CODEC_PRORES); },
    .encoder_factory = [] { return createVideoToolboxEncoder(OM_CODEC_PRORES); },
};

} // namespace openmedia
