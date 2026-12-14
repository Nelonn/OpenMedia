# Clips in tests/data are made with ffmpeg; each test says how in its own source.

add_executable(vaapi_h265_bottom_edge vaapi_h265_bottom_edge.cpp)
target_link_libraries(vaapi_h265_bottom_edge PRIVATE OpenMedia::OpenMedia)
add_test(NAME vaapi_h265_bottom_edge
         COMMAND vaapi_h265_bottom_edge ${CMAKE_CURRENT_SOURCE_DIR}/data/h265_320x184_scroll.mkv)
# Needs a VA-API device and FFmpeg's HEVC decoder to compare with.
set_tests_properties(vaapi_h265_bottom_edge PROPERTIES SKIP_RETURN_CODE 77)
