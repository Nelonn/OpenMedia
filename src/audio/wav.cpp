#include <algorithm>
#include <cstring>
#include <future>
#include <openmedia/format_api.hpp>
#include <openmedia/packet.hpp>
#include <openmedia/track.hpp>
#include <util/demuxer_base.hpp>
#include <util/id3_parser.hpp>
#include <util/io_util.hpp>

namespace openmedia {

namespace {

auto writeExact(OutputStream& output, std::span<const uint8_t> data) -> bool {
  return output.write(data) == data.size();
}

// The codec's sample size: the packets are written as they come, so a bit depth beside it (24 on
// S32LE) cannot change how they are laid out.
auto wavBitsPerSample(const Track& track) -> uint16_t {
  switch (track.format.codec_id) {
    case OM_CODEC_PCM_U8: return 8;
    case OM_CODEC_PCM_S16LE: return 16;
    case OM_CODEC_PCM_S24LE: return 24;
    case OM_CODEC_PCM_S32LE: return 32;
    case OM_CODEC_PCM_F32LE: return 32;
    case OM_CODEC_PCM_F64LE: return 64;
    default: return 0;
  }
}

auto wavFormatTag(OMCodecId codec_id) -> uint16_t {
  switch (codec_id) {
    case OM_CODEC_PCM_F32LE:
    case OM_CODEC_PCM_F64LE:
      return 3;
    case OM_CODEC_PCM_U8:
    case OM_CODEC_PCM_S16LE:
    case OM_CODEC_PCM_S24LE:
    case OM_CODEC_PCM_S32LE:
      return 1;
    default:
      return 0;
  }
}

} // namespace

class WAVMuxer final : public BaseMuxer {
  uint64_t data_size_ = 0;
  uint32_t block_align_ = 0;
  bool header_written_ = false;

public:
  ~WAVMuxer() override { close(); }

  auto open(std::unique_ptr<OutputStream> output) -> OMError override {
    if (!output || !output->isValid()) {
      return OM_IO_INVALID_STREAM;
    }
    if (!output->canSeek()) {
      return OM_FORMAT_MUXING_FAILED;
    }

    output_ = std::move(output);
    opened_ = true;
    finalized_ = false;
    data_size_ = 0;
    block_align_ = 0;
    header_written_ = false;
    tracks_.clear();
    return OM_SUCCESS;
  }

  auto addTrack(const Track& track) -> int32_t override {
    if (!opened_ || finalized_ || header_written_) {
      return -1;
    }
    if (track.format.type != OM_MEDIA_AUDIO || !tracks_.empty()) {
      return -1;
    }
    if (track.format.audio.channels == 0 || track.format.audio.sample_rate == 0) {
      return -1;
    }

    const uint16_t bits_per_sample = wavBitsPerSample(track);
    const uint16_t format_tag = wavFormatTag(track.format.codec_id);
    if (bits_per_sample == 0 || format_tag == 0) {
      return -1;
    }

    if (bits_per_sample % 8 != 0) {
      return -1;
    }

    Track stored_track = track;
    stored_track.index = 0;
    stored_track.format.audio.bit_depth = bits_per_sample;
    if (stored_track.time_base.num == 0 || stored_track.time_base.den == 0) {
      stored_track.time_base = {1, static_cast<int32_t>(stored_track.format.audio.sample_rate)};
    }

    block_align_ = static_cast<uint32_t>(stored_track.format.audio.channels) * (bits_per_sample / 8u);
    tracks_.push_back(std::move(stored_track));
    return 0;
  }

  auto writePacket(const Packet& packet) -> OMError override {
    if (!opened_ || finalized_ || tracks_.empty()) {
      return OM_COMMON_NOT_INITIALIZED;
    }
    if (packet.stream_index != 0) {
      return OM_FORMAT_STREAM_NOT_FOUND;
    }

    if (!header_written_) {
      const OMError err = writeHeader();
      if (err != OM_SUCCESS) return err;
    }

    if (packet.bytes.size() % block_align_ != 0) {
      return OM_CODEC_INVALID_PARAMS;
    }
    if (data_size_ + packet.bytes.size() > 0xFFFFFFFFull) {
      return OM_FORMAT_MUXING_FAILED;
    }
    if (!writeExact(*output_, packet.bytes)) {
      return OM_IO_WRITE_FAILED;
    }

    data_size_ += packet.bytes.size();
    return OM_SUCCESS;
  }

  auto finalize() -> OMError override {
    if (!opened_ || finalized_) {
      return OM_SUCCESS;
    }
    if (tracks_.empty()) {
      return OM_COMMON_NOT_INITIALIZED;
    }
    if (!header_written_) {
      const OMError err = writeHeader();
      if (err != OM_SUCCESS) return err;
    }

    const uint64_t riff_size = 36ull + data_size_;
    if (riff_size > 0xFFFFFFFFull) {
      return OM_FORMAT_MUXING_FAILED;
    }

    uint8_t size_buf[4];
    store_u32_le(size_buf, static_cast<uint32_t>(riff_size));
    if (!output_->seek(4, Whence::BEG) || !writeExact(*output_, size_buf)) {
      return OM_IO_WRITE_FAILED;
    }

    store_u32_le(size_buf, static_cast<uint32_t>(data_size_));
    if (!output_->seek(40, Whence::BEG) || !writeExact(*output_, size_buf)) {
      return OM_IO_WRITE_FAILED;
    }

    if (!output_->seek(0, Whence::END) || !output_->flush()) {
      return OM_IO_WRITE_FAILED;
    }

    finalized_ = true;
    return OM_SUCCESS;
  }

private:
  auto writeHeader() -> OMError {
    const auto& track = tracks_.front();
    const uint16_t bits_per_sample = wavBitsPerSample(track);
    const uint16_t format_tag = wavFormatTag(track.format.codec_id);
    const uint32_t byte_rate = track.format.audio.sample_rate * block_align_;

    uint8_t header[44] = {};
    memcpy(header + 0, "RIFF", 4);
    store_u32_le(header + 4, 36);
    memcpy(header + 8, "WAVE", 4);
    memcpy(header + 12, "fmt ", 4);
    store_u32_le(header + 16, 16);
    store_u16_le(header + 20, format_tag);
    store_u16_le(header + 22, static_cast<uint16_t>(track.format.audio.channels));
    store_u32_le(header + 24, track.format.audio.sample_rate);
    store_u32_le(header + 28, byte_rate);
    store_u16_le(header + 32, static_cast<uint16_t>(block_align_));
    store_u16_le(header + 34, bits_per_sample);
    memcpy(header + 36, "data", 4);
    store_u32_le(header + 40, 0);

    if (!output_->seek(0, Whence::BEG) || !writeExact(*output_, header)) {
      return OM_IO_WRITE_FAILED;
    }

    header_written_ = true;
    return OM_SUCCESS;
  }
};

class WAVDemuxer final : public BaseDemuxer {
  uint32_t bits_per_sample_ = 0;
  int64_t data_offset_;
  uint32_t data_size_;

public:
  WAVDemuxer()
      : data_offset_(0), data_size_(0) {}

  auto open(std::unique_ptr<InputStream> input) -> OMError override {
    input_ = std::move(input);
    if (!input_ || !input_->isValid()) {
      return OM_IO_INVALID_STREAM;
    }

    uint8_t riff_header[12];
    if (input_->read(riff_header) < 12) {
      return OM_IO_NOT_ENOUGH_DATA;
    }
    if (memcmp(riff_header, "RIFF", 4) != 0 || memcmp(riff_header + 8, "WAVE", 4) != 0) {
      return OM_FORMAT_PARSE_FAILED;
    }

    uint32_t channels = 0;
    uint32_t sample_rate = 0;
    uint16_t audio_format = 0;
    bool found_fmt = false;

    int64_t chunk_pos = 12;
    int64_t stream_size = input_->size();
    while (stream_size <= 0 || chunk_pos + 8 <= stream_size) {
      if (!input_->seek(chunk_pos, Whence::BEG)) break;

      uint8_t chunk_header[8];
      if (input_->read(chunk_header) < 8) break;

      uint32_t chunk_size =
          chunk_header[4] | (chunk_header[5] << 8) | (chunk_header[6] << 16) | (chunk_header[7] << 24);

      if (memcmp(chunk_header, "fmt ", 4) == 0) {
        if (chunk_size < 16) {
          return OM_FORMAT_PARSE_FAILED;
        }
        uint8_t fmt[16];
        if (input_->read(fmt) < 16) {
          return OM_IO_NOT_ENOUGH_DATA;
        }

        audio_format = fmt[0] | (fmt[1] << 8);
        channels = fmt[2] | (fmt[3] << 8);
        sample_rate = fmt[4] | (fmt[5] << 8) | (fmt[6] << 16) | (fmt[7] << 24);
        bits_per_sample_ = fmt[14] | (fmt[15] << 8);
        found_fmt = true;

      } else if (memcmp(chunk_header, "data", 4) == 0) {
        data_size_ = chunk_size;
        data_offset_ = chunk_pos + 8;

      } else if (memcmp(chunk_header, "LIST", 4) == 0 && chunk_size >= 4) {
        uint8_t list_type[4];
        if (input_->read(list_type) == 4 && memcmp(list_type, "INFO", 4) == 0) {
          int64_t sub_pos = chunk_pos + 12;
          int64_t list_end = chunk_pos + 8 + chunk_size;
          while (sub_pos + 8 <= list_end) {
            if (!input_->seek(sub_pos, Whence::BEG)) break;
            uint8_t sub_hdr[8];
            if (input_->read(sub_hdr) < 8) break;
            uint32_t sub_size = sub_hdr[4] | (sub_hdr[5] << 8) | (sub_hdr[6] << 16) | (sub_hdr[7] << 24);
            if (sub_pos + 8 + sub_size > list_end) break;
            std::vector<uint8_t> val_buf(sub_size);
            if (sub_size > 0 && readExact(*input_, val_buf) == sub_size) {
              size_t len = val_buf.size();
              while (len > 0 && (val_buf[len - 1] == 0 || std::isspace(val_buf[len - 1]))) {
                --len;
              }
              std::string text = latin1ToUtf8(std::span<const uint8_t>(val_buf.data(), len));
              if (!text.empty()) {
                if (memcmp(sub_hdr, "INAM", 4) == 0) {
                  metadata_.setString(TITLE, text);
                } else if (memcmp(sub_hdr, "IART", 4) == 0) {
                  metadata_.setString(ARTIST, text);
                } else if (memcmp(sub_hdr, "IPRD", 4) == 0) {
                  metadata_.setString(ALBUM, text);
                } else if (memcmp(sub_hdr, "ICRD", 4) == 0) {
                  metadata_.setString(DATE, text);
                } else if (memcmp(sub_hdr, "IGNR", 4) == 0) {
                  metadata_.setString(GENRE, text);
                } else if (memcmp(sub_hdr, "ICMT", 4) == 0) {
                  metadata_.setString(COMMENT, text);
                } else if (memcmp(sub_hdr, "ICOP", 4) == 0) {
                  metadata_.setString(COPYRIGHT, text);
                } else if (memcmp(sub_hdr, "IENG", 4) == 0) {
                  if (!metadata_.contains(ENCODER)) metadata_.setString(ENCODER, text);
                } else if (memcmp(sub_hdr, "ISFT", 4) == 0) {
                  metadata_.setString(ENCODER, text);
                } else if (memcmp(sub_hdr, "IMUS", 4) == 0) {
                  metadata_.setString(COMPOSER, text);
                } else if (memcmp(sub_hdr, "ITRK", 4) == 0) {
                  int trk = 0;
                  auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), trk);
                  if (ec == std::errc {} && trk > 0) metadata_.setInt32(TRACK_NUMBER, trk);
                }
              }
            }
            sub_pos += 8 + sub_size;
            if (sub_size & 1) sub_pos++;
          }
        }

      } else if ((memcmp(chunk_header, "id3 ", 4) == 0 || memcmp(chunk_header, "ID3 ", 4) == 0) && chunk_size > 0) {
        std::vector<uint8_t> id3_data(chunk_size);
        if (readExact(*input_, id3_data) == chunk_size) {
          parseId3v2(id3_data, metadata_);
        }
      }

      chunk_pos += 8 + chunk_size;
      if (chunk_size & 1) chunk_pos++;
    }

    if (!found_fmt || data_size_ == 0 || channels == 0) {
      return OM_FORMAT_PARSE_FAILED;
    }

    Track track;
    track.index = 0;
    track.format.type = OM_MEDIA_AUDIO;
    track.format.audio.channels = channels;
    track.format.audio.sample_rate = sample_rate;

    if (audio_format == 3) {
      // IEEE float
      if (bits_per_sample_ == 32) {
        track.format.codec_id = OM_CODEC_PCM_F32LE;
      } else if (bits_per_sample_ == 64) {
        track.format.codec_id = OM_CODEC_PCM_F64LE;
      } else {
        return OM_FORMAT_PARSE_FAILED;
      }
    } else if (audio_format == 1) {
      // PCM integer
      if (bits_per_sample_ == 8) {
        track.format.codec_id = OM_CODEC_PCM_U8;
      } else if (bits_per_sample_ == 16) {
        track.format.codec_id = OM_CODEC_PCM_S16LE;
      } else if (bits_per_sample_ == 24) {
        track.format.codec_id = OM_CODEC_PCM_S24LE;
      } else if (bits_per_sample_ == 32) {
        track.format.codec_id = OM_CODEC_PCM_S32LE;
      } else {
        return OM_FORMAT_PARSE_FAILED;
      }
    } else {
      return OM_FORMAT_PARSE_FAILED;
    }

    track.format.audio.bit_depth = bits_per_sample_;
    track.time_base = {1, static_cast<int>(sample_rate)};
    track.duration = data_size_ / (channels * (bits_per_sample_ / 8));
    track.metadata = metadata_;
    tracks_.push_back(track);

    input_->seek(data_offset_, Whence::BEG);
    return OM_SUCCESS;
  }

  void close() override {
    BaseDemuxer::close();
    bits_per_sample_ = 0;
    data_offset_ = 0;
    data_size_ = 0;
  }

  auto readPacket() -> Result<Packet, OMError> override {
    int64_t current_pos = input_->tell();
    int64_t end_pos = data_offset_ + static_cast<int64_t>(data_size_);
    if (current_pos >= end_pos) return Err(OM_FORMAT_END_OF_FILE);

    // Whole sample frames only: 24-bit stereo does not divide 4096.
    const size_t frame_bytes = static_cast<size_t>(tracks_[0].format.audio.channels) * (bits_per_sample_ / 8);
    size_t to_read = std::min<size_t>(4096, static_cast<size_t>(end_pos - current_pos));
    if (frame_bytes > 0 && to_read >= frame_bytes) to_read -= to_read % frame_bytes;
    if (to_read == 0) {
      return Err(OM_FORMAT_PARSE_FAILED);
    }

    Packet pkt;
    pkt.allocate(to_read);
    pkt.stream_index = 0;
    pkt.pos = current_pos;

    int64_t offset_in_data = current_pos - data_offset_;
    pkt.pts = offset_in_data / (tracks_[0].format.audio.channels * (bits_per_sample_ / 8));
    pkt.dts = pkt.pts;

    size_t n = input_->read(pkt.bytes);
    if (n == 0) return Err(OM_FORMAT_END_OF_FILE);
    pkt.bytes = pkt.bytes.subspan(0, n);

    return Ok(std::move(pkt));
  }

  auto seek(int32_t stream_idx, int64_t timestamp, SeekMode mode) -> OMError override {
    if (tracks_.empty()) {
      return OM_COMMON_NOT_INITIALIZED;
    }
    const auto& fmt = tracks_[0].format.audio;
    // If stream_idx < 0, timestamp is in microseconds; otherwise it's in track time base.
    int64_t frame_index;
    if (stream_idx < 0) {
      // timestamp is in microseconds
      frame_index = (timestamp * fmt.sample_rate) / 1'000'000;
    } else {
      // timestamp is already in track time base (samples)
      frame_index = timestamp;
    }
    int64_t block_align = fmt.channels * (bits_per_sample_ / 8);
    int64_t byte_offset = frame_index * block_align;
    return input_->seek(data_offset_ + byte_offset, Whence::BEG) ? OM_SUCCESS : OM_IO_SEEK_FAILED;
  }
};

const FormatDescriptor FORMAT_WAV = {
    .container_id = OM_CONTAINER_WAV,
    .name = "wav",
    .long_name = "Waveform Audio / RIFF WAVE",
    .demuxer_factory = [] { return std::make_unique<WAVDemuxer>(); },
    .muxer_factory = [] { return std::make_unique<WAVMuxer>(); },
};

} // namespace openmedia
