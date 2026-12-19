#include <algorithm>
#include <audio/truehd/truehd.hpp>
#include <cstring>
#include <deque>
#include <openmedia/spdif.hpp>

namespace openmedia {
namespace {

// IEC 61937-1 burst preamble: two sync words, the data type, the payload length.
constexpr uint16_t BURST_SYNC_A = 0xF872;
constexpr uint16_t BURST_SYNC_B = 0x4E1F;
constexpr size_t BURST_HEADER_SIZE = 8;

void putWord(uint8_t* out, uint16_t word, bool big_endian) {
  out[big_endian ? 0 : 1] = static_cast<uint8_t>(word >> 8);
  out[big_endian ? 1 : 0] = static_cast<uint8_t>(word & 0xFF);
}

// Payload bytes are a big-endian stream of 16-bit words; a little-endian link takes each pair
// swapped.
void putPayload(uint8_t* out, std::span<const uint8_t> payload, bool big_endian) {
  if (big_endian) {
    std::memcpy(out, payload.data(), payload.size());
    return;
  }
  size_t i = 0;
  for (; i + 1 < payload.size(); i += 2) {
    out[i] = payload[i + 1];
    out[i + 1] = payload[i];
  }
  if (i < payload.size()) { // odd tail, padded with zero
    out[i] = 0;
    out[i + 1] = payload[i];
  }
}

constexpr size_t MAT_BURST_SIZE = 61440;
constexpr size_t MAT_FRAME_SIZE = 61424;

constexpr uint8_t MAT_START_CODE[] = {
    0x07, 0x9E, 0x00, 0x03, 0x84, 0x01, 0x01, 0x01, 0x80, 0x00,
    0x56, 0xA5, 0x3B, 0xF4, 0x81, 0x83, 0x49, 0x80, 0x77, 0xE0,
};
constexpr uint8_t MAT_MIDDLE_CODE[] = {
    0xC3, 0xC1, 0x42, 0x49, 0x3B, 0xFA, 0x82, 0x83, 0x49, 0x80, 0x77, 0xE0,
};
constexpr uint8_t MAT_END_CODE[] = {
    0xC3, 0xC2, 0xC0, 0xC4, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x97, 0x11,
};

struct MatCode {
  size_t pos;
  std::span<const uint8_t> code;
};
constexpr size_t MAT_CODE_COUNT = 3;
constexpr MatCode MAT_CODES[MAT_CODE_COUNT] = {
    {0, MAT_START_CODE},
    {30708, MAT_MIDDLE_CODE},
    {MAT_FRAME_SIZE - sizeof(MAT_END_CODE), MAT_END_CODE},
};

// Dolby TrueHD over HDMI (IEC 61937-9 data type 22): access units are laid into MAT frames
// of 61424 bytes, each sent as one burst every 61440 bytes of the link, which at 8 channels
// of 16 bits and 192 kHz is 20 ms -- 24 units at 48 kHz.
//
// A unit's place in the frame follows its input timing rather than its size: the receiver
// counts on every unit arriving its nominal 2560 bytes after the one before, so the gap a
// short unit leaves is filled with zeros. Three fixed codes mark the frame's start, middle
// and end, and count toward that spacing like any other byte.
//
// The same layout FFmpeg's spdif muxer produces, which receivers are known to accept.
class TrueHDPacker final : public SpdifPacker {
  static constexpr uint16_t DATA_TYPE_TRUEHD = 0x16;
  // The link carries 2560 bytes for every 1/1200 s of 48 kHz audio (1/1102.5 s of 44.1 kHz).
  static constexpr int NOMINAL_UNIT_BYTES = 2560;

  bool big_endian_;
  std::vector<uint8_t> frame_ = std::vector<uint8_t>(MAT_FRAME_SIZE);
  size_t filled_ = 0;

  uint32_t samples_per_unit_ = 0;
  uint32_t sample_rate_ = 0;
  // What the previous unit took up in the frame, codes and the burst gap included, and its
  // input timing: together they say how much padding goes in front of the next.
  int previous_size_ = 0;
  uint16_t previous_timing_ = 0;

  std::deque<std::vector<uint8_t>> ready_;

public:
  explicit TrueHDPacker(bool big_endian) : big_endian_(big_endian) {}

  auto push(std::span<const uint8_t> packet) -> OMError override {
    while (!packet.empty()) {
      const auto header = truehd::readAccessUnitHeader(packet);
      if (!header || header->size > packet.size()) return OM_FORMAT_INVALID_PACKET;
      const OMError error = pushUnit(packet.first(header->size));
      if (error != OM_SUCCESS) return error;
      packet = packet.subspan(header->size);
    }
    return OM_SUCCESS;
  }

  auto pop(std::vector<uint8_t>& burst) -> bool override {
    if (ready_.empty()) return false;
    burst = std::move(ready_.front());
    ready_.pop_front();
    return true;
  }

  auto sampleRate() const -> uint32_t override {
    if (sample_rate_ == 0) return 0;
    // Four times the stream's base rate: 192 kHz for the 48 kHz family, 176.4 for 44.1.
    return sample_rate_ % 48000 == 0 ? 192000 : 176400;
  }

  auto channels() const -> uint32_t override { return 8; }

  void reset() override {
    filled_ = 0;
    previous_size_ = 0;
    previous_timing_ = 0;
    ready_.clear();
  }

private:
  auto pushUnit(std::span<const uint8_t> unit) -> OMError {
    if (unit.size() < 10) return OM_FORMAT_INVALID_PACKET;

    if (unit[4] == 0xF8 && unit[5] == 0x72 && unit[6] == 0x6F) {
      uint32_t ratebits = 0;
      if (unit[7] == 0xBA) {
        ratebits = unit[8] >> 4;
      } else if (unit[7] == 0xBB) {
        ratebits = unit[9] >> 4; // MLP: the second nibble after two quantisation fields
      } else {
        return OM_FORMAT_INVALID_PACKET;
      }
      const uint32_t rate = truehd::sampleRateFromBits(ratebits);
      if (rate == 0) return OM_FORMAT_INVALID_PACKET;
      sample_rate_ = rate;
      samples_per_unit_ = 40u << (ratebits & 7u);
    }
    // Before the first major sync nothing says how long a unit is, and so where it goes.
    if (samples_per_unit_ == 0) return OM_FORMAT_MISSING_KEYFRAME;

    const auto input_timing = static_cast<uint16_t>((unit[2] << 8) | unit[3]);
    int padding = 0;
    if (previous_size_ != 0) {
      const auto delta_samples = static_cast<uint16_t>(input_timing - previous_timing_);
      const int delta_bytes =
          static_cast<int>(delta_samples) * NOMINAL_UNIT_BYTES / static_cast<int>(samples_per_unit_);
      padding = delta_bytes - previous_size_;
      // A jump in timing (a cut, a seek) is not something padding can make up.
      if (padding < 0 || padding >= static_cast<int>(MAT_FRAME_SIZE / 2)) padding = 0;
    }

    int total_size = static_cast<int>(unit.size());
    const uint8_t* data = unit.data();
    size_t data_left = unit.size();

    size_t next = 0;
    while (next < MAT_CODE_COUNT && filled_ > MAT_CODES[next].pos) ++next;

    while (padding > 0 || data_left > 0 || MAT_CODES[next].pos == filled_) {
      if (MAT_CODES[next].pos == filled_) {
        const MatCode& code = MAT_CODES[next];
        std::memcpy(frame_.data() + filled_, code.code.data(), code.code.size());
        filled_ += code.code.size();
        int code_left = static_cast<int>(code.code.size());

        if (++next == MAT_CODE_COUNT) {
          // The end code closes the frame, and the gap up to the next burst counts too.
          next = 0;
          emitBurst();
          filled_ = 0;
          code_left += static_cast<int>(MAT_BURST_SIZE - MAT_FRAME_SIZE);
        }
        // A code standing where padding was due serves as that padding.
        const int as_padding = std::min(padding, code_left);
        padding -= as_padding;
        code_left -= as_padding;
        total_size += code_left;
      }

      const size_t room = MAT_CODES[next].pos - filled_;
      if (padding > 0) {
        const size_t zeros = std::min(room, static_cast<size_t>(padding));
        std::memset(frame_.data() + filled_, 0, zeros);
        filled_ += zeros;
        padding -= static_cast<int>(zeros);
        if (padding > 0) continue; // a code comes first
      }
      if (data_left > 0) {
        const size_t take = std::min(MAT_CODES[next].pos - filled_, data_left);
        std::memcpy(frame_.data() + filled_, data, take);
        filled_ += take;
        data += take;
        data_left -= take;
      }
    }

    previous_size_ = total_size;
    previous_timing_ = input_timing;
    return OM_SUCCESS;
  }

  void emitBurst() {
    std::vector<uint8_t> burst(MAT_BURST_SIZE, 0);
    putWord(burst.data() + 0, BURST_SYNC_A, big_endian_);
    putWord(burst.data() + 2, BURST_SYNC_B, big_endian_);
    putWord(burst.data() + 4, DATA_TYPE_TRUEHD, big_endian_);
    putWord(burst.data() + 6, static_cast<uint16_t>(MAT_FRAME_SIZE), big_endian_); // in bytes
    putPayload(burst.data() + BURST_HEADER_SIZE, frame_, big_endian_);
    ready_.push_back(std::move(burst));
  }
};

} // namespace

auto createSpdifPacker(OMCodecId codec, bool big_endian) -> std::unique_ptr<SpdifPacker> {
  switch (codec) {
    case OM_CODEC_TRUEHD: return std::make_unique<TrueHDPacker>(big_endian);
    default: return nullptr;
  }
}

} // namespace openmedia
