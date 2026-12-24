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

add_executable(flac_short_tail flac_short_tail.cpp)
target_link_libraries(flac_short_tail PRIVATE OpenMedia::OpenMedia)
add_test(NAME flac_short_tail COMMAND flac_short_tail ${CMAKE_CURRENT_SOURCE_DIR}/data)

add_executable(image_decoders image_decoders.cpp)
target_link_libraries(image_decoders PRIVATE OpenMedia::OpenMedia)
add_test(NAME image_decoders COMMAND image_decoders ${CMAKE_CURRENT_SOURCE_DIR}/data)

add_executable(bmff_muxer bmff_muxer.cpp)
target_link_libraries(bmff_muxer PRIVATE OpenMedia::OpenMedia)
add_test(NAME bmff_muxer COMMAND bmff_muxer ${CMAKE_CURRENT_SOURCE_DIR}/data)

add_executable(matroska_muxer matroska_muxer.cpp)
target_link_libraries(matroska_muxer PRIVATE OpenMedia::OpenMedia)
add_test(NAME matroska_muxer COMMAND matroska_muxer ${CMAKE_CURRENT_SOURCE_DIR}/data)

add_executable(matroska_live_seek matroska_live_seek.cpp)
target_link_libraries(matroska_live_seek PRIVATE OpenMedia::OpenMedia)
add_test(NAME matroska_live_seek COMMAND matroska_live_seek)
