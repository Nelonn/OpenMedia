#include <openmedia/codec_registry.hpp>
#include <algorithm>
#include <cstring>
#include <util/demuxer_base.hpp>
#include <util/io_util.hpp>
#include <openmedia/format_api.hpp>
#include <openmedia/packet.hpp>
#include <openmedia/track.hpp>

namespace openmedia {

// OpenMedia decodes one image per packet. Split the GIF at block boundaries
// so the decoder never has to expand the entire animation for each frame.
class GIFDemuxer final : public BaseDemuxer {
  std::vector<uint8_t> storage_;
  std::span<const uint8_t> bytes_;
  size_t start_ = 0, cursor_ = 0;
  struct Rect { int x, y, w, h; } previous_ {};
  int disposal_ = 0;
  std::vector<uint8_t> snapshot_;
  std::unique_ptr<openmedia::Decoder> decoder_;
  int64_t pts_ = 0;

  static size_t palette(uint8_t flags) {
    return (flags & 128) ? (6u << (flags & 7)) : 0;
  }

  static auto makeDecoder() {
    static const auto codecs = [] {
      auto registry = std::make_unique<openmedia::CodecRegistry>();
      openmedia::registerBuiltInCodecs(registry.get());
      return registry;
    }();
    return codecs->createDecoder(OM_CODEC_GIF);
  }

  bool draw(Rect rect, int disposal, bool interlaced, std::vector<uint8_t>& data) {
    openmedia::DecoderOptions options {};
    options.format.codec_id = OM_CODEC_GIF;
    options.format.video.width = rect.w;
    options.format.video.height = rect.h;
    if (!decoder_ || decoder_->configure(options) != OM_SUCCESS) return false;
    openmedia::Packet packet;
    packet.bytes = data;
    if (decoder_->sendPacket(packet) != OM_SUCCESS) return false;
    auto result = decoder_->receiveFrame();
    if (result.isErr()) return false;
    const auto* pic = std::get_if<openmedia::Picture>(&result.unwrap().frame.data);
    if (!pic || !pic->planes.data[0]) return false;

    if (disposal_ == 2) {
      for (int y = previous_.y; y < previous_.y + previous_.h; ++y)
        std::fill_n(pixels.data() + 4 * (y * width + previous_.x), previous_.w * 4, 0);
    } else if (disposal_ == 3) pixels.swap(snapshot_);
    if (disposal == 3) snapshot_ = pixels;
    previous_ = rect;
    disposal_ = disposal;

    constexpr int starts[] = {0, 4, 2, 1}, steps[] = {8, 8, 4, 2};
    int row = 0;
    for (int pass = 0; pass < (interlaced ? 4 : 1); ++pass) {
      for (int y = starts[pass]; y < rect.h; y += interlaced ? steps[pass] : 1) {
        auto* dest = pixels.data() + 4 * ((rect.y + y) * width + rect.x);
        const auto* src = pic->planes.data[0] + row++ * pic->planes.linesize[0];
        for (int x = 0; x < rect.w; ++x)
          if (src[x * 4 + 3]) std::memcpy(dest + x * 4, src + x * 4, 4);
      }
    }
    return true;
  }

  int width = 0, height = 0;
  std::vector<uint8_t> pixels;

  void reset() {
    cursor_ = start_;
    pts_ = disposal_ = 0;
    std::fill(pixels.begin(), pixels.end(), 0);
  }

  int advance(bool scan) {
    const auto b = bytes_;
    const auto word = [&](size_t i) { return b[i] | (b[i + 1] << 8); };
    size_t control = 0;
    while (cursor_ < b.size()) {
      const auto pos = cursor_++;
      if (b[pos] == 0x3b) return 0;
      if (b[pos] == 0x21 && cursor_ < b.size()) {
        if (b[cursor_++] == 0xf9 && pos + 8 <= b.size() && b[pos + 2] == 4 && !b[pos + 7]) control = pos;
      } else if (b[pos] == 0x2c && pos + 11 <= b.size()) {
        cursor_ = pos + 11 + palette(b[pos + 9]);
      } else return 0;
      while (cursor_ < b.size() && b[cursor_]) cursor_ += 1 + b[cursor_];
      if (cursor_ >= b.size()) return 0;
      ++cursor_;
      if (b[pos] != 0x2c) continue;
      const Rect rect {word(pos + 1), word(pos + 3), word(pos + 5), word(pos + 7)};
      if (!rect.w || !rect.h || rect.x + rect.w > width || rect.y + rect.h > height) return 0;
      const int delay = control ? word(control + 4) : 0;
      if (scan) return delay < 2 ? 100 : delay * 10;
      std::vector<uint8_t> data(b.begin(), b.begin() + start_);
      std::copy_n(b.data() + pos + 5, 4, data.data() + 6);
      if (control) data.insert(data.end(), b.begin() + control, b.begin() + control + 8);
      const auto descriptor = data.size();
      data.insert(data.end(), b.begin() + pos, b.begin() + cursor_);
      data.push_back(0x3b);
      // Decode a standalone rectangle in storage order, then composite it.
      std::fill_n(data.data() + descriptor + 1, 4, 0);
      data[descriptor + 9] &= ~0x40;
      if (!draw(rect, control ? (b[control + 3] >> 2) & 7 : 0, b[pos + 9] & 64, data)) return 0;
      return delay < 2 ? 100 : delay * 10;
    }
    return 0;
  }

public:
  auto open(std::unique_ptr<InputStream> input) -> OMError override {
    if (!input || !input->isValid() || input->size() < 13 || input->size() > 256 * 1024 * 1024)
      return OM_IO_INVALID_STREAM;
    storage_.resize(size_t(input->size()));
    if (input->read(storage_) != storage_.size()) return OM_IO_NOT_ENOUGH_DATA;
    bytes_ = storage_;
    const auto b = bytes_;
    if (std::memcmp(b.data(), "GIF89a", 6) && std::memcmp(b.data(), "GIF87a", 6)) return OM_FORMAT_PARSE_FAILED;
    width = b[6] | (b[7] << 8);
    height = b[8] | (b[9] << 8);
    if (!width || !height || size_t(width) * height > 4096 * 2160) return OM_FORMAT_PARSE_FAILED;
    start_ = cursor_ = 13 + palette(b[10]);
    Track track {};
    int frames = 0;
    track.duration = 0;
    while (const int delay = advance(true)) {
      track.duration += delay;
      ++frames;
    }
    if (!frames) return OM_FORMAT_PARSE_FAILED;
    track.index = 0;
    track.format.type = frames > 1 ? OM_MEDIA_VIDEO : OM_MEDIA_IMAGE;
    track.format.codec_id = OM_CODEC_RAW_VIDEO;
    track.format.video.format = OM_FORMAT_R8G8B8A8;
    track.format.video.width = width;
    track.format.video.height = height;
    track.time_base = {1, 1000};
    tracks_ = {track};
    decoder_ = makeDecoder();
    pixels.resize(size_t(width) * height * 4);
    reset();
    return OM_SUCCESS;
  }

  auto readPacket() -> Result<Packet, OMError> override {
    const int duration = advance(false);
    if (!duration) return Err(OM_FORMAT_END_OF_FILE);
    Packet packet;
    packet.allocate(pixels.size());
    std::memcpy(packet.bytes.data(), pixels.data(), pixels.size());
    packet.stream_index = 0;
    packet.is_keyframe = true;
    packet.pts = packet.dts = pts_;
    packet.duration = duration;
    pts_ += duration;
    return Ok(std::move(packet));
  }

  auto seek(int32_t stream, int64_t timestamp, SeekMode mode) -> OMError override {
    reset();
    const auto target = stream < 0 ? timestamp / 1000 : timestamp;
    while (pts_ < target) {
      auto pos = cursor_;
      const int delay = advance(true);
      cursor_ = pos;
      if (!delay || pts_ + delay >= tracks_[0].duration ||
          (pts_ + delay > target && mode != SeekMode::NEXT_SYNC)) break;
      if (!advance(false)) return OM_FORMAT_PARSE_FAILED;
      pts_ += delay;
    }
    return OM_SUCCESS;
  }
};

const FormatDescriptor FORMAT_GIF = {
    .container_id = OM_CONTAINER_GIF,
    .name = "gif",
    .long_name = "GIF (Graphics Interchange Format)",
    .demuxer_factory = [] { return std::make_unique<GIFDemuxer>(); },
    .muxer_factory = {},
    .extensions = "gif",
};

} // namespace openmedia
