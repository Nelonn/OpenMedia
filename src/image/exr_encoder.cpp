#include <zlib.h>
#include <algorithm>
#include <atomic>
#include <thread>
#include <codecs.hpp>
#include <cstdio>
#include <cstring>
#include <image/exr_common.hpp>
#include <image/image_samples.hpp>
#include <openmedia/codec_extra.hpp>
#include <openmedia/metadata_keys.hpp>
#include <openmedia/video.hpp>
#include <string>
#include <utility>
#include <vector>

namespace openmedia {

namespace {

void putU32(std::vector<uint8_t>& out, uint32_t v) {
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void putI32(std::vector<uint8_t>& out, int32_t v) { putU32(out, static_cast<uint32_t>(v)); }
void putF32(std::vector<uint8_t>& out, float f) {
  uint32_t bits;
  std::memcpy(&bits, &f, 4);
  putU32(out, bits);
}
void putString(std::vector<uint8_t>& out, std::string_view s) {
  out.insert(out.end(), s.begin(), s.end());
  out.push_back(0);
}
void patchU64(std::vector<uint8_t>& out, size_t at, uint64_t v) {
  for (int i = 0; i < 8; ++i) out[at + static_cast<size_t>(i)] = static_cast<uint8_t>(v >> (8 * i));
}

void attribute(std::vector<uint8_t>& out, std::string_view name, std::string_view type, const std::vector<uint8_t>& value) {
  putString(out, name);
  putString(out, type);
  putI32(out, static_cast<int32_t>(value.size()));
  out.insert(out.end(), value.begin(), value.end());
}

// "rx ry gx gy bx by wx wy"; false unless there are eight numbers.
auto parseChromaticities(const std::string& text, float (&out)[8]) -> bool {
  const char* p = text.c_str();
  for (float& v : out) {
    char* end = nullptr;
    v = std::strtof(p, &end);
    if (end == p) return false;
    p = end;
  }
  return true;
}

} // namespace

class EXREncoder final : public Encoder {
  int channels_ = 0; // 0: from the picture
  exr::PixelType type_ = exr::HALF;
  int compression_ = exr::ZIP;
  bool have_chromaticities_ = false;
  float chromaticities_[8] = {};
  std::vector<std::pair<std::string, std::string>> strings_;
  int threads_ = 0; // CODEC_THREADS: 0 automatic, 1 one thread
  bool initialized_ = false;

public:
  auto configure(const EncoderOptions& options) -> OMError override {
    initialized_ = false;
    if (options.format.codec_id != OM_CODEC_EXR) {
      return OM_CODEC_INVALID_PARAMS;
    }
    if (options.video_format.format != OM_FORMAT_UNKNOWN && !image::canLoad(options.video_format.format)) {
      return OM_CODEC_NOT_SUPPORTED;
    }
    const auto& extra = options.extra;
    const image::EncodeSettings s = image::readEncodeSettings(extra);
    if (s.channels != 0 && s.channels != 1 && s.channels != 3 && s.channels != 4 && s.channels != 2) {
      return OM_CODEC_INVALID_PARAMS;
    }
    channels_ = s.channels == 2 ? 4 : s.channels; // grey and alpha: EXR keeps RGBA
    if (s.bit_depth != 0 && s.bit_depth != 16 && s.bit_depth != 32) {
      return OM_CODEC_INVALID_PARAMS;
    }
    type_ = s.bit_depth == 32 ? exr::FLOAT : exr::HALF;
    compression_ = s.compress ? exr::ZIP : exr::NONE;
    if (extra.contains(EXR_ENC_COMPRESSION)) {
      compression_ = extra.getInt32(EXR_ENC_COMPRESSION);
      if (compression_ < 0 || compression_ > 3) return OM_CODEC_INVALID_PARAMS;
    }
    have_chromaticities_ = false;
    const std::string chroma = image::stringOf(extra, EXR_CHROMATICITIES);
    if (!chroma.empty()) {
      if (!parseChromaticities(chroma, chromaticities_)) return OM_CODEC_INVALID_PARAMS;
      have_chromaticities_ = true;
    }
    strings_.clear();
    const std::string comments = image::stringOf(extra, DESCRIPTION);
    if (!comments.empty()) strings_.emplace_back("comments", comments);
    const std::string software = image::stringOf(extra, ENCODER);
    if (!software.empty()) strings_.emplace_back("software", software);
    // Every other "exr.<name>" string is written as the attribute <name>.
    for (auto [key, value] : extra) {
      const std::string_view k = key.view();
      if (k.size() <= 4 || k.substr(0, 4) != "exr.") continue;
      const std::string_view name = k.substr(4);
      if (exr::isReportedFact(name) || name == "comments" || name == "software") continue;
      const auto text = value.getString();
      if (!text) continue;
      strings_.emplace_back(std::string(name), std::string(*text));
    }
    std::sort(strings_.begin(), strings_.end());
    threads_ = std::max(0, extra.getInt32(CODEC_THREADS, 0));
    initialized_ = true;
    return OM_SUCCESS;
  }

  auto getInfo() -> EncodingInfo override { return {}; }

  auto encode(const Frame& frame) -> Result<std::vector<Packet>, OMError> override {
    if (!initialized_) return Err(OM_COMMON_NOT_INITIALIZED);
    std::vector<Packet> packets;
    if (!std::holds_alternative<Picture>(frame.data)) {
      return Ok(std::move(packets)); // nothing buffered
    }
    const auto& pic = std::get<Picture>(frame.data);
    if (pic.width == 0 || pic.height == 0) return Ok(std::move(packets));
    if (!image::canLoad(pic.format) || pic.planes.data[0] == nullptr) return Err(OM_CODEC_NOT_SUPPORTED);

    const int count = image::resolveChannels(channels_, pic, {4, 3, 1});
    // Channel names sorted, as the format requires: A < B < G < R. Source component 4 is luma.
    std::vector<std::pair<const char*, int>> channels;
    if (count == 1) {
      channels = {{"Y", 4}};
    } else {
      if (count == 4) channels.emplace_back("A", 3);
      channels.emplace_back("B", 2);
      channels.emplace_back("G", 1);
      channels.emplace_back("R", 0);
    }

    std::vector<uint8_t> out;
    putU32(out, exr::MAGIC);
    bool long_names = false;
    for (const auto& [name, text] : strings_) long_names |= name.size() > 31;
    putU32(out, 2 | (long_names ? exr::LONG_NAMES_FLAG : 0));

    std::vector<uint8_t> v;
    for (const auto& [name, src] : channels) {
      putString(v, name);
      putI32(v, type_);
      v.insert(v.end(), {0, 0, 0, 0}); // pLinear, reserved
      putI32(v, 1);
      putI32(v, 1);
    }
    v.push_back(0);
    attribute(out, "channels", "chlist", v);
    attribute(out, "compression", "compression", {static_cast<uint8_t>(compression_)});
    v.clear();
    putI32(v, 0);
    putI32(v, 0);
    putI32(v, static_cast<int32_t>(pic.width) - 1);
    putI32(v, static_cast<int32_t>(pic.height) - 1);
    attribute(out, "dataWindow", "box2i", v);
    attribute(out, "displayWindow", "box2i", v);
    attribute(out, "lineOrder", "lineOrder", {0});
    v.clear();
    putF32(v, 1.0f);
    attribute(out, "pixelAspectRatio", "float", v);
    v.clear();
    putF32(v, 0.0f);
    putF32(v, 0.0f);
    attribute(out, "screenWindowCenter", "v2f", v);
    v.clear();
    putF32(v, 1.0f);
    attribute(out, "screenWindowWidth", "float", v);
    if (have_chromaticities_) {
      v.clear();
      for (float c : chromaticities_) putF32(v, c);
      attribute(out, "chromaticities", "chromaticities", v);
    }
    for (const auto& [name, text] : strings_) attribute(out, name, "string", std::vector<uint8_t>(text.begin(), text.end()));
    out.push_back(0); // end of header

    const int block_lines = exr::linesPerBlock(compression_);
    const uint32_t height = pic.height;
    const size_t chunks = (height + static_cast<uint32_t>(block_lines) - 1) / static_cast<uint32_t>(block_lines);
    const size_t table_at = out.size();
    out.resize(out.size() + 8 * chunks, 0);

    const size_t width = pic.width;
    const size_t ps = exr::pixelSize(type_);
    const size_t bytes_per_line = width * ps * channels.size();
    // Every chunk is laid out and compressed on its own, so they are made in parallel (CODEC_THREADS:
    // absent or 0 picks the count, 1 keeps it on the caller's thread) and written in order: the file
    // is the same either way.
    std::vector<std::vector<uint8_t>> blocks(chunks);
    std::atomic<size_t> next_chunk {0};
    std::atomic<bool> failed {false};
    const auto work = [&] {
      std::vector<float> row(width * 4);
      std::vector<uint8_t> raw, tmp, payload;
      while (true) {
        const size_t chunk = next_chunk.fetch_add(1);
        if (chunk >= chunks || failed.load()) return;
        const uint32_t y0 = static_cast<uint32_t>(chunk) * static_cast<uint32_t>(block_lines);
        const uint32_t lines = std::min<uint32_t>(static_cast<uint32_t>(block_lines), height - y0);
        raw.assign(static_cast<size_t>(lines) * bytes_per_line, 0);
        for (uint32_t l = 0; l < lines; ++l) {
          image::loadRow(pic, y0 + l, row.data());
          uint8_t* line = raw.data() + static_cast<size_t>(l) * bytes_per_line;
          for (size_t c = 0; c < channels.size(); ++c) {
            uint8_t* plane = line + c * width * ps;
            const int src = channels[c].second;
            for (size_t x = 0; x < width; ++x) {
              const float* p = &row[x * 4];
              const float value = src == 4 ? image::luma709(p[0], p[1], p[2]) : p[src];
              if (type_ == exr::HALF) {
                const uint16_t h = image::floatToHalf(value);
                plane[x * 2] = static_cast<uint8_t>(h);
                plane[x * 2 + 1] = static_cast<uint8_t>(h >> 8);
              } else {
                uint32_t bits;
                std::memcpy(&bits, &value, 4);
                for (int i = 0; i < 4; ++i) plane[x * 4 + static_cast<size_t>(i)] = static_cast<uint8_t>(bits >> (8 * i));
              }
            }
          }
        }
        const std::vector<uint8_t>* data = &raw;
        if (compression_ != exr::NONE) {
          tmp.resize(raw.size());
          exr::interleaveAndPredict(raw.data(), raw.size(), tmp.data());
          if (compression_ == exr::RLE) {
            payload = exr::rleEncode(tmp.data(), tmp.size());
          } else {
            uLongf length = compressBound(static_cast<uLong>(tmp.size()));
            payload.resize(length);
            if (compress2(payload.data(), &length, tmp.data(), static_cast<uLong>(tmp.size()), Z_DEFAULT_COMPRESSION) != Z_OK) {
              failed.store(true);
              return;
            }
            payload.resize(length);
          }
          // Readers recognise a raw block by its size: one compression did not shrink stays raw.
          if (payload.size() < raw.size()) data = &payload;
        }
        std::vector<uint8_t>& block = blocks[chunk];
        block.resize(8 + data->size());
        for (int i = 0; i < 4; ++i) block[static_cast<size_t>(i)] = static_cast<uint8_t>(y0 >> (8 * i));
        const auto size = static_cast<uint32_t>(data->size());
        for (int i = 0; i < 4; ++i) block[4 + static_cast<size_t>(i)] = static_cast<uint8_t>(size >> (8 * i));
        std::memcpy(block.data() + 8, data->data(), data->size());
      }
    };
    size_t workers = threads_ > 0 ? static_cast<size_t>(threads_) : std::max<size_t>(1, std::thread::hardware_concurrency());
    // A thread is worth its start for a few chunks of real work (about 64 K pixels each).
    workers = std::min(workers, std::max<size_t>(1, (width * height) / (64 * 1024)));
    workers = std::min(workers, chunks);
    if (workers <= 1) {
      work();
    } else {
      std::vector<std::thread> pool;
      pool.reserve(workers - 1);
      try {
        for (size_t i = 1; i < workers; ++i) pool.emplace_back(work);
      } catch (...) {
        // (no thread to be had: the ones there and this one do it)
      }
      work();
      for (std::thread& t : pool) t.join();
    }
    if (failed.load()) return Err(OM_CODEC_ENCODE_FAILED);
    size_t total = out.size();
    for (const auto& block : blocks) total += block.size();
    out.reserve(total);
    for (size_t chunk = 0; chunk < chunks; ++chunk) {
      patchU64(out, table_at + 8 * chunk, out.size());
      out.insert(out.end(), blocks[chunk].begin(), blocks[chunk].end());
      std::vector<uint8_t>().swap(blocks[chunk]);
    }

    Packet packet;
    packet.allocate(out.size());
    std::memcpy(packet.bytes.data(), out.data(), out.size());
    packet.pts = frame.pts;
    packet.dts = frame.dts;
    packet.is_keyframe = true;
    packets.push_back(std::move(packet));
    return Ok(std::move(packets));
  }

  auto updateBitrate(const RateControlParams&) -> OMError override {
    return OM_COMMON_NOT_SUPPORTED; // lossless, one file per call
  }

  auto requestKeyframe() -> OMError override {
    return initialized_ ? OM_SUCCESS : OM_COMMON_NOT_INITIALIZED;
  }
};

auto createEXREncoder() -> std::unique_ptr<Encoder> {
  return std::make_unique<EXREncoder>();
}

} // namespace openmedia
