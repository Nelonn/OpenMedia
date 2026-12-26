#include <openmedia/format_registry.hpp>
#include <formats.hpp>

namespace openmedia {

FormatRegistry::FormatRegistry() = default;
FormatRegistry::~FormatRegistry() = default;

auto FormatRegistry::registerFormat(const FormatDescriptor* descriptor, bool replace) noexcept -> bool {
  if (!descriptor || descriptor->container_id == OM_CONTAINER_NONE) return false;
  auto& place = format_table[descriptor->container_id];
  if (place != nullptr && !replace) return false;
  place = descriptor;
  return true;
}

auto FormatRegistry::getFormat(OMContainerId format_id) const noexcept -> const FormatDescriptor* {
  auto it = format_table.find(format_id);
  return (it != format_table.end()) ? it->second : nullptr;
}

auto FormatRegistry::getAllFormats() const -> std::vector<const FormatDescriptor*> {
  std::vector<const FormatDescriptor*> result;
  result.reserve(format_table.size());
  for (const auto& [id, descriptor] : format_table) {
    result.push_back(descriptor);
  }
  return result;
}

auto FormatRegistry::createDecoder(OMContainerId format_id) const noexcept -> std::unique_ptr<Demuxer> {
  auto [begin, end] = format_table.equal_range(format_id);
  for (auto it = begin; it != end; ++it) {
    const auto* descriptor = it->second;
    if (descriptor->isDemuxing()) {
      return descriptor->demuxer_factory();
    }
  }
  return {};
}

auto FormatRegistry::createEncoder(OMContainerId format_id) const noexcept -> std::unique_ptr<Muxer> {
  auto [begin, end] = format_table.equal_range(format_id);
  for (auto it = begin; it != end; ++it) {
    const auto* descriptor = it->second;
    if (descriptor->isMuxing()) {
      return descriptor->muxer_factory();
    }
  }
  return {};
}

namespace {

// The extension of a path, or the argument itself when it has no dot (".exr" and "exr" alike).
auto extensionOf(std::string_view path) -> std::string_view {
  const size_t slash = path.find_last_of("/\\");
  const std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
  const size_t dot = name.find_last_of('.');
  return dot == std::string_view::npos ? name : name.substr(dot + 1);
}

auto equalsLower(std::string_view a, std::string_view lower) -> bool {
  if (a.size() != lower.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    char c = a[i];
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    if (c != lower[i]) return false;
  }
  return true;
}

} // namespace

auto FormatDescriptor::hasExtension(std::string_view path_or_extension) const noexcept -> bool {
  const std::string_view ext = extensionOf(path_or_extension);
  if (ext.empty()) return false;
  std::string_view list = extensions;
  while (!list.empty()) {
    const size_t comma = list.find(',');
    if (equalsLower(ext, list.substr(0, comma))) return true;
    if (comma == std::string_view::npos) break;
    list.remove_prefix(comma + 1);
  }
  return false;
}

auto FormatRegistry::getFormatByExtension(std::string_view path_or_extension) const noexcept -> const FormatDescriptor* {
  // Several descriptors can claim an extension (MP4 and MOV share none, but a build may register
  // a replacement); the one that can mux wins, then any.
  const FormatDescriptor* found = nullptr;
  for (const auto& [id, descriptor] : format_table) {
    if (!descriptor->hasExtension(path_or_extension)) continue;
    if (descriptor->isMuxing()) return descriptor;
    if (found == nullptr) found = descriptor;
  }
  return found;
}

auto FormatRegistry::hasFormat(OMContainerId format_id) const noexcept -> bool {
  return format_table.contains(format_id);
}

auto FormatRegistry::hasDemuxer(OMContainerId format_id) const noexcept -> bool {
  auto [begin, end] = format_table.equal_range(format_id);
  return std::any_of(begin, end, [](const auto& pair) {
    return pair.second->isDemuxing();
  });
}

auto FormatRegistry::hasMuxer(OMContainerId format_id) const noexcept -> bool {
  auto [begin, end] = format_table.equal_range(format_id);
  return std::any_of(begin, end, [](const auto& pair) {
    return pair.second->isMuxing();
  });
}

void registerBuiltInFormats(FormatRegistry* registry) noexcept {
  if (!registry) return;

  // Container formats
  registry->registerFormat(&FORMAT_BMFF);
  registry->registerFormat(&FORMAT_BMFF_MOV);
  registry->registerFormat(&FORMAT_BMFF_M4A);
#if defined(OPENMEDIA_STREAMING)
  registry->registerFormat(&FORMAT_DASH);
  registry->registerFormat(&FORMAT_HLS);
#endif
#if defined(OPENMEDIA_MATROSKA)
  registry->registerFormat(&FORMAT_MATROSKA);
#endif
#if defined(__ANDROID__)
  registry->registerFormat(&FORMAT_MEDIAEXTRACTOR);
#endif
#if defined(OPENMEDIA_AVFORMAT)
  registry->registerFormat(&FORMAT_FFMPEG_BMFF);
  registry->registerFormat(&FORMAT_FFMPEG_MATROSKA);
#endif

  // Audio formats
#if defined(OPENMEDIA_MP3)
  registry->registerFormat(&FORMAT_MP3);
#endif
#if defined(OPENMEDIA_WAV)
  registry->registerFormat(&FORMAT_WAV);
#endif
#if defined(OPENMEDIA_FLAC)
  registry->registerFormat(&FORMAT_FLAC);
#endif
#if defined(OPENMEDIA_OGG)
  registry->registerFormat(&FORMAT_OGG);
#endif
  registry->registerFormat(&FORMAT_TRUEHD);

  // Image formats
#if defined(OPENMEDIA_PNG)
  registry->registerFormat(&FORMAT_PNG);
#endif
#if defined(OPENMEDIA_JPEG)
  registry->registerFormat(&FORMAT_JPEG);
#endif
#if defined(OPENMEDIA_WEBP)
  registry->registerFormat(&FORMAT_WEBP);
#endif
#if defined(OPENMEDIA_GIF)
  registry->registerFormat(&FORMAT_GIF);
#endif
#if defined(OPENMEDIA_TGA)
  registry->registerFormat(&FORMAT_TGA);
#endif
#if defined(OPENMEDIA_BMP)
  registry->registerFormat(&FORMAT_BMP);
#endif
#if defined(OPENMEDIA_TIFF)
  registry->registerFormat(&FORMAT_TIFF);
#endif
  registry->registerFormat(&FORMAT_ICNS);
#if defined(OPENMEDIA_DDS)
  registry->registerFormat(&FORMAT_DDS);
#endif
#if defined(OPENMEDIA_EXR)
  registry->registerFormat(&FORMAT_EXR);
#endif
#if defined(OPENMEDIA_DPX)
  registry->registerFormat(&FORMAT_DPX);
  registry->registerFormat(&FORMAT_CINEON);
#endif
#if defined(OPENMEDIA_PNM)
  registry->registerFormat(&FORMAT_PNM);
  registry->registerFormat(&FORMAT_PFM);
#endif
#if defined(OPENMEDIA_HDR)
  registry->registerFormat(&FORMAT_HDR);
#endif
#if defined(OPENMEDIA_DNG)
  registry->registerFormat(&FORMAT_DNG);
#endif
}

} // namespace openmedia
