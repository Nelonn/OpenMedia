# Clips in tests/data are made with ffmpeg; each test says how in its own source.

add_executable(vaapi_h265_bottom_edge vaapi_h265_bottom_edge.cpp)
target_link_libraries(vaapi_h265_bottom_edge PRIVATE OpenMedia::OpenMedia)
add_test(NAME vaapi_h265_bottom_edge
         COMMAND vaapi_h265_bottom_edge ${CMAKE_CURRENT_SOURCE_DIR}/data/h265_320x184_scroll.mkv)
# Needs a VA-API device and FFmpeg's HEVC decoder to compare with.
set_tests_properties(vaapi_h265_bottom_edge PROPERTIES SKIP_RETURN_CODE 77)

add_executable(audio_tags_gapless audio_tags_gapless.cpp)
target_link_libraries(audio_tags_gapless PRIVATE OpenMedia::OpenMedia)
add_test(NAME audio_tags_gapless COMMAND audio_tags_gapless ${CMAKE_CURRENT_SOURCE_DIR}/data)

add_executable(audio_encoder_delay audio_encoder_delay.cpp)
target_link_libraries(audio_encoder_delay PRIVATE OpenMedia::OpenMedia)
add_test(NAME audio_encoder_delay COMMAND audio_encoder_delay)

add_executable(flac_short_tail flac_short_tail.cpp)
target_link_libraries(flac_short_tail PRIVATE OpenMedia::OpenMedia)
add_test(NAME flac_short_tail COMMAND flac_short_tail ${CMAKE_CURRENT_SOURCE_DIR}/data)

add_executable(image_decoders image_decoders.cpp)
target_link_libraries(image_decoders PRIVATE OpenMedia::OpenMedia)
add_test(NAME image_decoders COMMAND image_decoders ${CMAKE_CURRENT_SOURCE_DIR}/data)

add_executable(png_chunked png_chunked.cpp)
target_link_libraries(png_chunked PRIVATE OpenMedia::OpenMedia)
add_test(NAME png_chunked COMMAND png_chunked)

add_executable(bmff_muxer bmff_muxer.cpp)
target_link_libraries(bmff_muxer PRIVATE OpenMedia::OpenMedia)
add_test(NAME bmff_muxer COMMAND bmff_muxer ${CMAKE_CURRENT_SOURCE_DIR}/data)

add_executable(bmff_malformed bmff_malformed.cpp)
target_link_libraries(bmff_malformed PRIVATE OpenMedia::OpenMedia)
add_test(NAME bmff_malformed COMMAND bmff_malformed)

# The list is internal to the library, so its source goes in.
add_executable(bmff_sample_list bmff_sample_list.cpp ${PROJECT_SOURCE_DIR}/src/bmff/sample_list.cpp)
target_include_directories(bmff_sample_list PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(bmff_sample_list PRIVATE cxx_std_20)
add_test(NAME bmff_sample_list COMMAND bmff_sample_list)

add_executable(matroska_muxer matroska_muxer.cpp)
target_link_libraries(matroska_muxer PRIVATE OpenMedia::OpenMedia)
add_test(NAME matroska_muxer COMMAND matroska_muxer ${CMAKE_CURRENT_SOURCE_DIR}/data)

# matroska_packets: compressed tracks, attachments and picked tracks, in a file the test writes.
add_executable(matroska_packets matroska_packets.cpp)
target_link_libraries(matroska_packets PRIVATE OpenMedia::OpenMedia)
add_test(NAME matroska_packets COMMAND matroska_packets ${CMAKE_CURRENT_SOURCE_DIR}/data)

add_executable(matroska_live_seek matroska_live_seek.cpp)
target_link_libraries(matroska_live_seek PRIVATE OpenMedia::OpenMedia)
add_test(NAME matroska_live_seek COMMAND matroska_live_seek)

add_executable(vaapi_export_surface vaapi_export_surface.cpp)
target_link_libraries(vaapi_export_surface PRIVATE OpenMedia::OpenMedia)
add_test(NAME vaapi_export_surface
         COMMAND vaapi_export_surface ${CMAKE_CURRENT_SOURCE_DIR}/data/h265_320x184_scroll.mkv)
# Needs a VA-API device with H.265 decoding and DMA-BUF export.
set_tests_properties(vaapi_export_surface PROPERTIES SKIP_RETURN_CODE 77)

add_executable(vaapi_encode_dmabuf vaapi_encode_dmabuf.cpp)
target_link_libraries(vaapi_encode_dmabuf PRIVATE OpenMedia::OpenMedia)
add_test(NAME vaapi_encode_dmabuf
         COMMAND vaapi_encode_dmabuf ${CMAKE_CURRENT_SOURCE_DIR}/data/h265_320x184_scroll.mkv)
# Needs VA-API H.264 encoding, H.265 decoding and DMA-BUF export.
set_tests_properties(vaapi_encode_dmabuf PROPERTIES SKIP_RETURN_CODE 77)

# h264_color_tags: every H.264 decoder reports the stream's colour alike (streams written by the test).
add_executable(h264_color_tags h264_color_tags.cpp)
target_link_libraries(h264_color_tags PRIVATE OpenMedia::OpenMedia)
add_test(NAME h264_color_tags COMMAND h264_color_tags)
# Needs the OpenH264 library.
set_tests_properties(h264_color_tags PROPERTIES SKIP_RETURN_CODE 77)

# ffmpeg_decoder_threads: the FFmpeg H.265 decoder with codec threads (frame, slice) gives every
# picture of one thread, in order.
add_executable(ffmpeg_decoder_threads ffmpeg_decoder_threads.cpp)
target_link_libraries(ffmpeg_decoder_threads PRIVATE OpenMedia::OpenMedia)
add_test(NAME ffmpeg_decoder_threads
         COMMAND ffmpeg_decoder_threads ${CMAKE_CURRENT_SOURCE_DIR}/data/h265_320x184_scroll.mkv)
set_tests_properties(ffmpeg_decoder_threads PROPERTIES SKIP_RETURN_CODE 77)

if (OPENMEDIA_NVIDIA)
    add_executable(nvidia_quiet_failure nvidia_quiet_failure.cpp)
    target_link_libraries(nvidia_quiet_failure PRIVATE OpenMedia::OpenMedia)
    add_test(NAME nvidia_quiet_failure COMMAND nvidia_quiet_failure)
    # Skipped where an NVIDIA device is (it is about machines without one).
    set_tests_properties(nvidia_quiet_failure PROPERTIES SKIP_RETURN_CODE 77)
endif ()

# codec_names: the codec ids, read from the public header (every OM_CODEC_X = OM_MAGIC...).
file(STRINGS ${PROJECT_SOURCE_DIR}/include/openmedia/codec_defs.h _om_codec_lines REGEX "^[ \t]*OM_CODEC_[A-Z0-9_]+ = OM_MAGIC")
set(_om_codec_ids "")
foreach (_line IN LISTS _om_codec_lines)
    string(REGEX MATCH "OM_CODEC_[A-Z0-9_]+" _id "${_line}")
    string(APPEND _om_codec_ids "C(${_id})\n")
endforeach ()
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/codec_ids.inc "${_om_codec_ids}")
add_executable(codec_names codec_names.cpp)
target_include_directories(codec_names PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(codec_names PRIVATE OpenMedia::OpenMedia)
add_test(NAME codec_names COMMAND codec_names)

add_executable(exr_codec exr_codec.cpp)
target_link_libraries(exr_codec PRIVATE OpenMedia::OpenMedia)
add_test(NAME exr_codec COMMAND exr_codec)

add_executable(dpx_cineon dpx_cineon.cpp)
target_link_libraries(dpx_cineon PRIVATE OpenMedia::OpenMedia)
add_test(NAME dpx_cineon COMMAND dpx_cineon)

# netpbm_tga_bmp: PGM/PPM, PFM, TGA and BMP written by the encoders and read back (no data files).
add_executable(netpbm_tga_bmp netpbm_tga_bmp.cpp)
target_link_libraries(netpbm_tga_bmp PRIVATE OpenMedia::OpenMedia)
add_test(NAME netpbm_tga_bmp COMMAND netpbm_tga_bmp)

# tiff_codec: TIFF written and read back (8/16-bit, half, float), hand-made deep TIFFs, PNG pHYs,
# Radiance HDR as half floats, formats by extension (no data files).
add_executable(tiff_codec tiff_codec.cpp)
target_link_libraries(tiff_codec PRIVATE OpenMedia::OpenMedia)
add_test(NAME tiff_codec COMMAND tiff_codec)

# dovi_rpu: Dolby Vision RPUs written by the test and read back (no data files). The parser is internal.
add_executable(dovi_rpu dovi_rpu.cpp ${PROJECT_SOURCE_DIR}/src/video/dovi_rpu.cpp
        ${PROJECT_SOURCE_DIR}/src/util/bit_reader.cpp)
target_include_directories(dovi_rpu PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(dovi_rpu PRIVATE OpenMedia::OpenMedia)
add_test(NAME dovi_rpu COMMAND dovi_rpu)

# hdr10_plus: HDR10+ messages written by the test and read back (no data files).
add_executable(hdr10_plus hdr10_plus.cpp)
target_link_libraries(hdr10_plus PRIVATE OpenMedia::OpenMedia)
add_test(NAME hdr10_plus COMMAND hdr10_plus)
