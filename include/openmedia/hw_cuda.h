#pragma once

#include <openmedia/macro.h>
#include <cstdint>

#if defined(__cplusplus)
extern "C" {
#endif

typedef struct OMCudaContext OMCudaContext;

typedef struct OMCudaPicture {
  uint64_t data;
  uint32_t pitch;
} OMCudaPicture;

typedef struct OMCudaInit {
  int device_index;
  void* cu_context;
} OMCudaInit;

OPENMEDIA_ABI
OMCudaContext* HWCudaContext_create(OMCudaInit init);

OPENMEDIA_ABI
void HWCudaContext_delete(OMCudaContext* context);

OPENMEDIA_ABI
void* HWCudaContext_getContext(OMCudaContext* context);

OPENMEDIA_ABI
void* HWCudaContext_getStream(OMCudaContext* context);

OPENMEDIA_ABI
void HWCudaContext_copyToHost(OMCudaContext* context,
                              OMCudaPicture* picture,
                              void* dst_y, uint32_t dst_y_pitch,
                              void* dst_uv, uint32_t dst_uv_pitch,
                              uint32_t width, uint32_t height);

// Copies each plane of a picture laid out as `format` (an OMPixelFormat: NV12,
// P010, NV16, P216, YUV444P or YUV444P16) to dst[i]. Width and height are in
// pixels; copyToHost, by contrast, knows only 4:2:0.
OPENMEDIA_ABI
void HWCudaContext_copyPlanesToHost(OMCudaContext* context,
                                    OMCudaPicture* picture,
                                    uint32_t format,
                                    uint32_t width, uint32_t height,
                                    void* const dst[3], const uint32_t dst_pitch[3]);

// Memory another API on the same GPU exported (Vulkan: VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT
// or _OPAQUE_WIN32_BIT, a dedicated allocation of `size` bytes, the whole allocation), imported
// into CUDA and mapped as one linear buffer. Pictures in it reach NVENC without a copy
// (CudaExternalPicture). The caller makes sure the other API has finished writing (a fence it waited
// for) before an encoder reads it.
typedef struct OMCudaExternalMemory OMCudaExternalMemory;

typedef enum OMCudaHandleType {
  OM_CUDA_HANDLE_OPAQUE_FD = 1,    // a POSIX file descriptor: CUDA owns it once the import worked
  OM_CUDA_HANDLE_OPAQUE_WIN32 = 2, // a Win32 NT handle: stays the caller's (CUDA keeps a reference)
  OM_CUDA_HANDLE_D3D12_RESOURCE = 3, // the NT handle of a shared, committed ID3D12Resource: stays the caller's
} OMCudaHandleType;

// Null when CUDA (or its external memory API) is not there or refuses the memory; the reason is
// logged. `dedicated`: the memory is a dedicated allocation (Vulkan's VkMemoryDedicatedAllocateInfo).
OPENMEDIA_ABI
OMCudaExternalMemory* HWCudaContext_importMemory(OMCudaContext* context, OMCudaHandleType type, int fd, void* win32_handle,
                                                 uint64_t size, int dedicated);

// The device pointer of the whole allocation (0 when it could not be mapped).
OPENMEDIA_ABI
uint64_t HWCudaExternalMemory_devicePointer(OMCudaExternalMemory* memory);

OPENMEDIA_ABI
void HWCudaExternalMemory_delete(OMCudaExternalMemory* memory);

#if defined(__cplusplus)
} // extern "C"
#endif

#if defined(__cplusplus)
#include <openmedia/video.hpp>
#include <memory>

namespace openmedia {

class OPENMEDIA_ABI CudaHardwarePicture : public HardwarePicture {
public:
  uint64_t data = 0;
  uint32_t pitch = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  OMPixelFormat format = OM_FORMAT_NV12;

  explicit CudaHardwarePicture() : HardwarePicture(HWDeviceType::CUDA) {}

  virtual auto getOMPicture() -> OMCudaPicture* = 0;
};

// A picture in imported external memory (HWCudaContext_importMemory): `data` = the memory's device
// pointer + the picture's offset, planes as NVENC takes a CUDA picture (the chroma rows right after
// `height` luma rows, `pitch` apart). It keeps the import alive while an encoder holds it.
class OPENMEDIA_ABI CudaExternalPicture final : public CudaHardwarePicture {
public:
  std::shared_ptr<OMCudaExternalMemory> memory;
  std::shared_ptr<const void> keep;  // anything else that must live while an encoder reads it
  OMCudaPicture om = {};

  auto getOMPicture() -> OMCudaPicture* override {
    om.data = data;
    om.pitch = pitch;
    return &om;
  }
};

// The deleter of a shared import.
inline auto shareCudaExternalMemory(OMCudaExternalMemory* memory) -> std::shared_ptr<OMCudaExternalMemory> {
  return std::shared_ptr<OMCudaExternalMemory>(memory, [](OMCudaExternalMemory* m) { HWCudaExternalMemory_delete(m); });
}

} // namespace openmedia
#endif
