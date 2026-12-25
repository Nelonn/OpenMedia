#include "hw_vaapi_priv.hpp"
#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <vector>
#include <new>
#include <va/va_drmcommon.h>

using namespace openmedia;

OMVAAPIContext* HWVAAPIContext_create(OMVAAPIInit init) {
  auto* context = static_cast<OMVAAPIContext*>(std::malloc(sizeof(OMVAAPIContext)));
  if (!context) return nullptr;

  new (context) OMVAAPIContext();

  if (!context->initialize(init)) {
    context->~OMVAAPIContext();
    std::free(context);
    return nullptr;
  }

  return context;
}

void HWVAAPIContext_delete(OMVAAPIContext* context) {
  if (!context) return;
  context->~OMVAAPIContext();
  std::free(context);
}

VADisplay HWVAAPIContext_getDisplay(OMVAAPIContext* context) {
  if (!context) return nullptr;
  return context->display;
}

int HWVAAPIContext_copyToHost(OMVAAPIContext* context,
                              uint32_t surface,
                              uint8_t* y_plane,
                              uint32_t y_stride,
                              uint8_t* uv_plane,
                              uint32_t uv_stride,
                              uint32_t width,
                              uint32_t height) {
  if (!context || !context->display || !y_plane || !uv_plane || width == 0 || height == 0) return 0;

  auto& libva = openmedia::LibVA::getInstance();
  if (!libva.isLoaded() && !libva.load()) return 0;
  VADisplay display = context->display;

  if (libva.vaSyncSurface(display, surface) != VA_STATUS_SUCCESS) return 0;

  // The derived mapping goes through write-combined, tiled memory on Intel, so it only says
  // what the surface holds; a linear image filled by vaGetImage is what gets read.
  VAImage derived = {};
  derived.image_id = VA_INVALID_ID;
  uint32_t fourcc = VA_FOURCC_NV12;
  if (libva.vaDeriveImage(display, surface, &derived) == VA_STATUS_SUCCESS) {
    fourcc = derived.format.fourcc;
  }
  if (fourcc != VA_FOURCC_NV12 && fourcc != VA_FOURCC_P010 && fourcc != VA_FOURCC_P016 && fourcc != VA_FOURCC_P012) {
    if (derived.image_id != VA_INVALID_ID) libva.vaDestroyImage(display, derived.image_id);
    return 0;
  }

  VAImage image = {};
  image.image_id = VA_INVALID_ID;
  bool use_derived = true;
  {
    VAImageFormat format = {};
    format.fourcc = fourcc;
    format.byte_order = VA_LSB_FIRST;
    format.bits_per_pixel = fourcc == VA_FOURCC_NV12 ? 12 : 24;
    if (libva.vaCreateImage(display, &format, static_cast<int>(width), static_cast<int>(height), &image) == VA_STATUS_SUCCESS) {
      if (libva.vaGetImage(display, surface, 0, 0, width, height, image.image_id) == VA_STATUS_SUCCESS) {
        use_derived = false;
      } else {
        libva.vaDestroyImage(display, image.image_id);
        image.image_id = VA_INVALID_ID;
      }
    }
  }
  if (use_derived) {
    if (derived.image_id == VA_INVALID_ID) return 0;
    image = derived;
    derived.image_id = VA_INVALID_ID;
  } else if (derived.image_id != VA_INVALID_ID) {
    libva.vaDestroyImage(display, derived.image_id);
  }

  void* mapped = nullptr;
  if (libva.vaMapBuffer(display, image.buf, &mapped) != VA_STATUS_SUCCESS || !mapped) {
    libva.vaDestroyImage(display, image.image_id);
    return 0;
  }

  const uint32_t bpp = fourcc == VA_FOURCC_NV12 ? 1 : 2;
  // Chroma rows interleave Cb and Cr, so an odd width still ends on a pair.
  const uint32_t y_copy = std::min(width * bpp, y_stride);
  const uint32_t uv_copy = std::min(((width + 1) & ~1u) * bpp, uv_stride);
  const uint32_t uv_height = (height + 1) / 2;

  const auto* src = static_cast<const uint8_t*>(mapped);
  const uint8_t* src_y = src + image.offsets[0];
  const uint8_t* src_uv = src + image.offsets[1];
  for (uint32_t row = 0; row < height; ++row) {
    std::memcpy(y_plane + static_cast<size_t>(row) * y_stride, src_y + static_cast<size_t>(row) * image.pitches[0], y_copy);
  }
  for (uint32_t row = 0; row < uv_height; ++row) {
    std::memcpy(uv_plane + static_cast<size_t>(row) * uv_stride, src_uv + static_cast<size_t>(row) * image.pitches[1], uv_copy);
  }

  libva.vaUnmapBuffer(display, image.buf);
  libva.vaDestroyImage(display, image.image_id);
  return 1;
}

int HWVAAPIContext_queryDmaBufModifiers(OMVAAPIContext* context,
                                        uint32_t drm_fourcc,
                                        uint32_t width,
                                        uint32_t height,
                                        uint64_t* modifiers,
                                        int capacity) {
  if (!context || !context->display || !modifiers || capacity <= 0 || width == 0 || height == 0) return 0;
  auto& libva = openmedia::LibVA::getInstance();
  if (!libva.isLoaded() && !libva.load()) return 0;
  if (!libva.vaExportSurfaceHandle) return 0;

  constexpr uint32_t kNv12 = 0x3231564e; // DRM_FORMAT_NV12, 'NV12'
  constexpr uint32_t kP010 = 0x30313050; // DRM_FORMAT_P010, 'P010'
  if (drm_fourcc != kNv12 && drm_fourcc != kP010) return 0;
  const bool high = drm_fourcc == kP010;

  // A surface of the driver's own, exported: whatever layout it was given is
  // the one the driver reads best.
  VASurfaceAttrib attrib = {};
  attrib.type = VASurfaceAttribPixelFormat;
  attrib.flags = VA_SURFACE_ATTRIB_SETTABLE;
  attrib.value.type = VAGenericValueTypeInteger;
  attrib.value.value.i = static_cast<int>(high ? VA_FOURCC_P010 : VA_FOURCC_NV12);
  VASurfaceID surface = VA_INVALID_SURFACE;
  if (libva.vaCreateSurfaces(context->display, high ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420, width, height,
                             &surface, 1, &attrib, 1) != VA_STATUS_SUCCESS) {
    return 0;
  }
  VADRMPRIMESurfaceDescriptor descriptor = {};
  const VAStatus status =
      libva.vaExportSurfaceHandle(context->display, surface, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                  VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &descriptor);
  libva.vaDestroySurfaces(context->display, &surface, 1);
  if (status != VA_STATUS_SUCCESS) return 0;
  for (uint32_t i = 0; i < descriptor.num_objects; ++i) close(descriptor.objects[i].fd);
  if (descriptor.num_objects == 0) return 0;

  int count = 0;
  const uint64_t native = descriptor.objects[0].drm_format_modifier;
  modifiers[count++] = native;
  constexpr uint64_t kLinear = 0;
  if (native != kLinear && count < capacity) modifiers[count++] = kLinear;
  return count;
}

namespace {

auto vaProfileName(VAProfile p) -> const char* {
  switch (p) {
    case VAProfileMPEG2Simple: return "MPEG-2 Simple";
    case VAProfileMPEG2Main: return "MPEG-2 Main";
    case VAProfileH264ConstrainedBaseline: return "H.264 Constrained Baseline";
    case VAProfileH264Main: return "H.264 Main";
    case VAProfileH264High: return "H.264 High";
    case VAProfileH264High10: return "H.264 High 10";
    case VAProfileVC1Advanced: return "VC-1 Advanced";
    case VAProfileJPEGBaseline: return "JPEG Baseline";
    case VAProfileHEVCMain: return "HEVC Main";
    case VAProfileHEVCMain10: return "HEVC Main 10";
    case VAProfileHEVCMain12: return "HEVC Main 12";
    case VAProfileHEVCMain422_10: return "HEVC Main 4:2:2 10";
    case VAProfileHEVCMain444: return "HEVC Main 4:4:4";
    case VAProfileHEVCMain444_10: return "HEVC Main 4:4:4 10";
    case VAProfileVP9Profile0: return "VP9 Profile 0";
    case VAProfileVP9Profile1: return "VP9 Profile 1";
    case VAProfileVP9Profile2: return "VP9 Profile 2";
    case VAProfileVP9Profile3: return "VP9 Profile 3";
    case VAProfileAV1Profile0: return "AV1 Main";
    case VAProfileAV1Profile1: return "AV1 High";
    default: return nullptr;
  }
}

void setError(OMVAAPIExportedSurface* out, const char* what, const char* detail) {
  std::snprintf(out->error, sizeof out->error, "%s%s%s", what, detail ? ": " : "", detail ? detail : "");
}

} // namespace

int HWVAAPIContext_exportSurface(OMVAAPIContext* context, uint32_t surface, OMVAAPIExportedSurface* out) {
  if (!out) return 0;
  *out = OMVAAPIExportedSurface {};
  for (int& fd : out->fds) fd = -1;
  if (!context || !context->display) {
    setError(out, "no VA-API display", nullptr);
    return 0;
  }
  auto& libva = openmedia::LibVA::getInstance();
  if ((!libva.isLoaded() && !libva.load()) || !libva.vaSyncSurface || !libva.vaExportSurfaceHandle) {
    setError(out, "libva has no vaExportSurfaceHandle", nullptr);
    return 0;
  }
  const auto why = [&](VAStatus st) { return libva.vaErrorStr ? libva.vaErrorStr(st) : "VA error"; };
  if (const VAStatus st = libva.vaSyncSurface(context->display, surface); st != VA_STATUS_SUCCESS) {
    setError(out, "vaSyncSurface", why(st));
    return 0;
  }
  VADRMPRIMESurfaceDescriptor d = {};
  if (const VAStatus st = libva.vaExportSurfaceHandle(context->display, surface, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                                       VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &d);
      st != VA_STATUS_SUCCESS) {
    setError(out, "vaExportSurfaceHandle", why(st));
    return 0;
  }
  const uint32_t objects = std::min<uint32_t>(d.num_objects, 4);
  for (uint32_t i = 0; i < d.num_objects; ++i) {
    if (i < 4) out->fds[i] = d.objects[i].fd;
    else close(d.objects[i].fd);
  }
  out->fd_count = static_cast<int>(objects);
  if (objects == 0 || d.num_layers == 0) {
    setError(out, "the surface exported no planes", nullptr);
    return 0;
  }
  out->modifier = d.objects[0].drm_format_modifier;
  const uint32_t layers = std::min<uint32_t>(d.num_layers, 4);
  for (uint32_t i = 0; i < layers; ++i) {
    const auto& l = d.layers[i];
    if (l.num_planes != 1 || l.object_index[0] >= objects) {
      setError(out, "an unexpected surface layout", nullptr);
      return 0;
    }
    if (d.objects[l.object_index[0]].drm_format_modifier != out->modifier) {
      setError(out, "the planes have different layouts", nullptr);
      return 0;
    }
    out->layers[i] = OMVAAPIExportedLayer {l.drm_format, d.objects[l.object_index[0]].fd, l.offset[0], l.pitch[0]};
  }
  out->layer_count = static_cast<int>(layers);
  return 1;
}

const char* HWVAAPIContext_getVendor(OMVAAPIContext* context) {
  if (!context || !context->display) return "";
  auto& libva = openmedia::LibVA::getInstance();
  if ((!libva.isLoaded() && !libva.load()) || !libva.vaQueryVendorString) return "";
  const char* v = libva.vaQueryVendorString(context->display);
  return v ? v : "";
}

int HWVAAPIContext_queryDecodeProfiles(OMVAAPIContext* context, const char** names, int capacity) {
  if (!context || !context->display || !names || capacity <= 0) return 0;
  auto& libva = openmedia::LibVA::getInstance();
  if ((!libva.isLoaded() && !libva.load()) || !libva.vaMaxNumConfigProfiles || !libva.vaQueryConfigProfiles ||
      !libva.vaMaxNumConfigEntrypoints || !libva.vaQueryConfigEntrypoints) {
    return 0;
  }
  std::vector<VAProfile> profiles(static_cast<size_t>(std::max(1, libva.vaMaxNumConfigProfiles(context->display))));
  int count = 0;
  if (libva.vaQueryConfigProfiles(context->display, profiles.data(), &count) != VA_STATUS_SUCCESS) return 0;
  std::vector<VAEntrypoint> entrypoints(static_cast<size_t>(std::max(1, libva.vaMaxNumConfigEntrypoints(context->display))));
  int written = 0;
  for (int i = 0; i < count && written < capacity; ++i) {
    const char* name = vaProfileName(profiles[static_cast<size_t>(i)]);
    if (!name) continue;
    int n = 0;
    if (libva.vaQueryConfigEntrypoints(context->display, profiles[static_cast<size_t>(i)], entrypoints.data(), &n) != VA_STATUS_SUCCESS) continue;
    for (int k = 0; k < n; ++k) {
      if (entrypoints[static_cast<size_t>(k)] == VAEntrypointVLD) {
        names[written++] = name;
        break;
      }
    }
  }
  return written;
}

int HWVAAPI_isAvailable(void) {
  auto& libva = openmedia::LibVA::getInstance();
  return libva.isLoaded() || libva.load() ? 1 : 0;
}
