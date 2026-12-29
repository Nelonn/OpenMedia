#pragma once

#include <functional>
#include <span>
#include <string>
#include <vector>
#include <openmedia/error.h>
#include <openmedia/format_defs.h>
#include <openmedia/io.hpp>
#include <openmedia/macro.h>
#include <openmedia/packet.hpp>
#include <openmedia/result.hpp>
#include <openmedia/track.hpp>
#include <openmedia/log.hpp>

namespace openmedia {

// A chapter mark. Times are in microseconds on the presentation timeline the tracks share.
struct OPENMEDIA_ABI Chapter {
  int64_t start_us = 0;
  // Where the chapter ends; -1 when it runs to the next chapter, or to the end of the file.
  int64_t end_us = -1;
  // UTF-8.
  std::string title;
};

enum class SeekMode : uint8_t {
  PREVIOUS_SYNC = 0,
  NEXT_SYNC = 1,
  CLOSEST_SYNC = 2,
  DONT_SYNC = 3,
};

class OPENMEDIA_ABI Demuxer {
public:
  virtual ~Demuxer() = default;

  virtual auto open(std::unique_ptr<InputStream> input) -> OMError = 0;
  virtual void close() = 0;

  virtual auto tracks() const -> const std::vector<Track>& = 0;

  // Metadata describing the file as a whole - title, artist, cover art and so
  // on. Per-track metadata lives on Track itself.
  virtual auto metadata() const -> const Dictionary& = 0;

  virtual auto readPacket() -> Result<Packet, OMError> = 0;

  // When stream_idx is < 0 then timestamp is in microseconds (us), otherwise timestamp is in track time base
  virtual auto seek(int32_t stream_idx, int64_t timestamp, SeekMode mode = SeekMode::PREVIOUS_SYNC) -> OMError = 0;

  // The file's chapters in presentation order, empty when it has none.
  virtual auto chapters() const -> const std::vector<Chapter>& {
    static const std::vector<Chapter> none;
    return none;
  }

  // Has readPacket() hand out the packets of these tracks alone, stepping over the others without
  // reading them: the subtitles of a film are a few kilobytes among gigabytes of pictures. Empty is
  // every track again. Seeking still follows the picture. Where a format cannot step over anything
  // this is OM_COMMON_NOT_IMPLEMENTED, and the packets of every track keep coming.
  virtual auto selectTracks(std::span<const int32_t> indices) -> OMError {
    return indices.empty() ? OM_SUCCESS : OM_COMMON_NOT_IMPLEMENTED;
  }
};

class OPENMEDIA_ABI Muxer {
public:
  virtual ~Muxer() = default;

  virtual auto open(std::unique_ptr<OutputStream> output) -> OMError = 0;
  virtual void close() = 0;

  virtual auto addTrack(const Track& track) -> int32_t = 0;
  virtual auto writePacket(const Packet& packet) -> OMError = 0;
  virtual auto finalize() -> OMError = 0;

  // Metadata describing the file as a whole, under the keys of metadata_keys.hpp: title, artist,
  // cover art and so on. Per-track metadata goes in with Track itself. Replaces what an earlier
  // call set. A format that writes its header up front takes it only before the first packet;
  // one with nowhere to keep it at all returns OM_COMMON_NOT_IMPLEMENTED.
  virtual auto setMetadata(const Dictionary& metadata) -> OMError {
    (void) metadata;
    return OM_COMMON_NOT_IMPLEMENTED;
  }

  // Chapter marks for the file, replacing what an earlier call set. Same timing rules as
  // setMetadata(); a format without chapters returns OM_COMMON_NOT_IMPLEMENTED.
  virtual auto setChapters(std::span<const Chapter> chapters) -> OMError {
    (void) chapters;
    return OM_COMMON_NOT_IMPLEMENTED;
  }

  // How to write the file, under the keys of muxer_options.hpp. Before the first packet. Keys a
  // format has no use for are ignored; a value it cannot take is OM_COMMON_INVALID_ARGUMENT.
  virtual auto setOptions(const Dictionary& options) -> OMError {
    (void) options;
    return OM_SUCCESS;
  }

  // Writes out what has been buffered so far as a unit of its own: a fragment of a fragmented MP4,
  // a cluster of Matroska. For a live encoder closing a segment on its own schedule. A format
  // that buffers nothing has nothing to do.
  virtual auto flush() -> OMError {
    return OM_SUCCESS;
  }
};

struct OPENMEDIA_ABI FormatDescriptor {
  OMContainerId container_id = OM_CONTAINER_NONE;
  std::string_view name;
  std::string_view long_name;
  std::function<std::unique_ptr<Demuxer>()> demuxer_factory = {};
  std::function<std::unique_ptr<Muxer>()> muxer_factory = {};
  // The file name extensions the format is written with, lower case without the dot, separated
  // by commas, the usual one first ("tif,tiff"). Empty for formats that are not files of their
  // own or have no settled extension.
  std::string_view extensions = {};

  auto isDemuxing() const noexcept -> bool {
    return demuxer_factory != nullptr;
  }

  auto isMuxing() const noexcept -> bool {
    return muxer_factory != nullptr;
  }

  // Whether `path_or_extension` ("shot.0001.EXR", ".exr" or "exr") ends in one of `extensions`,
  // any case.
  auto hasExtension(std::string_view path_or_extension) const noexcept -> bool;
};

} // namespace openmedia
