#pragma once

#include <algorithm>
#include <memory>
#include <openmedia/format_api.hpp>
#include <openmedia/io.hpp>
#include <formats.hpp>
#include <vector>

namespace openmedia {

class BaseDemuxer : public Demuxer {
protected:
  std::unique_ptr<InputStream> input_;
  std::vector<Track> tracks_;
  Dictionary metadata_;
  std::vector<Chapter> chapters_;
  // See selectTracks(); empty is all of them.
  std::vector<int32_t> selected_tracks_;

  auto isSelected(int32_t index) const -> bool {
    return selected_tracks_.empty() ||
           std::find(selected_tracks_.begin(), selected_tracks_.end(), index) != selected_tracks_.end();
  }

public:
  BaseDemuxer() = default;
  ~BaseDemuxer() override = default;

  void close() override {
    input_.reset();
    tracks_.clear();
    metadata_.clear();
    chapters_.clear();
    selected_tracks_.clear();
  }

  auto tracks() const -> const std::vector<Track>& override {
    return tracks_;
  }

  auto metadata() const -> const Dictionary& override {
    return metadata_;
  }

  auto chapters() const -> const std::vector<Chapter>& override {
    return chapters_;
  }
};

class BaseMuxer : public Muxer {
protected:
  std::unique_ptr<OutputStream> output_;
  std::vector<Track> tracks_;
  bool opened_ = false;
  bool finalized_ = false;

public:
  BaseMuxer() = default;
  ~BaseMuxer() override = default;

  void close() override {
    if (opened_ && !finalized_) {
      finalize();
    }
    output_.reset();
    tracks_.clear();
    opened_ = false;
    finalized_ = false;
  }

  auto tracks() const -> const std::vector<Track>& {
    return tracks_;
  }
};

} // namespace openmedia
