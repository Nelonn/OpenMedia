#include <algorithm>
#include <audio/truehd/truehd.hpp>
#include <cstring>
#include <openmedia/format_api.hpp>
#include <openmedia/packet.hpp>
#include <openmedia/track.hpp>
#include <util/demuxer_base.hpp>
#include <vector>

namespace openmedia {
namespace {

// Raw TrueHD (.thd): access units back to back, nothing around them. One packet per access
// unit, timed by counting samples; a decoder can start only at a unit carrying a major sync,
// so those are the keyframes.
//
// The stream is variable rate and says nothing of its length or of where a time lies, so a
// seek past what has been read is an estimate from the average rate so far. Major syncs are
// indexed as they are read, which makes a seek back into that range exact.
class TrueHDDemuxer final : public BaseDemuxer {
  static constexpr size_t READ_CHUNK = 64 * 1024;
  // What open() reads to settle the average rate behind the duration estimate.
  static constexpr size_t PROBE_BYTES = 1024 * 1024;

  struct SyncPoint {
    int64_t pts;
    int64_t pos;
  };

  std::vector<uint8_t> buffer_;
  size_t buffer_at_ = 0;   // first unread byte of buffer_
  int64_t buffer_pos_ = 0; // file offset of buffer_[0]
  bool eof_ = false;

  int64_t data_start_ = 0;
  int64_t next_pts_ = 0;
  truehd::StreamInfo info_ = {};
  // Whether next_pts_ was counted from the start rather than estimated by a seek. Only exact
  // positions go into the index.
  bool exact_ = true;
  std::vector<SyncPoint> index_;

public:
  auto open(std::unique_ptr<InputStream> input) -> OMError override {
    input_ = std::move(input);
    if (!input_ || !input_->isValid()) return OM_IO_INVALID_STREAM;
    data_start_ = input_->tell();
    resetBuffer(data_start_);

    // Ahead of the first major sync there is nothing a decoder can use.
    if (!syncForward()) return OM_FORMAT_PARSE_FAILED;
    const auto first = truehd::readMajorSync(available());
    if (!first) return OM_FORMAT_PARSE_FAILED;
    info_ = *first;
    data_start_ = currentPos();

    Track track;
    track.index = 0;
    track.format.type = OM_MEDIA_AUDIO;
    track.format.codec_id = OM_CODEC_TRUEHD;
    track.format.audio.sample_rate = info_.sample_rate;
    track.format.audio.channels = info_.channels;
    if (info_.atmos) track.format.profile = OM_PROFILE_TRUEHD_ATMOS;
    track.time_base = {1, static_cast<int32_t>(info_.sample_rate)};
    track.bitrate = info_.peak_bitrate;
    track.duration = estimateDuration();
    tracks_.push_back(std::move(track));
    metadata_.clear();

    return seekTo(data_start_, 0, true) ? OM_SUCCESS : OM_IO_SEEK_FAILED;
  }

  void close() override {
    BaseDemuxer::close();
    buffer_.clear();
    buffer_at_ = 0;
    index_.clear();
    next_pts_ = 0;
    exact_ = true;
  }

  auto readPacket() -> Result<Packet, OMError> override {
    if (!input_) return Err(OM_COMMON_NOT_INITIALIZED);

    for (;;) {
      if (!fill(truehd::ACCESS_UNIT_HEADER_SIZE)) return Err(OM_FORMAT_END_OF_FILE);
      auto header = truehd::readAccessUnitHeader(available());
      if (!header || !fill(header->size)) {
        // A unit running past the end is a truncated file, and nothing follows it.
        if (header && eof_) return Err(OM_FORMAT_END_OF_FILE);
        if (!resync()) return Err(OM_FORMAT_END_OF_FILE);
        continue;
      }

      const std::span<const uint8_t> unit = available().first(header->size);
      // Again with the whole unit in hand: read off the end of the buffer, the header alone
      // cannot see whether a major sync follows it.
      header = truehd::readAccessUnitHeader(unit);
      size_t sync_size = 0;
      if (header->major_sync) {
        const auto info = truehd::readMajorSync(unit);
        if (!info) {
          if (!resync()) return Err(OM_FORMAT_END_OF_FILE);
          continue;
        }
        info_ = *info;
        sync_size = info->major_sync_size;
      }
      if (!truehd::checkAccessUnit(unit, sync_size, info_.substreams)) {
        if (!resync()) return Err(OM_FORMAT_END_OF_FILE);
        continue;
      }

      const int64_t pos = currentPos();
      if (header->major_sync && exact_ && (index_.empty() || index_.back().pts < next_pts_)) {
        index_.push_back({next_pts_, pos});
      }

      Packet packet;
      packet.allocate(unit.size());
      std::memcpy(packet.bytes.data(), unit.data(), unit.size());
      packet.stream_index = 0;
      packet.pos = pos;
      packet.pts = next_pts_;
      packet.dts = next_pts_;
      packet.duration = info_.samples_per_unit;
      packet.is_keyframe = header->major_sync;

      next_pts_ += info_.samples_per_unit;
      buffer_at_ += unit.size();
      return Ok(std::move(packet));
    }
  }

  auto seek(int32_t stream_idx, int64_t timestamp, SeekMode /*mode*/) -> OMError override {
    if (tracks_.empty()) return OM_COMMON_NOT_INITIALIZED;
    if (timestamp < 0) return OM_COMMON_INVALID_ARGUMENT;

    const int64_t rate = info_.sample_rate;
    const int64_t target = stream_idx < 0 ? timestamp * rate / 1'000'000 : timestamp;
    if (target == 0) return seekTo(data_start_, 0, true) ? OM_SUCCESS : OM_IO_SEEK_FAILED;
    if (!input_->canSeek()) return OM_IO_SEEK_FAILED;

    // The last indexed major sync at or before the target. Exact when the target lies before
    // the furthest one read; beyond it, the remainder is estimated from there.
    auto it = std::upper_bound(index_.begin(), index_.end(), target,
                               [](int64_t t, const SyncPoint& p) { return t < p.pts; });
    if (it != index_.begin() && it != index_.end()) {
      const SyncPoint& point = *std::prev(it);
      return seekTo(point.pos, point.pts, true) ? OM_SUCCESS : OM_IO_SEEK_FAILED;
    }

    const SyncPoint base = it == index_.begin() ? SyncPoint{0, data_start_} : index_.back();
    const double bytes_per_sample = averageBytesPerSample();
    if (bytes_per_sample <= 0.0) {
      return seekTo(base.pos, base.pts, true) ? OM_SUCCESS : OM_IO_SEEK_FAILED;
    }

    int64_t guess = base.pos + static_cast<int64_t>(static_cast<double>(target - base.pts) *
                                                    bytes_per_sample);
    const int64_t size = input_->size();
    if (size > 0) guess = std::min(guess, size - 1);
    resetBuffer(guess);
    if (!input_->seek(guess, Whence::BEG) || !syncForward()) {
      // Nothing decodable lies past the estimate; the last known point is the best there is.
      return seekTo(base.pos, base.pts, true) ? OM_SUCCESS : OM_IO_SEEK_FAILED;
    }

    // Timed from where the search landed, rounded to whole access units.
    const int64_t landed = currentPos();
    const int64_t unit = info_.samples_per_unit;
    const auto samples = static_cast<int64_t>(static_cast<double>(landed - base.pos) /
                                              bytes_per_sample);
    next_pts_ = base.pts + (samples + unit / 2) / unit * unit;
    exact_ = false;
    return OM_SUCCESS;
  }

private:
  auto available() const -> std::span<const uint8_t> {
    return std::span<const uint8_t>(buffer_).subspan(buffer_at_);
  }

  auto currentPos() const -> int64_t { return buffer_pos_ + static_cast<int64_t>(buffer_at_); }

  void resetBuffer(int64_t pos) {
    buffer_.clear();
    buffer_at_ = 0;
    buffer_pos_ = pos;
    eof_ = false;
  }

  auto seekTo(int64_t pos, int64_t pts, bool exact) -> bool {
    resetBuffer(pos);
    next_pts_ = pts;
    exact_ = exact;
    return input_->seek(pos, Whence::BEG);
  }

  // At least `count` unread bytes in the buffer, or false at the end of the stream.
  auto fill(size_t count) -> bool {
    while (buffer_.size() - buffer_at_ < count) {
      if (eof_) return false;
      if (buffer_at_ > 0) {
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(buffer_at_));
        buffer_pos_ += static_cast<int64_t>(buffer_at_);
        buffer_at_ = 0;
      }
      const size_t old_size = buffer_.size();
      buffer_.resize(old_size + std::max(READ_CHUNK, count));
      const size_t got = input_->read(std::span<uint8_t>(buffer_).subspan(old_size));
      buffer_.resize(old_size + got);
      if (got == 0) eof_ = true;
    }
    return true;
  }

  // Moves to the next access unit carrying a valid major sync, at or after the current one.
  auto syncForward() -> bool {
    constexpr size_t NEED = truehd::ACCESS_UNIT_HEADER_SIZE + truehd::MAJOR_SYNC_MIN_SIZE + 32;
    for (;;) {
      if (!fill(NEED) && available().size() < NEED) {
        // Short tail: one last look at what is there.
        const size_t found = truehd::findMajorSync(available());
        if (found >= available().size()) return false;
        buffer_at_ += found;
        return true;
      }
      const std::span<const uint8_t> bytes = available();
      const size_t found = truehd::findMajorSync(bytes);
      if (found < bytes.size()) {
        buffer_at_ += found;
        return true;
      }
      // Keep the tail that may hold the start of a unit cut off by the end of the buffer.
      buffer_at_ += bytes.size() - std::min(bytes.size(), NEED);
      if (!fill(available().size() + 1)) return false;
    }
  }

  // Framing was lost: the stream picks up at the next major sync, and the time between is
  // unknown, so the position is estimated no longer exact.
  auto resync() -> bool {
    const int64_t lost_at = currentPos();
    buffer_at_ += 1;
    if (!syncForward()) return false;
    const double bytes_per_sample = averageBytesPerSample();
    if (bytes_per_sample > 0.0) {
      const int64_t unit = info_.samples_per_unit;
      const auto skipped = static_cast<int64_t>(
          static_cast<double>(currentPos() - lost_at) / bytes_per_sample);
      next_pts_ += skipped / unit * unit;
    }
    exact_ = false;
    return true;
  }

  // From the furthest exact point indexed, or the peak rate before any.
  auto averageBytesPerSample() const -> double {
    if (!index_.empty() && index_.back().pts > 0) {
      return static_cast<double>(index_.back().pos - data_start_) /
             static_cast<double>(index_.back().pts);
    }
    if (info_.peak_bitrate > 0 && info_.sample_rate > 0) {
      return static_cast<double>(info_.peak_bitrate) / 8.0 / info_.sample_rate;
    }
    return 0.0;
  }

  // Reads the first stretch of the stream to learn its average rate, which with the file size
  // gives the length. Indexes what it passes on the way.
  auto estimateDuration() -> int64_t {
    const int64_t size = input_->size();
    if (size <= 0 || !input_->canSeek()) return 0;

    int64_t probed = 0;
    while (probed < static_cast<int64_t>(PROBE_BYTES)) {
      auto packet = readPacket();
      if (!packet) break;
      probed += static_cast<int64_t>(packet.unwrap().bytes.size());
    }
    if (eof_ && buffer_at_ >= buffer_.size()) return next_pts_; // read it all: exact
    const double bytes_per_sample = averageBytesPerSample();
    if (bytes_per_sample <= 0.0) return 0;
    return static_cast<int64_t>(static_cast<double>(size - data_start_) / bytes_per_sample);
  }
};

} // namespace

const FormatDescriptor FORMAT_TRUEHD = {
    .container_id = OM_CONTAINER_TRUEHD,
    .name = "truehd",
    .long_name = "Raw Dolby TrueHD",
    .demuxer_factory = [] { return std::make_unique<TrueHDDemuxer>(); },
    .muxer_factory = {},
};

} // namespace openmedia
