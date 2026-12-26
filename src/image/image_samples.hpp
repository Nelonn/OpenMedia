#pragma once

// What the still-image codecs of the film and VFX formats (DPX, Cineon, EXR, PNM, PFM, TIFF,
// TGA and BMP writing) share: half floats, the RGBA pictures a decoder hands out (the file's own
// depth, or what the caller asked for with IMAGE_DEC_PIXEL_FORMAT), reading an encoder's input
// picture whatever its format, and the encoder settings of codec_extra.hpp.
//
// Decoders turn their file's samples into rows of float RGBA (integer codes divided by their
// largest code, floats as they are, alpha 1 where the file has none) and store each row with
// storeRow(); encoders read rows back with loadRow() and quantise them to their own samples.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <openmedia/codec_extra.hpp>
#include <openmedia/dictionary.hpp>
#include <openmedia/video.hpp>
#include <optional>
#include <string>
#include <vector>

namespace openmedia::image {

// ---- Half floats ---------------------------------------------------------------------------------

inline auto halfToFloat(uint16_t h) -> float {
  const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
  uint32_t exponent = (h >> 10) & 0x1Fu;
  uint32_t mantissa = h & 0x3FFu;
  uint32_t bits;
  if (exponent == 0) {
    if (mantissa == 0) {
      bits = sign;
    } else {
      // Subnormal: normalise it.
      exponent = 127 - 15 + 1;
      while ((mantissa & 0x400u) == 0) {
        mantissa <<= 1;
        --exponent;
      }
      mantissa &= 0x3FFu;
      bits = sign | (exponent << 23) | (mantissa << 13);
    }
  } else if (exponent == 0x1F) {
    bits = sign | 0x7F800000u | (mantissa << 13); // infinity, NaN (payload kept)
  } else {
    bits = sign | ((exponent + 127 - 15) << 23) | (mantissa << 13);
  }
  float out;
  std::memcpy(&out, &bits, sizeof out);
  return out;
}

// Rounded to nearest, ties to even; too large becomes infinity, NaN stays NaN.
inline auto floatToHalf(float value) -> uint16_t {
  uint32_t bits;
  std::memcpy(&bits, &value, sizeof bits);
  const uint16_t sign = static_cast<uint16_t>((bits >> 16) & 0x8000u);
  const uint32_t abs = bits & 0x7FFFFFFFu;
  if (abs >= 0x7F800000u) {
    return static_cast<uint16_t>(sign | 0x7C00u | (abs > 0x7F800000u ? 0x200u | ((abs >> 13) & 0x3FFu) : 0u));
  }
  if (abs >= 0x477FF000u) return static_cast<uint16_t>(sign | 0x7C00u); // rounds past 65504
  if (abs < 0x38800000u) {
    // Subnormal half (or zero): shift the mantissa, with its implicit bit, into place.
    if (abs < 0x33000000u) return sign; // below half the smallest subnormal
    const uint32_t exponent = abs >> 23;
    const uint32_t mantissa = (abs & 0x7FFFFFu) | 0x800000u;
    const uint32_t shift = 126 - exponent; // 14 .. 24
    uint32_t half = mantissa >> shift;
    const uint32_t rest = mantissa & ((1u << shift) - 1u);
    const uint32_t halfway = 1u << (shift - 1);
    if (rest > halfway || (rest == halfway && (half & 1u) != 0)) ++half;
    return static_cast<uint16_t>(sign | half);
  }
  uint32_t half = ((abs >> 13) - ((127 - 15) << 10));
  const uint32_t rest = abs & 0x1FFFu;
  if (rest > 0x1000u || (rest == 0x1000u && (half & 1u) != 0)) ++half;
  return static_cast<uint16_t>(sign | half);
}

// ---- Decoders: the picture handed out -------------------------------------------------------------

inline auto isRgbaOutput(OMPixelFormat format) -> bool {
  return format == OM_FORMAT_R8G8B8A8 || format == OM_FORMAT_RGBA64 || format == OM_FORMAT_RGBA_F16 ||
         format == OM_FORMAT_RGBA_F32;
}

// The format to decode into: what the caller asked for (IMAGE_DEC_PIXEL_FORMAT) when it is one of
// the four RGBA formats, else `native` -- the file's own depth (nativeFormat()).
inline auto outputFormat(const Dictionary& extra, OMPixelFormat native) -> OMPixelFormat {
  if (extra.contains(IMAGE_DEC_PIXEL_FORMAT)) {
    const auto asked = static_cast<OMPixelFormat>(static_cast<uint32_t>(extra.getInt32(IMAGE_DEC_PIXEL_FORMAT)));
    if (isRgbaOutput(asked)) return asked;
  }
  return native;
}

// The RGBA format that holds a file's samples without loss: 8-bit integers R8G8B8A8, up to 16-bit
// integers RGBA64, halves RGBA_F16, 32-bit floats (and integers deeper than 16 bits) RGBA_F32.
inline auto nativeFormat(int bit_depth, bool floating_point) -> OMPixelFormat {
  if (floating_point) return bit_depth <= 16 ? OM_FORMAT_RGBA_F16 : OM_FORMAT_RGBA_F32;
  if (bit_depth <= 8) return OM_FORMAT_R8G8B8A8;
  if (bit_depth <= 16) return OM_FORMAT_RGBA64;
  return OM_FORMAT_RGBA_F32;
}

inline auto quantize(float v, float max) -> uint32_t {
  if (!(v > 0.0f)) return 0; // NaN too
  if (v >= 1.0f) return static_cast<uint32_t>(max);
  return static_cast<uint32_t>(v * max + 0.5f);
}

// One row of float RGBA (width * 4 values) into a row of an RGBA picture of `format`.
inline void storeRow(OMPixelFormat format, uint8_t* dst, const float* rgba, uint32_t width) {
  const size_t n = static_cast<size_t>(width) * 4;
  switch (format) {
    case OM_FORMAT_R8G8B8A8:
      for (size_t i = 0; i < n; ++i) dst[i] = static_cast<uint8_t>(quantize(rgba[i], 255.0f));
      break;
    case OM_FORMAT_RGBA64:
      for (size_t i = 0; i < n; ++i) {
        const auto v = static_cast<uint16_t>(quantize(rgba[i], 65535.0f));
        std::memcpy(dst + i * 2, &v, 2);
      }
      break;
    case OM_FORMAT_RGBA_F16:
      for (size_t i = 0; i < n; ++i) {
        const uint16_t v = floatToHalf(rgba[i]);
        std::memcpy(dst + i * 2, &v, 2);
      }
      break;
    case OM_FORMAT_RGBA_F32:
      std::memcpy(dst, rgba, n * sizeof(float));
      break;
    default:
      break;
  }
}

// A picture a decoder fills row by row: rows of float RGBA in, stored as `format`.
class RgbaPictureWriter {
public:
  RgbaPictureWriter(OMPixelFormat format, uint32_t width, uint32_t height)
      : picture_(format, width, height), row_(static_cast<size_t>(width) * 4, 0.0f) {}

  // The row to fill (width * 4 floats), then store(y).
  auto row() -> float* { return row_.data(); }
  void store(uint32_t y) {
    storeRow(picture_.format, picture_.planes.data[0] + static_cast<size_t>(y) * picture_.planes.linesize[0], row_.data(),
             picture_.width);
  }
  auto picture() -> Picture& { return picture_; }

private:
  Picture picture_;
  std::vector<float> row_;
};

// ---- Encoders: the picture taken in ---------------------------------------------------------------

inline auto canLoad(OMPixelFormat format) -> bool {
  switch (format) {
    case OM_FORMAT_R8G8B8A8:
    case OM_FORMAT_B8G8R8A8:
    case OM_FORMAT_RGBA64:
    case OM_FORMAT_RGBA_F16:
    case OM_FORMAT_RGBA_F32:
    case OM_FORMAT_GRAY8:
    case OM_FORMAT_GRAY16:
      return true;
    default:
      return false;
  }
}

inline auto isGray(OMPixelFormat format) -> bool {
  return format == OM_FORMAT_GRAY8 || format == OM_FORMAT_GRAY16;
}

// Row y of an input picture as float RGBA (width * 4 values): integers divided by their largest
// code, floats as they are; grey fills R = G = B with alpha 1.
inline void loadRow(const Picture& pic, uint32_t y, float* rgba) {
  const uint8_t* src = pic.planes.data[0] + static_cast<size_t>(y) * pic.planes.linesize[0];
  const uint32_t w = pic.width;
  switch (pic.format) {
    case OM_FORMAT_R8G8B8A8:
      for (size_t i = 0; i < static_cast<size_t>(w) * 4; ++i) rgba[i] = static_cast<float>(src[i]) / 255.0f;
      break;
    case OM_FORMAT_B8G8R8A8:
      for (uint32_t x = 0; x < w; ++x) {
        rgba[x * 4 + 0] = static_cast<float>(src[x * 4 + 2]) / 255.0f;
        rgba[x * 4 + 1] = static_cast<float>(src[x * 4 + 1]) / 255.0f;
        rgba[x * 4 + 2] = static_cast<float>(src[x * 4 + 0]) / 255.0f;
        rgba[x * 4 + 3] = static_cast<float>(src[x * 4 + 3]) / 255.0f;
      }
      break;
    case OM_FORMAT_RGBA64:
      for (size_t i = 0; i < static_cast<size_t>(w) * 4; ++i) {
        uint16_t v;
        std::memcpy(&v, src + i * 2, 2);
        rgba[i] = static_cast<float>(v) / 65535.0f;
      }
      break;
    case OM_FORMAT_RGBA_F16:
      for (size_t i = 0; i < static_cast<size_t>(w) * 4; ++i) {
        uint16_t v;
        std::memcpy(&v, src + i * 2, 2);
        rgba[i] = halfToFloat(v);
      }
      break;
    case OM_FORMAT_RGBA_F32:
      std::memcpy(rgba, src, static_cast<size_t>(w) * 4 * sizeof(float));
      break;
    case OM_FORMAT_GRAY8:
      for (uint32_t x = 0; x < w; ++x) {
        const float v = static_cast<float>(src[x]) / 255.0f;
        rgba[x * 4 + 0] = rgba[x * 4 + 1] = rgba[x * 4 + 2] = v;
        rgba[x * 4 + 3] = 1.0f;
      }
      break;
    case OM_FORMAT_GRAY16:
      for (uint32_t x = 0; x < w; ++x) {
        uint16_t s;
        std::memcpy(&s, src + static_cast<size_t>(x) * 2, 2);
        const float v = static_cast<float>(s) / 65535.0f;
        rgba[x * 4 + 0] = rgba[x * 4 + 1] = rgba[x * 4 + 2] = v;
        rgba[x * 4 + 3] = 1.0f;
      }
      break;
    default:
      std::fill(rgba, rgba + static_cast<size_t>(w) * 4, 0.0f);
      break;
  }
}

// Rec. 709 luma of linear-or-not RGB, what a grey file stores.
inline auto luma709(float r, float g, float b) -> float {
  return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

// Whether some pixel is not opaque (alpha below one code of its format).
inline auto hasTransparency(const Picture& pic) -> bool {
  if (isGray(pic.format)) return false;
  std::vector<float> row(static_cast<size_t>(pic.width) * 4);
  for (uint32_t y = 0; y < pic.height; ++y) {
    loadRow(pic, y, row.data());
    for (uint32_t x = 0; x < pic.width; ++x) {
      if (row[x * 4 + 3] < 1.0f) return true;
    }
  }
  return false;
}

// What an encoder was asked for (codec_extra.hpp), with its format's defaults filled in by the
// encoder itself.
struct EncodeSettings {
  int channels = 0;           // IMAGE_ENC_CHANNELS; 0: absent
  int bit_depth = 0;          // IMAGE_ENC_BIT_DEPTH; 0: absent
  bool floating_point = false; // IMAGE_ENC_FLOAT
  bool compress = true;       // IMAGE_ENC_COMPRESS
  std::optional<bool> big_endian; // IMAGE_ENC_BIG_ENDIAN
};

inline auto readEncodeSettings(const Dictionary& extra) -> EncodeSettings {
  EncodeSettings s;
  s.channels = extra.getInt32(IMAGE_ENC_CHANNELS, 0);
  s.bit_depth = extra.getInt32(IMAGE_ENC_BIT_DEPTH, 0);
  s.floating_point = extra.getBool(IMAGE_ENC_FLOAT, false);
  s.compress = extra.getBool(IMAGE_ENC_COMPRESS, true);
  if (extra.contains(IMAGE_ENC_BIG_ENDIAN)) s.big_endian = extra.getBool(IMAGE_ENC_BIG_ENDIAN, false);
  return s;
}

// The channel count to store: the asked one when the format has it (`allowed` lists them, in
// order of preference), else the nearest allowed one; absent, 4 (or 2) when the format keeps
// alpha and the picture has transparency, 1 for a grey picture where grey is allowed, else 3.
inline auto resolveChannels(int asked, const Picture& pic, std::initializer_list<int> allowed) -> int {
  const auto has = [&](int c) { return std::find(allowed.begin(), allowed.end(), c) != allowed.end(); };
  if (asked > 0) {
    if (has(asked)) return asked;
    // Nearest: drop alpha first, then colour.
    if (asked == 4 && has(3)) return 3;
    if (asked == 2 && has(1)) return 1;
    if (asked == 2 && has(4)) return 4;
    if (asked == 1 && has(3)) return 3;
    if (asked == 3 && has(4)) return 4;
    return *allowed.begin();
  }
  if (isGray(pic.format) && has(1)) return 1;
  const bool alpha = (has(4) || has(2)) && hasTransparency(pic);
  if (alpha && has(4)) return 4;
  if (alpha && has(2) && !has(3)) return 2;
  return has(3) ? 3 : *allowed.begin();
}

// The string attributes of an EncoderOptions::extra / Track::metadata dictionary under `key`,
// empty when absent or not a string.
inline auto stringOf(const Dictionary& dict, const Key& key) -> std::string {
  const Value* v = dict.get(key);
  if (v == nullptr) return {};
  const auto s = v->getString();
  return s ? std::string(*s) : std::string();
}

} // namespace openmedia::image
