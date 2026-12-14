# OpenMedia resolves every symbol at runtime. Import libraries are unnecessary.
function(openmedia_find_ffmpeg)
    set(root "${FFMPEG_ROOT}")
    if (NOT root)
        file(TO_CMAKE_PATH "$ENV{FFMPEG_ROOT}" root)
    endif ()
    if (root)
        get_filename_component(root "${root}" ABSOLUTE)
        find_path(headers libavformat/avformat.h PATHS "${root}/include" "${root}"
                PATH_SUFFIXES ffmpeg NO_DEFAULT_PATH NO_CACHE)
    else ()
        find_package(PkgConfig QUIET)
        if (PkgConfig_FOUND)
            pkg_check_modules(OM_FF QUIET libavformat libavcodec libavutil)
        endif ()
        set(hints)
        if (NOT CMAKE_CROSSCOMPILING)
            find_program(ffmpeg_cli ffmpeg NO_CACHE)
            if (ffmpeg_cli)
                get_filename_component(cli "${ffmpeg_cli}" REALPATH)
                get_filename_component(bin "${cli}" DIRECTORY)
                list(APPEND hints "${bin}/../include" "${bin}/include")
            endif ()
            if (APPLE)
                list(APPEND hints /opt/homebrew/opt/ffmpeg/include /usr/local/opt/ffmpeg/include)
            endif ()
        endif ()
        find_path(headers libavformat/avformat.h HINTS ${OM_FF_INCLUDE_DIRS} ${hints}
                PATH_SUFFIXES ffmpeg NO_CACHE)
    endif ()
    foreach (component avutil avcodec avformat)
        if (NOT EXISTS "${headers}/lib${component}/${component}.h")
            message(STATUS "FFmpeg disabled (missing lib${component} headers). Set FFMPEG_ROOT to the SDK prefix.")
            return()
        endif ()
    endforeach ()

    # Some older SDKs have all three headers but lack APIs used by the codecs.
    include(CheckCXXSourceCompiles)
    set(CMAKE_REQUIRED_INCLUDES "${headers}")
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    unset(OPENMEDIA_FFMPEG_API_SUPPORTED CACHE)
    check_cxx_source_compiles([=[
        extern "C" {
        #include <libavcodec/avcodec.h>
        #include <libavformat/avformat.h>
        #include <libavutil/mastering_display_metadata.h>
        }
        int main() {
            AVFrame frame{};
            frame.format = AV_PIX_FMT_P012LE;
            frame.flags = AV_FRAME_FLAG_KEY;
            return frame.ch_layout.nb_channels + AV_CODEC_ID_VVC;
        }
    ]=] OPENMEDIA_FFMPEG_API_SUPPORTED)
    if (NOT OPENMEDIA_FFMPEG_API_SUPPORTED)
        message(STATUS "FFmpeg disabled (incompatible headers in ${headers}). Set FFMPEG_ROOT to a newer SDK.")
        return()
    endif ()

    message(STATUS "FFmpeg headers found in ${headers} (dynamic loading)")
    set(OPENMEDIA_FFMPEG_INCLUDE_DIR "${headers}" PARENT_SCOPE)
    foreach (codec AC4 EVC)
        file(STRINGS "${headers}/libavcodec/codec_id.h" codec_id REGEX "AV_CODEC_ID_${codec}[ ,=]")
        if (codec_id)
            target_compile_definitions(OpenMedia PRIVATE OPENMEDIA_FFMPEG_HAS_${codec})
        endif ()
    endforeach ()
    if (NOT CMAKE_CROSSCOMPILING)
        if (NOT root)
            get_filename_component(root "${headers}" DIRECTORY)
        endif ()
        if (WIN32)
            set(runtime "${root}/bin")
        else ()
            set(runtime "${root}/lib")
        endif ()
        if (IS_DIRECTORY "${runtime}")
            file(TO_CMAKE_PATH "${runtime}" runtime)
            set(OPENMEDIA_FFMPEG_RUNTIME_DIR "${runtime}" PARENT_SCOPE)
        endif ()
    endif ()
endfunction()
