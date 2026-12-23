#include <algorithm>
#include <cstring>
#include <future>
#include <openmedia/format_api.hpp>
#include <openmedia/metadata_keys.hpp>
#include <openmedia/packet.hpp>
#include <openmedia/track.hpp>
#include <util/demuxer_base.hpp>
#include <util/id3_parser.hpp>
#include <util/io_util.hpp>
#include <vector>

#define MINIMP3_IMPLEMENTATION
#include <minimp3.h>

namespace openmedia {

static auto samplesPerFrame(const mp3dec_frame_info_t& info) -> int {
  if (info.layer == 3 && info.hz < 32000) return 576;
  return 1152;
}

// What a Xing, Info or VBRI header in the first frame says. That frame carries no sound of its own
// -- a decoder makes a frame of silence of it -- so it is not handed on as a packet.
struct VbrHeader {
  bool present = false;
  // Decoded frames in the stream, the header's own frame not counted; 0 where not stated.
  int64_t duration = 0;
  // From the LAME extension, where there is one: the encoder's delay and padding, in samples.
  int32_t encoder_delay = -1;
  int32_t encoder_padding = -1;
};

// The delay every MPEG audio layer III decoder adds -- its synthesis filter bank -- on top of the
// encoder's own, and which the padding the LAME header states includes.
static constexpr int32_t MP3_DECODER_DELAY = 528 + 1;

static auto parseVbrHeader(const uint8_t* frame_start, size_t available,
                           const mp3dec_frame_info_t& info) -> VbrHeader {
  VbrHeader header;
  const size_t frame_len = std::min(available, static_cast<size_t>(info.frame_bytes));
  const auto be32 = [](const uint8_t* p) -> uint32_t {
    return (uint32_t {p[0]} << 24) | (uint32_t {p[1]} << 16) | (uint32_t {p[2]} << 8) | p[3];
  };

  // The header sits after the side information, whose size depends on the MPEG version and on
  // whether the frame is mono.
  const bool mpeg1 = info.hz >= 32000;
  const size_t side_info = mpeg1 ? (info.channels > 1 ? 32 : 17) : (info.channels > 1 ? 17 : 9);
  const size_t xing_off = 4 + side_info;
  if (frame_len >= xing_off + 8) {
    const uint8_t* xing = frame_start + xing_off;
    if (memcmp(xing, "Xing", 4) == 0 || memcmp(xing, "Info", 4) == 0) {
      header.present = true;
      const uint32_t flags = be32(xing + 4);
      size_t pos = xing_off + 8;
      if ((flags & 0x1) && frame_len >= pos + 4) header.duration = static_cast<int64_t>(be32(frame_start + pos)) * samplesPerFrame(info);
      if (flags & 0x1) pos += 4;
      if (flags & 0x2) pos += 4;
      if (flags & 0x4) pos += 100;
      if (flags & 0x8) pos += 4;
      // The LAME extension: a nine-byte encoder name, then twelve bytes in to its delay and
      // padding, twelve bits each. FFmpeg writes the same block under its own name.
      if (frame_len >= pos + 24) {
        const uint8_t* lame = frame_start + pos;
        if (memcmp(lame, "LAME", 4) == 0 || memcmp(lame, "Lavf", 4) == 0 || memcmp(lame, "Lavc", 4) == 0) {
          header.encoder_delay = (lame[21] << 4) | (lame[22] >> 4);
          header.encoder_padding = ((lame[22] & 0x0F) << 8) | lame[23];
        }
      }
      return header;
    }
  }

  if (frame_len >= 4 + 32 + 18 && memcmp(frame_start + 4 + 32, "VBRI", 4) == 0) {
    header.present = true;
    header.duration = static_cast<int64_t>(be32(frame_start + 4 + 32 + 14)) * samplesPerFrame(info);
  }
  return header;
}

static auto estimateDurationFromBitrate(InputStream* input, const mp3dec_frame_info_t& info) -> int64_t {
  if (info.bitrate_kbps <= 0) return 0;
  int64_t file_size = input->size();
  if (file_size <= 0) return 0;

  double seconds = static_cast<double>(file_size) / (info.bitrate_kbps * 125.0);
  return static_cast<int64_t>(seconds * info.hz);
}

class MP3Demuxer final : public BaseDemuxer {
  mp3dec_t decoder_ = {};
  int64_t pts_counter_ = 0;
  int64_t audio_data_offset_ = 0;

public:
  MP3Demuxer() {
    mp3dec_init(&decoder_);
  }

  auto open(std::unique_ptr<InputStream> input) -> OMError override {
    input_ = std::move(input);
    if (!input_ || !input_->isValid()) {
      return OM_IO_INVALID_STREAM;
    }

    uint8_t id3hdr[10];
    int64_t audio_start_pos = 0;
    if (readExact(*input_, id3hdr) == 10 && std::memcmp(id3hdr, "ID3", 3) == 0 &&
        id3hdr[3] <= 4 && !(id3hdr[6] & 0x80) && !(id3hdr[7] & 0x80) &&
        !(id3hdr[8] & 0x80) && !(id3hdr[9] & 0x80)) {
      size_t tag_size = (static_cast<size_t>(id3hdr[6] & 0x7F) << 21) |
                        (static_cast<size_t>(id3hdr[7] & 0x7F) << 14) |
                        (static_cast<size_t>(id3hdr[8] & 0x7F) << 7) |
                        static_cast<size_t>(id3hdr[9] & 0x7F);
      tag_size += 10;
      if (id3hdr[5] & 0x10) tag_size += 10;
      std::vector<uint8_t> tag_bytes(tag_size);
      memcpy(tag_bytes.data(), id3hdr, 10);
      if (tag_size > 10) {
        readExact(*input_, std::span<uint8_t>(tag_bytes.data() + 10, tag_size - 10));
      }
      parseId3v2(tag_bytes, metadata_);
      audio_start_pos = static_cast<int64_t>(tag_size);
    }
    input_->seek(audio_start_pos, Whence::BEG);

    if (input_->canSeek() && input_->size() >= 128) {
      int64_t saved_pos = input_->tell();
      if (input_->seek(input_->size() - 128, Whence::BEG)) {
        uint8_t id3v1[128];
        if (readExact(*input_, id3v1) == 128) {
          parseId3v1(id3v1, metadata_);
        }
      }
      input_->seek(saved_pos, Whence::BEG);
    }

    uint8_t buffer[16384];
    size_t n = input_->read(buffer);
    if (n < 4) {
      return OM_IO_NOT_ENOUGH_DATA;
    }

    mp3dec_frame_info_t info;
    size_t frame_offset = 0;

    mp3dec_decode_frame(&decoder_, buffer, n, nullptr, &info);

    if (info.frame_bytes == 0) {
      for (size_t i = 0; i < n - 4; ++i) {
        if (buffer[i] == 0xFF && (buffer[i + 1] & 0xE0) == 0xE0) {
          mp3dec_decode_frame(&decoder_, buffer + i, n - i, nullptr, &info);
          if (info.frame_bytes > 0) {
            frame_offset = i;
            input_->seek(audio_start_pos + static_cast<int64_t>(i), Whence::BEG);
            break;
          }
        }
      }
    } else {
      input_->seek(audio_start_pos, Whence::BEG);
    }

    if (info.frame_bytes == 0) {
      return OM_FORMAT_PARSE_FAILED;
    }

    audio_data_offset_ = audio_start_pos + static_cast<int64_t>(frame_offset);

    const VbrHeader vbr = parseVbrHeader(buffer + frame_offset, n - frame_offset, info);
    if (vbr.present) {
      // The sound starts with the next frame, which is where the first packet and a seek to the
      // start begin.
      audio_data_offset_ += info.frame_bytes;
      input_->seek(audio_data_offset_, Whence::BEG);
    }
    int64_t duration = vbr.duration;
    if (duration == 0) {
      duration = estimateDurationFromBitrate(input_.get(), info);
    }

    Track track;
    track.index = 0;
    track.format.type = OM_MEDIA_AUDIO;
    track.format.codec_id = OM_CODEC_MP3;
    track.format.audio.sample_rate = static_cast<uint32_t>(info.hz);
    track.format.audio.channels = static_cast<uint32_t>(info.channels);
    track.bitrate = info.bitrate_kbps * 1000;
    track.time_base = {1, info.hz};
    track.duration = duration;
    track.metadata = metadata_;
    if (vbr.encoder_delay >= 0) {
      track.metadata.setInt32(ENCODER_DELAY, vbr.encoder_delay + MP3_DECODER_DELAY);
      // The padding the header states runs on past the decoder's delay, which moves it later by
      // as much as the start.
      if (duration > 0 && vbr.encoder_padding > MP3_DECODER_DELAY) {
        track.metadata.setInt32(ENCODER_PADDING, vbr.encoder_padding - MP3_DECODER_DELAY);
      }
    }

    tracks_.push_back(track);

    return OM_SUCCESS;
  }

  void close() override {
    BaseDemuxer::close();
    pts_counter_ = 0;
    audio_data_offset_ = 0;
    mp3dec_init(&decoder_);
  }

  auto readPacket() -> Result<Packet, OMError> override {
    uint8_t buffer[16384];
    int64_t pos = input_->tell();
    size_t n = input_->read(buffer);
    if (n < 4) return Err(OM_FORMAT_END_OF_FILE);

    mp3dec_frame_info_t info;
    int frame_samples = mp3dec_decode_frame(&decoder_, buffer, n, nullptr, &info);

    if (info.frame_bytes == 0) {
      for (size_t i = 1; i < n - 4; ++i) {
        if (buffer[i] == 0xFF && (buffer[i + 1] & 0xE0) == 0xE0) {
          input_->seek(pos + i, Whence::BEG);
          return Err(OM_FORMAT_PARSE_FAILED);
        }
      }
      return Err(OM_FORMAT_PARSE_FAILED);
    }

    Packet pkt;
    pkt.allocate(info.frame_bytes);
    memcpy(pkt.bytes.data(), buffer, info.frame_bytes);
    pkt.stream_index = 0;
    pkt.pos = pos;
    pkt.pts = pts_counter_;
    pkt.dts = pkt.pts;
    pkt.duration = frame_samples;

    pts_counter_ += frame_samples;

    input_->seek(pos + info.frame_bytes, Whence::BEG);
    return Ok(std::move(pkt));
  }

  auto seek(int32_t stream_idx, int64_t timestamp, SeekMode mode) -> OMError override {
    if (tracks_.empty()) {
      return OM_COMMON_NOT_INITIALIZED;
    }

    if (timestamp < 0) {
      return OM_COMMON_INVALID_ARGUMENT;
    }

    if (timestamp == 0) {
      pts_counter_ = 0;
      return input_->seek(audio_data_offset_, Whence::BEG) ? OM_SUCCESS : OM_IO_SEEK_FAILED;
    }

    const Track& track = tracks_[0];
    const int64_t sample_rate = static_cast<int64_t>(track.format.audio.sample_rate);
    if (sample_rate <= 0) {
      return OM_COMMON_INVALID_ARGUMENT;
    }

    int64_t target_sample;
    if (stream_idx < 0) {
      const double target_sample_d = static_cast<double>(timestamp) * static_cast<double>(sample_rate) / 1.0e6;
      target_sample = static_cast<int64_t>(target_sample_d);
    } else {
      target_sample = timestamp;
    }

    if (track.duration > 0 && target_sample >= track.duration) {
      return OM_COMMON_INVALID_ARGUMENT;
    }

    const int bitrate_kbps = track.bitrate / 1000;

    int64_t byte_offset = audio_data_offset_;
    if (bitrate_kbps > 0) {
      byte_offset += static_cast<int64_t>(
          static_cast<double>(target_sample) * static_cast<double>(bitrate_kbps) * 125.0 / static_cast<double>(sample_rate));
    }

    if (!input_->seek(byte_offset, Whence::BEG)) {
      return OM_IO_SEEK_FAILED;
    }

    // Read a chunk and scan forward for the next valid MP3 sync word.
    // A false sync is rejected when mp3dec_decode_frame returns frame_bytes == 0.
    uint8_t sync_buf[16384];
    const size_t sync_n = input_->read(sync_buf);
    if (sync_n < 4) {
      return OM_IO_NOT_ENOUGH_DATA;
    }

    mp3dec_frame_info_t info;
    size_t sync_off = 0;
    bool found = false;

    for (size_t i = 0; i + 4 <= sync_n; ++i) {
      if (sync_buf[i] == 0xFF && (sync_buf[i + 1] & 0xE0) == 0xE0) {
        mp3dec_decode_frame(&decoder_, sync_buf + i, sync_n - i, nullptr, &info);
        if (info.frame_bytes > 0) {
          sync_off = i;
          found = true;
          break;
        }
      }
    }

    if (!found) {
      return OM_FORMAT_PARSE_FAILED;
    }

    // Position the stream at the confirmed frame boundary.
    const int64_t final_pos = byte_offset + static_cast<int64_t>(sync_off);
    if (!input_->seek(final_pos, Whence::BEG)) {
      return OM_IO_SEEK_FAILED;
    }

    // From the landing position rather than the request, so timestamps match where we landed --
    // measured from where the sound starts, not from the start of the file, whose tags may be a
    // cover's worth of bytes.
    if (bitrate_kbps > 0) {
      pts_counter_ = static_cast<int64_t>(static_cast<double>(final_pos - audio_data_offset_) /
                                          (static_cast<double>(bitrate_kbps) * 125.0) * static_cast<double>(sample_rate));
    } else {
      // No bitrate info; best-effort fallback.
      pts_counter_ = target_sample;
    }

    return OM_SUCCESS;
  }
};

const FormatDescriptor FORMAT_MP3 = {
    .container_id = OM_CONTAINER_MP3,
    .name = "mp3",
    .long_name = "MPEG Audio Layer III",
    .demuxer_factory = [] { return std::make_unique<MP3Demuxer>(); },
    .muxer_factory = {},
};

} // namespace openmedia
