#pragma once

// OpenEXR, as OpenMedia reads and writes it without the OpenEXR library: single-part scanline
// files (NONE, RLE, ZIPS and ZIP compression) both ways, and single-part tiled files (level 0 of
// any level mode) for reading; half, float and uint channels. What the demuxer, the decoder and
// the encoder share: the header, the byte-level predictor of the RLE and ZIP schemes, RLE itself.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <openmedia/dictionary.hpp>
#include <openmedia/format_api.hpp>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace openmedia {

auto createEXRMuxer() -> std::unique_ptr<Muxer>;

namespace exr {

constexpr uint32_t MAGIC = 20000630; // bytes 76 2F 31 01
constexpr uint32_t TILED_FLAG = 0x200;
constexpr uint32_t LONG_NAMES_FLAG = 0x400;
constexpr uint32_t DEEP_FLAG = 0x800;
constexpr uint32_t MULTIPART_FLAG = 0x1000;

enum PixelType : int32_t { UINT = 0, HALF = 1, FLOAT = 2 };
enum Compression : int32_t { NONE = 0, RLE = 1, ZIPS = 2, ZIP = 3 };

struct Channel {
  std::string name;
  PixelType type = HALF;
  int target = -1; // 0..3 for R, G, B, A; 4 for Y; -1 unused
};

struct Header {
  uint32_t version = 0;
  std::vector<Channel> channels; // in file order (sorted by name)
  int compression = -1;
  int32_t data_window[4] = {0, 0, -1, -1}; // xMin, yMin, xMax, yMax
  bool have_data_window = false;
  int line_order = 0;
  bool tiled = false;
  uint32_t tile_width = 0, tile_height = 0;
  int level_mode = 0; // 0 one level, 1 mipmap, 2 ripmap
  int rounding_mode = 0;
  bool have_chromaticities = false;
  float chromaticities[8] = {};
  std::vector<std::pair<std::string, std::string>> strings; // string attributes, in file order
  size_t header_end = 0;                                    // where the offset table starts

  auto width() const -> int64_t { return static_cast<int64_t>(data_window[2]) - data_window[0] + 1; }
  auto height() const -> int64_t { return static_cast<int64_t>(data_window[3]) - data_window[1] + 1; }
};

inline auto pixelSize(PixelType t) -> size_t { return t == HALF ? 2 : 4; }

inline auto linesPerBlock(int compression) -> int { return compression == ZIP ? 16 : 1; }

inline auto compressionName(int c) -> const char* {
  static const char* names[] = {"none", "rle", "zips", "zip", "piz", "pxr24", "b44", "b44a", "dwaa", "dwab"};
  return c >= 0 && c < 10 ? names[c] : "unknown";
}

inline auto targetFor(const std::string& name) -> int {
  const auto dot = name.rfind('.');
  const std::string base = dot == std::string::npos ? name : name.substr(dot + 1);
  if (base == "R" || base == "r" || base == "red") return 0;
  if (base == "G" || base == "g" || base == "green") return 1;
  if (base == "B" || base == "b" || base == "blue") return 2;
  if (base == "A" || base == "a" || base == "alpha") return 3;
  if (base == "Y" || base == "y") return 4;
  return -1;
}

// Little-endian reads that stay inside the data and remember running past it.
class Reader {
public:
  explicit Reader(std::span<const uint8_t> data) : data_(data) {}

  auto ok() const -> bool { return ok_; }
  auto position() const -> size_t { return pos_; }
  auto remaining() const -> size_t { return pos_ <= data_.size() ? data_.size() - pos_ : 0; }
  void seek(size_t at) {
    if (at > data_.size()) ok_ = false;
    pos_ = at;
  }
  void skip(size_t n) { seek(pos_ + n); }

  auto u8() -> uint8_t {
    if (remaining() < 1) return fail<uint8_t>();
    return data_[pos_++];
  }
  auto u32() -> uint32_t {
    if (remaining() < 4) return fail<uint32_t>();
    const uint32_t v = static_cast<uint32_t>(data_[pos_]) | (static_cast<uint32_t>(data_[pos_ + 1]) << 8) |
                       (static_cast<uint32_t>(data_[pos_ + 2]) << 16) | (static_cast<uint32_t>(data_[pos_ + 3]) << 24);
    pos_ += 4;
    return v;
  }
  auto i32() -> int32_t { return static_cast<int32_t>(u32()); }
  auto u64() -> uint64_t {
    const uint64_t lo = u32();
    const uint64_t hi = u32();
    return lo | (hi << 32);
  }
  auto f32() -> float {
    const uint32_t bits = u32();
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
  }
  auto cString() -> std::string {
    std::string s;
    while (pos_ < data_.size() && data_[pos_] != 0) s.push_back(static_cast<char>(data_[pos_++]));
    if (pos_ >= data_.size()) {
      ok_ = false;
      return {};
    }
    ++pos_;
    return s;
  }

private:
  template <class T>
  auto fail() -> T {
    ok_ = false;
    pos_ = data_.size() + 1;
    return T {};
  }

  std::span<const uint8_t> data_;
  size_t pos_ = 0;
  bool ok_ = true;
};

// Reads the magic, version and header attributes. False with `error` for what is not a readable
// single-part image (multi-part, deep, bad header).
inline auto parseHeader(std::span<const uint8_t> data, Header& h, std::string& error) -> bool {
  Reader r(data);
  if (r.u32() != MAGIC) {
    error = "not an OpenEXR file";
    return false;
  }
  h.version = r.u32();
  if (!r.ok()) {
    error = "header truncated";
    return false;
  }
  if ((h.version & 0xFF) != 2) {
    error = "unsupported version " + std::to_string(h.version & 0xFF);
    return false;
  }
  if ((h.version & MULTIPART_FLAG) != 0) {
    error = "multi-part files are not supported";
    return false;
  }
  if ((h.version & DEEP_FLAG) != 0) {
    error = "deep images are not supported";
    return false;
  }
  h.tiled = (h.version & TILED_FLAG) != 0;
  bool have_tiles = false;
  for (;;) {
    const std::string name = r.cString();
    if (!r.ok()) {
      error = "header truncated";
      return false;
    }
    if (name.empty()) break;
    const std::string type = r.cString();
    const int32_t size = r.i32();
    if (!r.ok() || size < 0 || static_cast<size_t>(size) > r.remaining()) {
      error = "header truncated";
      return false;
    }
    const size_t start = r.position();
    const size_t end = start + static_cast<size_t>(size);
    if (type == "chlist") {
      while (r.position() < end) {
        const std::string channel = r.cString();
        if (channel.empty() || !r.ok()) break;
        const int32_t pixel_type = r.i32();
        r.skip(4); // pLinear, reserved
        const int32_t x_sampling = r.i32();
        const int32_t y_sampling = r.i32();
        if (!r.ok() || r.position() > end) {
          error = "channel list truncated";
          return false;
        }
        if (pixel_type < 0 || pixel_type > 2) {
          error = "bad channel pixel type";
          return false;
        }
        if (x_sampling != 1 || y_sampling != 1) {
          error = "subsampled channels are not supported";
          return false;
        }
        h.channels.push_back({channel, static_cast<PixelType>(pixel_type), targetFor(channel)});
      }
    } else if (name == "compression" && type == "compression" && size >= 1) {
      h.compression = r.u8();
    } else if (name == "dataWindow" && type == "box2i" && size == 16) {
      for (int32_t& v : h.data_window) v = r.i32();
      h.have_data_window = true;
    } else if (name == "lineOrder" && type == "lineOrder" && size >= 1) {
      h.line_order = r.u8();
    } else if (name == "tiles" && type == "tiledesc" && size == 9) {
      h.tile_width = r.u32();
      h.tile_height = r.u32();
      const uint8_t mode = r.u8();
      h.level_mode = mode & 0x0F;
      h.rounding_mode = mode >> 4;
      have_tiles = true;
    } else if (name == "chromaticities" && type == "chromaticities" && size == 32) {
      for (float& c : h.chromaticities) c = r.f32();
      h.have_chromaticities = true;
    } else if (type == "string") {
      std::string text(reinterpret_cast<const char*>(data.data()) + start, static_cast<size_t>(size));
      h.strings.emplace_back(name, std::move(text));
    }
    r.seek(end);
  }
  if (!r.ok()) {
    error = "header truncated";
    return false;
  }
  if (h.channels.empty()) {
    error = "no channels";
    return false;
  }
  if (!h.have_data_window) {
    error = "no data window";
    return false;
  }
  if (h.width() <= 0 || h.height() <= 0 || h.width() > 65536 || h.height() > 65536) {
    error = "bad data window";
    return false;
  }
  if (h.tiled && (!have_tiles || h.tile_width == 0 || h.tile_height == 0 || h.tile_width > 65536 ||
                  h.tile_height > 65536 || h.level_mode > 2)) {
    error = "bad tile description";
    return false;
  }
  if (h.compression < 0 || h.compression > 3) {
    error = std::string(h.compression >= 0 && h.compression < 10 ? compressionName(h.compression) : "unknown") +
            " compression is not supported (NONE, RLE, ZIPS and ZIP are)";
    return false;
  }
  h.header_end = r.position();
  return true;
}

// A dictionary Key only views its text, so the "exr.<name>" keys of a file's own attributes are
// kept for the life of the process (a handful of distinct names in practice).
inline auto internKey(const std::string& text) -> Key {
  static std::mutex mutex;
  static std::set<std::string> names;
  const std::lock_guard lock(mutex);
  return Key(*names.insert(text).first);
}

// Facts the demuxer reports under "exr." that are not attributes an encoder should write back.
inline auto isReportedFact(std::string_view name) -> bool {
  return name == "chromaticities" || name == "lineOrder" || name == "tiles" || name == "dataWindowOrigin" ||
         name == "compression";
}

inline auto chromaticitiesText(const float (&c)[8]) -> std::string {
  std::string text;
  for (int i = 0; i < 8; ++i) {
    char number[32];
    std::snprintf(number, sizeof number, "%s%.6g", i != 0 ? " " : "", static_cast<double>(c[i]));
    text += number;
  }
  return text;
}

// ZIP and RLE both split even and odd bytes into two halves, then replace each byte by its
// difference to the previous one: neighbouring half floats share their high bytes.
inline void interleaveAndPredict(const uint8_t* raw, size_t n, uint8_t* out) {
  size_t a = 0, b = (n + 1) / 2;
  for (size_t i = 0; i < n; ++i) out[(i & 1) != 0 ? b++ : a++] = raw[i];
  int previous = n != 0 ? out[0] : 0;
  for (size_t i = 1; i < n; ++i) {
    const int d = static_cast<int>(out[i]) - previous + (128 + 256);
    previous = out[i];
    out[i] = static_cast<uint8_t>(d);
  }
}

inline void unpredictAndDeinterleave(uint8_t* tmp, size_t n, uint8_t* out) {
  for (size_t i = 1; i < n; ++i) tmp[i] = static_cast<uint8_t>(static_cast<int>(tmp[i - 1]) + static_cast<int>(tmp[i]) - 128);
  size_t a = 0, b = (n + 1) / 2;
  for (size_t i = 0; i < n; ++i) out[i] = tmp[(i & 1) != 0 ? b++ : a++];
}

inline auto rleEncode(const uint8_t* in, size_t n) -> std::vector<uint8_t> {
  std::vector<uint8_t> out;
  size_t i = 0;
  while (i < n) {
    size_t run = 1;
    while (i + run < n && run < 128 && in[i + run] == in[i]) ++run;
    if (run >= 3) {
      out.push_back(static_cast<uint8_t>(run - 1));
      out.push_back(in[i]);
      i += run;
      continue;
    }
    size_t j = i;
    while (j < n && j - i < 127 && !(j + 2 < n && in[j] == in[j + 1] && in[j] == in[j + 2])) ++j;
    out.push_back(static_cast<uint8_t>(-static_cast<int>(j - i)));
    out.insert(out.end(), in + i, in + j);
    i = j;
  }
  return out;
}

inline auto rleDecode(std::span<const uint8_t> in, size_t expected, std::vector<uint8_t>& out) -> bool {
  out.clear();
  out.reserve(expected);
  size_t i = 0;
  while (i < in.size()) {
    const int count = static_cast<int8_t>(in[i++]);
    if (count < 0) {
      const auto n = static_cast<size_t>(-count);
      if (i + n > in.size()) return false;
      out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(i), in.begin() + static_cast<std::ptrdiff_t>(i + n));
      i += n;
    } else {
      if (i >= in.size()) return false;
      out.insert(out.end(), static_cast<size_t>(count) + 1, in[i++]);
    }
    if (out.size() > expected) return false;
  }
  return out.size() == expected;
}

} // namespace exr
} // namespace openmedia
