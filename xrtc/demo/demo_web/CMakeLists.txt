# xrtc demo：采集/编码（FFmpeg）+ 本机 WebSocket 信令 + xrtc PeerConnection。
# 找不到 FFmpeg 时跳过本目录，不影响 xrtc 库。
#
# FFmpeg 查找顺序：
#   1. -DFFMPEG_ROOT=...
#   2. 环境变量 FFMPEG_ROOT / FFMPEG_DIR
#   3. 仓库 3rdpart/ffmpeg（需含当前平台的库文件，仓库自带的是 Windows 构建）
#   4. Windows 下可选自动下载 shared 构建（XRTC_DOWNLOAD_FFMPEG=ON）
#   5. 系统路径（/usr、/usr/local 等）
# 探测逻辑与 demo/demo_loopback/CMakeLists.txt 重复维护（有意为之）。

cmake_minimum_required(VERSION 3.21)

# ----------------------------------------------------------------------------
# FFmpeg 探测（幂等；demo_loopback 已执行过时直接复用结果；现为 demo/demo_loopback）
# ----------------------------------------------------------------------------
function(xrtc_use_ffmpeg_root root)
    set(FFMPEG_INCLUDE_DIR "${root}/include" PARENT_SCOPE)
    if(EXISTS "${root}/lib/avcodec.lib" OR EXISTS "${root}/lib/libavcodec.a" OR EXISTS "${root}/lib/libavcodec.so")
        set(FFMPEG_LIB_DIR "${root}/lib" PARENT_SCOPE)
    elseif(EXISTS "${root}/lib/x64")
        set(FFMPEG_LIB_DIR "${root}/lib/x64" PARENT_SCOPE)
    elseif(EXISTS "${root}/lib")
        set(FFMPEG_LIB_DIR "${root}/lib" PARENT_SCOPE)
    elseif(EXISTS "${root}/bin")
        set(FFMPEG_LIB_DIR "${root}/bin" PARENT_SCOPE)
    else()
        set(FFMPEG_LIB_DIR "${root}" PARENT_SCOPE)
    endif()
    if(EXISTS "${root}/bin")
        set(FFMPEG_BIN_DIR "${root}/bin" PARENT_SCOPE)
    elseif(EXISTS "${root}/dll")
        set(FFMPEG_BIN_DIR "${root}/dll" PARENT_SCOPE)
    else()
        set(FFMPEG_BIN_DIR "${root}" PARENT_SCOPE)
    endif()
endfunction()

function(xrtc_try_download_ffmpeg dest_root)
    # 版本固定 6.1.1：与 Ubuntu 24.04 系统 FFmpeg（6.1）对齐。
    set(_urls
        "https://github.com/GyanD/codexffmpeg/releases/download/6.1.1/ffmpeg-6.1.1-full_build-shared.zip"
        "https://github.com/GyanD/codexffmpeg/releases/download/6.1.1/ffmpeg-6.1.1-full_build-shared.7z"
        "https://www.gyan.dev/ffmpeg/builds/packages/ffmpeg-6.1.1-full_build-shared.7z"
    )
    set(_ffmpeg_zip "${CMAKE_BINARY_DIR}/_ffmpeg_download/ffmpeg-win64.zip")
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/_ffmpeg_download")
    set(_ok FALSE)
    foreach(_url IN LISTS _urls)
        message(STATUS "Downloading FFmpeg: ${_url}")
        if(COMMAND xrtc_download_file)
            xrtc_download_file("${_url}" "${_ffmpeg_zip}" 1800)
            if(XRTC_DOWNLOAD_FILE_OK)
                set(_ok TRUE)
                break()
            endif()
        else()
            file(DOWNLOAD "${_url}" "${_ffmpeg_zip}"
                STATUS _dl_status
                TIMEOUT 90
                INACTIVITY_TIMEOUT 15)
            list(GET _dl_status 0 _dl_code)
            if(_dl_code EQUAL 0 AND EXISTS "${_ffmpeg_zip}")
                file(SIZE "${_ffmpeg_zip}" _sz)
                if(_sz GREATER 1000000)
                    set(_ok TRUE)
                    break()
                endif()
            endif()
            list(GET _dl_status 1 _dl_msg)
            message(STATUS "FFmpeg download missed: ${_dl_msg}")
        endif()
    endforeach()
    if(NOT _ok)
        set(XRTC_FFMPEG_DOWNLOAD_OK FALSE PARENT_SCOPE)
        return()
    endif()
    file(MAKE_DIRECTORY "${dest_root}")
    file(REMOVE_RECURSE "${CMAKE_BINARY_DIR}/_ffmpeg_download/extracted")
    file(ARCHIVE_EXTRACT INPUT "${_ffmpeg_zip}" DESTINATION "${CMAKE_BINARY_DIR}/_ffmpeg_download/extracted")
    file(GLOB _extracted_root "${CMAKE_BINARY_DIR}/_ffmpeg_download/extracted/*")
    if(NOT _extracted_root)
        set(XRTC_FFMPEG_DOWNLOAD_OK FALSE PARENT_SCOPE)
        return()
    endif()
    list(GET _extracted_root 0 _extracted_dir)
    file(COPY "${_extracted_dir}/include" DESTINATION "${dest_root}")
    if(EXISTS "${_extracted_dir}/lib")
        file(COPY "${_extracted_dir}/lib" DESTINATION "${dest_root}")
    endif()
    if(EXISTS "${_extracted_dir}/bin")
        file(COPY "${_extracted_dir}/bin" DESTINATION "${dest_root}")
    endif()
    set(XRTC_FFMPEG_DOWNLOAD_OK TRUE PARENT_SCOPE)
endfunction()

function(xrtc_ffmpeg_setup)
    # 幂等：同一配置轮内已执行过就直接复用结果。
    # 不能用 CACHE 变量做幂等判断：缓存跨 configure 存活，而 INTERFACE 目标
    # 不跨 configure——重配置时若据此早退，目标不会被重建（LNK1104）。
    get_property(_done GLOBAL PROPERTY XRTC_FFMPEG_SETUP_DONE)
    if(_done)
        return()
    endif()
    set_property(GLOBAL PROPERTY XRTC_FFMPEG_SETUP_DONE TRUE)

    set(_ffmpeg_root "")
    if(FFMPEG_ROOT)
        set(_ffmpeg_root "${FFMPEG_ROOT}")
    elseif(DEFINED ENV{FFMPEG_ROOT})
        set(_ffmpeg_root "$ENV{FFMPEG_ROOT}")
    elseif(DEFINED ENV{FFMPEG_DIR})
        set(_ffmpeg_root "$ENV{FFMPEG_DIR}")
    elseif(EXISTS "${CMAKE_SOURCE_DIR}/3rdpart/ffmpeg/include/libavcodec/avcodec.h" AND
           (WIN32 OR EXISTS "${CMAKE_SOURCE_DIR}/3rdpart/ffmpeg/lib/libavcodec.so" OR
            EXISTS "${CMAKE_SOURCE_DIR}/3rdpart/ffmpeg/lib/libavcodec.a"))
        # 仓库自带的 3rdpart/ffmpeg 是 Windows 构建（.lib/.dll.a）；
        # 非 Windows 平台必须存在 Unix 库文件才采用，否则回退到系统 FFmpeg。
        set(_ffmpeg_root "${CMAKE_SOURCE_DIR}/3rdpart/ffmpeg")
    endif()

    set(FFMPEG_INCLUDE_DIR "")
    set(FFMPEG_LIB_DIR "")
    set(FFMPEG_BIN_DIR "")
    set(AVCODEC_LIB "")

    set(_found TRUE)
    if(_ffmpeg_root AND EXISTS "${_ffmpeg_root}/include/libavcodec/avcodec.h")
        xrtc_use_ffmpeg_root("${_ffmpeg_root}")
    elseif(WIN32 AND XRTC_DOWNLOAD_FFMPEG)
        set(_ffmpeg_cache "${CMAKE_SOURCE_DIR}/3rdpart/ffmpeg")
        if(NOT EXISTS "${_ffmpeg_cache}/include/libavcodec/avcodec.h")
            xrtc_try_download_ffmpeg("${_ffmpeg_cache}")
            if(NOT XRTC_FFMPEG_DOWNLOAD_OK)
                message(WARNING "Skip xrtc demos: FFmpeg download failed. Place a shared build at 3rdpart/ffmpeg or pass -DFFMPEG_ROOT=...")
                set(_found FALSE)
            endif()
        endif()
        if(_found)
            xrtc_use_ffmpeg_root("${_ffmpeg_cache}")
        endif()
    else()
        # 上面已把这几个变量 set 成空串；find_* 对已赋值变量会跳过搜索，
        # 必须先 unset 才会真正查找系统 FFmpeg。
        unset(FFMPEG_INCLUDE_DIR)
        unset(AVCODEC_LIB)
        unset(AVFORMAT_LIB)
        unset(AVUTIL_LIB)
        unset(AVDEVICE_LIB)
        unset(SWSCALE_LIB)
        unset(SWRESAMPLE_LIB)
        find_path(FFMPEG_INCLUDE_DIR libavcodec/avcodec.h
            PATHS /usr/include /usr/local/include /opt/homebrew/include)
        find_library(AVCODEC_LIB avcodec)
        find_library(AVFORMAT_LIB avformat)
        find_library(AVUTIL_LIB avutil)
        find_library(AVDEVICE_LIB avdevice)
        find_library(SWSCALE_LIB swscale)
        find_library(SWRESAMPLE_LIB swresample)
        if(NOT FFMPEG_INCLUDE_DIR OR NOT AVCODEC_LIB)
            message(WARNING "Skip xrtc demos: FFmpeg not found. Pass -DFFMPEG_ROOT=<prefix> or put it in 3rdpart/ffmpeg.")
            set(_found FALSE)
        endif()
    endif()

    if(NOT _found)
        set(XRTC_FFMPEG_FOUND FALSE CACHE INTERNAL "xrtc: FFmpeg detected" FORCE)
        set(XRTC_FFMPEG_BIN_DIR "" CACHE INTERNAL "xrtc: FFmpeg DLL dir" FORCE)
        return()
    endif()

    if(NOT AVCODEC_LIB)
        set(_ffmpeg_names avcodec avformat avutil avdevice swscale swresample)
        set(_ffmpeg_libs "")
        foreach(_n IN LISTS _ffmpeg_names)
            find_library(_lib_${_n} NAMES ${_n} lib${_n}
                PATHS "${FFMPEG_LIB_DIR}"
                NO_DEFAULT_PATH)
            if(NOT _lib_${_n})
                find_library(_lib_${_n} NAMES ${_n} lib${_n}
                    PATHS "${FFMPEG_BIN_DIR}"
                    NO_DEFAULT_PATH)
            endif()
            if(NOT _lib_${_n})
                message(FATAL_ERROR "FFmpeg library '${_n}' not found under ${FFMPEG_LIB_DIR}")
            endif()
            list(APPEND _ffmpeg_libs "${_lib_${_n}}")
        endforeach()
    else()
        set(_ffmpeg_libs
            ${AVCODEC_LIB} ${AVFORMAT_LIB} ${AVUTIL_LIB}
            ${AVDEVICE_LIB} ${SWSCALE_LIB} ${SWRESAMPLE_LIB})
    endif()

    add_library(xrtc_ffmpeg_deps INTERFACE)
    target_include_directories(xrtc_ffmpeg_deps INTERFACE "${FFMPEG_INCLUDE_DIR}")
    target_link_libraries(xrtc_ffmpeg_deps INTERFACE ${_ffmpeg_libs})

    set(XRTC_FFMPEG_FOUND TRUE CACHE INTERNAL "xrtc: FFmpeg detected" FORCE)
    set(XRTC_FFMPEG_BIN_DIR "${FFMPEG_BIN_DIR}" CACHE INTERNAL "xrtc: FFmpeg DLL dir" FORCE)
endfunction()

# Windows shared FFmpeg：把 DLL 拷到目标 exe 目录。
function(xrtc_ffmpeg_copy_dlls target)
    if(NOT WIN32 OR NOT XRTC_FFMPEG_BIN_DIR)
        return()
    endif()
    file(GLOB _ffmpeg_dlls "${XRTC_FFMPEG_BIN_DIR}/*.dll")
    if(_ffmpeg_dlls)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${_ffmpeg_dlls}
                "$<TARGET_FILE_DIR:${target}>"
            COMMENT "Copy FFmpeg DLLs next to ${target}"
        )
    endif()
endfunction()

# ----------------------------------------------------------------------------
# SDL2 探测（解码渲染用；找不到时 demo 仍可构建，仅关闭上行播放功能）
# 查找顺序：
#   1. -DSDL2_ROOT=...
#   2. 环境变量 SDL2_ROOT / SDL2_DIR
#   3. 仓库 3rdpart/sdl2
#   4. Windows 下可选自动下载 VC 开发包（XRTC_DOWNLOAD_SDL2=ON）
# ----------------------------------------------------------------------------
function(xrtc_use_sdl2_root root)
    set(SDL2_INCLUDE_DIR "${root}/include" PARENT_SCOPE)
    if(EXISTS "${root}/lib/x64/SDL2.lib")
        set(SDL2_LIB_DIR "${root}/lib/x64" PARENT_SCOPE)
    elseif(EXISTS "${root}/lib")
        set(SDL2_LIB_DIR "${root}/lib" PARENT_SCOPE)
    else()
        set(SDL2_LIB_DIR "${root}" PARENT_SCOPE)
    endif()
    if(EXISTS "${root}/lib/x64/SDL2.dll")
        set(SDL2_BIN_DIR "${root}/lib/x64" PARENT_SCOPE)
    elseif(EXISTS "${root}/bin")
        set(SDL2_BIN_DIR "${root}/bin" PARENT_SCOPE)
    else()
        set(SDL2_BIN_DIR "${SDL2_LIB_DIR}" PARENT_SCOPE)
    endif()
endfunction()

function(xrtc_try_download_sdl2 dest_root)
    set(_urls
        "https://github.com/libsdl-org/SDL/releases/download/release-2.32.10/SDL2-devel-2.32.10-VC.zip"
        "https://github.com/libsdl-org/SDL/releases/download/release-2.30.9/SDL2-devel-2.30.9-VC.zip"
    )
    set(_sdl2_zip "${CMAKE_BINARY_DIR}/_sdl2_download/sdl2-win64.zip")
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/_sdl2_download")
    set(_ok FALSE)
    foreach(_url IN LISTS _urls)
        message(STATUS "Downloading SDL2: ${_url}")
        if(COMMAND xrtc_download_file)
            xrtc_download_file("${_url}" "${_sdl2_zip}" 600)
            if(XRTC_DOWNLOAD_FILE_OK)
                set(_ok TRUE)
                break()
            endif()
        else()
            file(DOWNLOAD "${_url}" "${_sdl2_zip}"
                STATUS _dl_status
                TIMEOUT 90
                INACTIVITY_TIMEOUT 15)
            list(GET _dl_status 0 _dl_code)
            if(_dl_code EQUAL 0 AND EXISTS "${_sdl2_zip}")
                file(SIZE "${_sdl2_zip}" _sz)
                if(_sz GREATER 100000)
                    set(_ok TRUE)
                    break()
                endif()
            endif()
            list(GET _dl_status 1 _dl_msg)
            message(STATUS "SDL2 download missed: ${_dl_msg}")
        endif()
    endforeach()
    if(NOT _ok)
        set(XRTC_SDL2_DOWNLOAD_OK FALSE PARENT_SCOPE)
        return()
    endif()
    file(MAKE_DIRECTORY "${dest_root}")
    file(REMOVE_RECURSE "${CMAKE_BINARY_DIR}/_sdl2_download/extracted")
    file(ARCHIVE_EXTRACT INPUT "${_sdl2_zip}" DESTINATION "${CMAKE_BINARY_DIR}/_sdl2_download/extracted")
    file(GLOB _extracted_root "${CMAKE_BINARY_DIR}/_sdl2_download/extracted/*")
    if(NOT _extracted_root)
        set(XRTC_SDL2_DOWNLOAD_OK FALSE PARENT_SCOPE)
        return()
    endif()
    list(GET _extracted_root 0 _extracted_dir)
    file(COPY "${_extracted_dir}/include" DESTINATION "${dest_root}")
    if(EXISTS "${_extracted_dir}/lib")
        file(COPY "${_extracted_dir}/lib" DESTINATION "${dest_root}")
    endif()
    set(XRTC_SDL2_DOWNLOAD_OK TRUE PARENT_SCOPE)
endfunction()

function(xrtc_sdl2_setup)
    get_property(_done GLOBAL PROPERTY XRTC_SDL2_SETUP_DONE)
    if(_done)
        return()
    endif()
    set_property(GLOBAL PROPERTY XRTC_SDL2_SETUP_DONE TRUE)

    set(_sdl2_root "")
    if(SDL2_ROOT)
        set(_sdl2_root "${SDL2_ROOT}")
    elseif(DEFINED ENV{SDL2_ROOT})
        set(_sdl2_root "$ENV{SDL2_ROOT}")
    elseif(DEFINED ENV{SDL2_DIR})
        set(_sdl2_root "$ENV{SDL2_DIR}")
    elseif(EXISTS "${CMAKE_SOURCE_DIR}/3rdpart/sdl2/include/SDL.h" AND
           (WIN32 OR EXISTS "${CMAKE_SOURCE_DIR}/3rdpart/sdl2/lib/libSDL2.so" OR
            EXISTS "${CMAKE_SOURCE_DIR}/3rdpart/sdl2/lib/libSDL2.a"))
        # 仓库 3rdpart/sdl2 是 Windows VC 开发包（SDL2.lib）；非 Windows 平台
        # 必须存在 Unix 库文件才采用，否则回退到系统 SDL2。
        set(_sdl2_root "${CMAKE_SOURCE_DIR}/3rdpart/sdl2")
    endif()

    set(_found TRUE)
    if(_sdl2_root AND EXISTS "${_sdl2_root}/include/SDL.h")
        xrtc_use_sdl2_root("${_sdl2_root}")
    elseif(WIN32 AND XRTC_DOWNLOAD_SDL2)
        set(_sdl2_cache "${CMAKE_SOURCE_DIR}/3rdpart/sdl2")
        if(NOT EXISTS "${_sdl2_cache}/include/SDL.h")
            xrtc_try_download_sdl2("${_sdl2_cache}")
            if(NOT XRTC_SDL2_DOWNLOAD_OK)
                message(WARNING "SDL2 download failed; inbound playback disabled. Place SDL2 VC devel at 3rdpart/sdl2 or pass -DSDL2_ROOT=...")
                set(_found FALSE)
            endif()
        endif()
        if(_found)
            xrtc_use_sdl2_root("${_sdl2_cache}")
        endif()
    else()
        find_path(SDL2_INCLUDE_DIR SDL.h PATH_SUFFIXES SDL2)
        find_library(SDL2_LIB NAMES SDL2)
        find_library(SDL2MAIN_LIB NAMES SDL2main)
        if(NOT SDL2_INCLUDE_DIR OR NOT SDL2_LIB)
            message(WARNING "SDL2 not found; inbound playback disabled. Pass -DSDL2_ROOT=<prefix> or put it in 3rdpart/sdl2.")
            set(_found FALSE)
        endif()
    endif()

    if(NOT _found)
        set(XRTC_SDL2_FOUND FALSE CACHE INTERNAL "xrtc: SDL2 detected" FORCE)
        set(XRTC_SDL2_BIN_DIR "" CACHE INTERNAL "xrtc: SDL2 DLL dir" FORCE)
        return()
    endif()

    if(NOT SDL2_LIB)
        find_library(SDL2_LIB NAMES SDL2 PATHS "${SDL2_LIB_DIR}" NO_DEFAULT_PATH)
        find_library(SDL2MAIN_LIB NAMES SDL2main PATHS "${SDL2_LIB_DIR}" NO_DEFAULT_PATH)
    endif()
    if(NOT SDL2_LIB)
        message(WARNING "SDL2 library not found under ${SDL2_LIB_DIR}; inbound playback disabled.")
        set(XRTC_SDL2_FOUND FALSE CACHE INTERNAL "xrtc: SDL2 detected" FORCE)
        set(XRTC_SDL2_BIN_DIR "" CACHE INTERNAL "xrtc: SDL2 DLL dir" FORCE)
        return()
    endif()

    add_library(xrtc_sdl2_deps INTERFACE)
    target_include_directories(xrtc_sdl2_deps INTERFACE "${SDL2_INCLUDE_DIR}")
    if(SDL2MAIN_LIB)
        target_link_libraries(xrtc_sdl2_deps INTERFACE "${SDL2MAIN_LIB}")
    endif()
    target_link_libraries(xrtc_sdl2_deps INTERFACE "${SDL2_LIB}")

    set(XRTC_SDL2_FOUND TRUE CACHE INTERNAL "xrtc: SDL2 detected" FORCE)
    set(XRTC_SDL2_BIN_DIR "${SDL2_BIN_DIR}" CACHE INTERNAL "xrtc: SDL2 DLL dir" FORCE)
endfunction()

# Windows：把 SDL2.dll 拷到目标 exe 目录。
function(xrtc_sdl2_copy_dlls target)
    if(NOT WIN32 OR NOT XRTC_SDL2_BIN_DIR)
        return()
    endif()
    file(GLOB _sdl2_dlls "${XRTC_SDL2_BIN_DIR}/SDL2*.dll")
    if(_sdl2_dlls)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${_sdl2_dlls}
                "$<TARGET_FILE_DIR:${target}>"
            COMMENT "Copy SDL2 DLLs next to ${target}"
        )
    endif()
endfunction()

xrtc_ffmpeg_setup()
if(NOT XRTC_FFMPEG_FOUND)
    # return() 必须在本文件作用域调用，函数内 return 只会退出函数。
    return()
endif()

xrtc_sdl2_setup()

set(DEMO_SRC
    src/main.cpp
    src/media/media_capture.cpp
    src/media/media_grid.cpp
    src/transport/xrtc_session.cpp
    src/transport/xrtc_manager.cpp
    src/signaling/xrtc_signaling_server.cpp
)

add_executable(xrtc_demo ${DEMO_SRC})

target_include_directories(xrtc_demo
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/3rdpart/cpp_httplib
)

target_link_libraries(xrtc_demo
    PRIVATE
        xrtc
        xrtc_ffmpeg_deps
)

if(XRTC_SDL2_FOUND)
    target_link_libraries(xrtc_demo PRIVATE xrtc_sdl2_deps)
    target_compile_definitions(xrtc_demo PRIVATE XRTC_DEMO_HAVE_SDL2)
endif()

if(WIN32)
    target_link_libraries(xrtc_demo PRIVATE
        ws2_32
        iphlpapi
        ole32
        oleaut32
        strmiids
        uuid
        bcrypt
    )
    target_compile_definitions(xrtc_demo PRIVATE
        _CRT_SECURE_NO_WARNINGS
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        CPPHTTPLIB_NO_BROTLI
        CPPHTTPLIB_NO_ZLIB
    )
    target_compile_options(xrtc_demo PRIVATE /utf-8 /W3)
else()
    target_link_libraries(xrtc_demo PRIVATE pthread)
    target_compile_options(xrtc_demo PRIVATE -Wall -Wextra)
endif()

# 网页资源不是 C++ 编译输入；若只使用 POST_BUILD，VS 在 xrtc_demo 已是最新时
# 不会执行复制。独立的 utility target 在每次构建时同步资源，并作为 xrtc_demo 依赖。
file(GLOB_RECURSE _demo_web_files CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/web/*"
)
add_custom_target(xrtc_demo_web_assets ALL
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/web"
        "$<TARGET_FILE_DIR:xrtc_demo>/web"
    DEPENDS ${_demo_web_files}
    COMMENT "Sync demo/web next to xrtc_demo"
)
add_dependencies(xrtc_demo xrtc_demo_web_assets)

xrtc_ffmpeg_copy_dlls(xrtc_demo)
xrtc_sdl2_copy_dlls(xrtc_demo)
