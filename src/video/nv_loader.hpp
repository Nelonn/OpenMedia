#pragma once

#include <memory>
#include <mutex>
#include <openmedia/log.hpp>

// ffnvcodec's loader prints every library or symbol it cannot load to stderr unless told
// otherwise. A machine without NVIDIA's driver (no libcuda) is the common case, not an error, so it
// stays quiet; NVLoader says what is missing when the driver is there but incomplete.
#define FFNV_LOG_FUNC(logctx, msg, ...)
#define FFNV_DEBUG_LOG_FUNC(logctx, msg, ...)
#include <dynlink_loader.h>

namespace openmedia {

class NVLoader {
public:
  static auto getInstance() -> NVLoader& {
    static NVLoader instance;
    return instance;
  }

  auto cuda() -> CudaFunctions* { return cuda_funcs_; }
  auto cuvid() -> CuvidFunctions* { return cuvid_funcs_; }
  auto nvenc() -> NvencFunctions* { return nvenc_funcs_; }

  // Loads the CUDA driver, then NVDEC's and NVENC's libraries. Tried once: a machine without the
  // driver neither retries on every decoder or encoder nor logs (no NVIDIA GPU is not an error).
  auto load() -> bool {
    std::lock_guard<std::mutex> lock(mutex_);
    if (tried_) return loaded_;
    tried_ = true;

    if (cuda_load_functions(&cuda_funcs_, nullptr) < 0) return false;

    if (cuvid_load_functions(&cuvid_funcs_, nullptr) < 0) {
      openmedia::log(OM_CATEGORY_HARDWARE, OM_LEVEL_WARNING, "NVIDIA: the CUDA driver loads, but its NVDEC library does not");
    }

    if (nvenc_load_functions(&nvenc_funcs_, nullptr) < 0) {
      openmedia::log(OM_CATEGORY_HARDWARE, OM_LEVEL_WARNING, "NVIDIA: the CUDA driver loads, but its NVENC library does not");
    }

    loaded_ = true;
    return true;
  }

private:
  NVLoader() = default;
  ~NVLoader() {
    if (nvenc_funcs_) nvenc_free_functions(&nvenc_funcs_);
    if (cuvid_funcs_) cuvid_free_functions(&cuvid_funcs_);
    if (cuda_funcs_) cuda_free_functions(&cuda_funcs_);
  }

  CudaFunctions* cuda_funcs_ = nullptr;
  CuvidFunctions* cuvid_funcs_ = nullptr;
  NvencFunctions* nvenc_funcs_ = nullptr;
  bool tried_ = false;
  bool loaded_ = false;
  std::mutex mutex_;
};

} // namespace openmedia
