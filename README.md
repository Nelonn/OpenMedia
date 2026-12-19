# OpenMedia

**Open Media codecs abstraction** - A modern, modular multimedia framework with a clean C++ API.

## Overview

OpenMedia is a next-generation multimedia library designed to provide decoding, encoding, and demuxing capabilities for
audio, video, and image formats. Built with modern C++20, it offers a flexible plugin-style architecture for codec
integration while maintaining a simple, intuitive API.

> **Note:** Not all codecs currently support encoding yet and is currently a work in progress.
> The library currently focuses on decoding and demuxing.

### Key Features

- Audio Codecs: AAC, ALAC, FLAC, Opus, Vorbis, MP3, AAC, PCM, and more
- Video Codecs: AV1, H.264/AVC, H.265/HEVC, H.266/VVC, EVC, VP8, VP9, and more
- Image Formats: PNG, JPEG, WebP, GIF, BMP, TIFF, TGA, DNG
- Container Support - Matroska (MKV/MKA/WebM), MP4, Ogg, Wav, and more
- Modular Architecture - Enable/disable codecs at compile-time via CMake options
- Hardware Acceleration - Support for Vulkan Video, DirectX 11/12 Video, VA-API
- Modern C++20 API - Clean, type-safe interfaces, exception-free, rtti-free
- Example Player - SDL3-based reference player

---

## Implemented Codecs

### Audio Codecs

**Status:** ✅ Implemented | 🔧 Planned

| Codec    | Decoding | Encoding | Backends                |
|----------|:--------:|:--------:|-------------------------|
| AAC      |    ✅    |    ✅    | libfdk-aac, WMF, FFmpeg |
| ALAC     |    ✅    |    ✅    | libalac, FFmpeg         |
| FLAC     |    ✅    |    ✅    | libFLAC, FFmpeg         |
| Opus     |    ✅    |    ✅    | libopus, FFmpeg         |
| Vorbis   |    ✅    |    ✅    | libvorbis, FFmpeg       |
| MP3      |    ✅    |    🔧    | minimp3, WMF, FFmpeg    |
| WAV/PCM  |    ✅    |    ✅    | OpenMedia               |
| AC3/EAC3 |    ✅    |    -     | OpenMedia, FFmpeg       |
| TrueHD   |    ✅    |    -     | FFmpeg                  |

TrueHD can also be passed through to an HDMI receiver undecoded: `createSpdifPacker()`
(`openmedia/spdif.hpp`) wraps its access units into IEC 61937 MAT bursts.

### Video Codecs

**Status:** ✅ Implemented | 🔧 Planned

| Codec        | Decoding | Encoding | Backends                      |
|--------------|:--------:|:--------:|-------------------------------|
| AV1          |    ✅    |    ✅    | Hardware, dav1d               |
| VP8/VP9      |    ✅    |    ✅    | Hardware, libvpx              |
| H264/AVC     |    ✅    |    ✅    | Hardware, OpenH264, FFmpeg    |
| H265/HEVC    |    ✅    |    ✅    | Hardware, FFmpeg              |
| H266/VVC     |    ✅    |    🔧    | FFmpeg                        |
| Apple ProRes |    ✅    |    🔧    | Apple Hardware + FFmpeg only  |
| EVC          | Untested | Untested | xevd, xeve                    |

### Image Codecs

**Status:** ✅ Implemented | 🔧 Planned

| Codec | Decoding | Encoding | Backends                                      |
|-------|:--------:|:--------:|-----------------------------------------------|
| PNG   |    ✅    |    ✅    | Portable Network Graphics (decoder & demuxer) |
| JPEG  |    ✅    |    🔧    | Joint Photographic Experts Group              |
| WebP  |    ✅    |    ✅    | Modern image format by Google                 |
| GIF   |    ✅    |    🔧    | Graphics Interchange Format                   |
| BMP   |    ✅    |    🔧    | Bitmap image format                           |
| TIFF  |    ✅    |    🔧    | Tagged Image File Format                      |
| TGA   |    ✅    |    🔧    | Truevision TARGA                              |
| EXR   |    🔧    |    🔧    | OpenEXR                                       |
| DDS   |    ✅    |    🔧    | tinyddsloader, bcdec                          |
| HDR   |    ✅    |    🔧    | HDR                                           |
| DNG   |    ✅    |    🔧    | Digital Negative (RAW image format)           |

---

### Hardware Acceleration

OpenMedia provides interfaces for hardware-accelerated decoding and encoding:

**Status:** ✅ Implemented | 🔧 Planned

| API              |         Status          | Platform      | 
|------------------|:-----------------------:|---------------|
| VideoToolbox     |          Done           | macOS         |
| VA-API           |          Done           | Linux         |
| AMF              |          Done           | Windows       |
| Vulkan Video     | Unstable (at least AMD) | Windows/Linux |
| DirectX 11 Video |          Done           | Windows       |
| DirectX 12 Video |          Done           | Windows       |
| NVDEC            |          Done           | Windows/Linux |
| NVENC            |          Done           | Windows/Linux |
| Intel® Media SDK |           🔧            | Windows       |
| MediaCodec       |        Untested         | Android       |

---

### Container Formats

**Status:** ✅ Implemented | 🔧 Planned

| Format                  | Demuxing | Muxing | Description                             |
|-------------------------|:--------:|:------:|-----------------------------------------|
| Matroska (MKV/MKA/WebM) |    ✅    |   ✅   | Matroska container (libwebm)            |
| MP4/MOV/M4A (BMFF)      |    ✅    |   🔧   | ISO Base Media File Format              |
| MOV/QuickTime (BMFF)    |    ✅    |   🔧   | Apple QuickTime format                  |
| MPEG-DASH               |    ✅    |   -    | MPD, fragmented MP4 segments            |
| HLS                     |    ✅    |   -    | M3U8 playlists, fMP4 and MPEG-TS segments |
| Ogg                     |    ✅    |   ✅   | Ogg container                           |
| WAV                     |    ✅    |   ✅   | WAV container                           |
| FLAC                    |    ✅    |   ✅   | FLAC container                          |
| MP3                     |    ✅    |   🔧   | MP3 container                           |
| AVI                     |    🔧    |   -    | Audio Video Interleave                  |

---

## Building

### Requirements

- CMake 3.22+
- [UniDeps](https://github.com/Nelonn/unideps) on `PATH` (fetches and builds the codec libraries listed in
  `unideps.toml` during CMake configure)
- C++20 compatible compiler (Clang, MSVC, GCC)

### Example Build

```bash
cmake -S . -B build -DOPENMEDIA_EXAMPLES=ON
cmake --build build
```

Codecs are switched on and off with the `OPENMEDIA_*` options in [Options.cmake](Options.cmake).

### Using an installed OpenMedia

```cmake
find_package(OpenMedia 0.1 REQUIRED)
target_link_libraries(app PRIVATE OpenMedia::OpenMedia)
```

The library version is available at compile time from `<openmedia/version.h>` (`OPENMEDIA_VERSION_STRING`).

---

## Usage Example

```cpp
#include <openmedia/codec_api.hpp>
#include <openmedia/format_detector.hpp>
#include <openmedia/codec_registry.hpp>
#include <openmedia/format_registry.hpp>

using namespace openmedia;

int main() {
    // Initialize registries
    CodecRegistry codec_registry;
    FormatRegistry format_registry;
    FormatDetector format_detector;
    
    // Register built-in codecs and formats
    registerBuiltInCodecs(&codec_registry);
    registerBuiltInFormats(&format_registry);
    format_detector.addAllStandard();
    
    // Create decoder for a specific codec
    auto decoder = codec_registry.createDecoder(OM_CODEC_AV1);
    if (decoder) {
        DecoderOptions options;
        options.format = /* ... */;
        decoder->configure(options);
        
        auto result = decoder->decode(packet);
        if (result.isOk()) {
            auto frames = result.unwrap();
            // Process decoded frames...
        }
    }
    
    return 0;
}
```

---

## License

OpenMedia itself is released under the MIT License, see [LICENSE](LICENSE).

The codec libraries it links keep their own licenses, and some formats are covered by patents. If you
redistribute a build, check what you enabled:

- **FDK-AAC** (`OPENMEDIA_FDK_AAC`, off by default) uses a license that is not considered free and restricts
  redistribution.
- **OpenH264** is loaded at runtime; Cisco covers the H.264 patent royalties only when the prebuilt binary is
  downloaded from Cisco, not when you build or ship your own.
- **FFmpeg** (`OPENMEDIA_FFMPEG`, on by default on Linux) is loaded at runtime from the system and is LGPL or
  GPL depending on how it was built. H.264, H.265 and other formats it decodes may require patent licenses.
- Hardware backends (VA-API, DirectX, VideoToolbox, AMF, NVIDIA, Vulkan Video) use the codecs licensed by the
  OS or the GPU vendor.

---

## Contributing

Contributions are welcome! Whether it's adding new codecs, improving existing implementations, or fixing bugs, please
feel free to submit issues and pull requests.

---
