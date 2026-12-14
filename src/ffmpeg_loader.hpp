#pragma once

#include <openmedia/log.hpp>
#include <util/dynamic_loader.hpp>
#include <filesystem>

namespace openmedia {

// FFmpeg structs are accessed directly. Even a library with all the right
// symbols is unsafe if its ABI differs from the headers used at build time.
template<typename Bind>
auto loadFFmpegLibrary(DynamicLoader& library, const std::string& component, unsigned major, Bind bind) -> bool {
#if defined(_WIN32)
  const auto versioned = std::format("{}-{}.dll", component, major);
  const auto plain = component + ".dll";
#elif defined(__APPLE__)
  const auto versioned = std::format("lib{}.{}.dylib", component, major);
  const auto plain = "lib" + component + ".dylib";
#else
  const auto versioned = std::format("lib{}.so.{}", component, major);
  const auto plain = "lib" + component + ".so";
#endif

  const auto tryLoad = [&](const std::string& name) {
    DynamicLoader candidate;
#if defined(_WIN32)
    std::filesystem::path path(std::u8string(name.begin(), name.end()));
    if (path.is_absolute()) {
      // LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR needs native separators for sibling DLLs.
      candidate.openAbsolute(path.make_preferred().native());
    } else
#endif
    {
      candidate.open(name);
    }
    if (!candidate.success()) return false;

    auto version = candidate.getProcAddress<unsigned (*)()>((component + "_version").c_str());
    if (!version || (version() >> 16) != major) {
      log(OM_CATEGORY_NONE, OM_LEVEL_WARNING, "FFmpeg rejected {} (expected ABI {})", name, major);
      return false;
    }
    if (!bind([&]<typename T>(T& fn, const char* symbol) {
          fn = candidate.getProcAddress<T>(symbol);
          if (!fn) log(OM_CATEGORY_NONE, OM_LEVEL_WARNING, "FFmpeg missing {} in {}", symbol, name);
          return fn != nullptr;
        })) return false;
    library = std::move(candidate);
    return true;
  };

  for (const auto& name : {versioned, plain}) {
#ifdef OPENMEDIA_FFMPEG_RUNTIME_DIR
    if (tryLoad(OPENMEDIA_FFMPEG_RUNTIME_DIR "/" + name)) return true;
#endif
    if (tryLoad(name)) return true;
  }
  log(OM_CATEGORY_NONE, OM_LEVEL_WARNING, "FFmpeg could not load {} or a compatible {}", versioned, plain);
  return false;
}

} // namespace openmedia
