# xrtc_device — 纯 C11 轻量级 WebRTC 客户端库（xrtc_c）与示例程序
#
# 构建：
#   cmake -S xrtc_device -B xrtc_device/build
#   cmake --build xrtc_device/build --config Release
#
# 配置阶段会自动检查 3rdpart 依赖（mbedtls 4.1.0 / libsrtp v2.6.0 /
# usrsctp 0.9.5.0，以及 Windows 下 demo 所需的 FFmpeg 6.1.1），缺失时
# 自动从 GitHub 下载。
#
# 常用选项：
#   -DXRTC_BUILD_DEMO=OFF          仅编译 xrtc_c 静态库
#   -DXRTC_BUILD_TESTS=ON          编译自测（需存在 tests/ 目录，默认 OFF）
#   -DXRTC_DOWNLOAD_DEPS=OFF       禁用自动下载（需自行准备 3rdpart）
#   -DXRTC_DOWNLOAD_FFMPEG=OFF     禁用 Windows 下自动下载 FFmpeg
#   -DXRTC_3RDPARTY_DIR=<path>     指定已有的 3rdpart 目录
#   -DXRTC_GH_PROXIES=""           禁用 GitHub 代理镜像回退
#   -DFFMPEG_ROOT=<path>           指定自定义 FFmpeg 路径
#   -DXRTC_MEM_TRACK=ON            开启内存统计（需 GNU ld --wrap）

cmake_minimum_required(VERSION 3.21)
# usrsctp 0.9.5.0 声明了 cmake_minimum_required < 3.5，CMake 4+ 会拒绝配置；
# 统一抬升策略下限以兼容旧第三方 CMakeLists。
set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "" FORCE)
project(xrtc_device LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

option(XRTC_BUILD_TESTS "Build xrtc_device self-tests" OFF)
option(XRTC_BUILD_DEMO "Build xrtc_device demo" ON)
option(XRTC_DOWNLOAD_DEPS "Download missing 3rdpart dependencies from GitHub" ON)
option(XRTC_DOWNLOAD_FFMPEG "Download a Windows FFmpeg shared build when FFMPEG_ROOT is unset" ON)
option(XRTC_MEM_TRACK "Enable memory tracking via GNU ld --wrap malloc" OFF)

# GitHub 直连失败时的代理镜像前缀（直连优先，传 -DXRTC_GH_PROXIES="" 可禁用）。
set(XRTC_GH_PROXIES "https://gh-proxy.com;https://ghproxy.net"
    CACHE STRING "Proxy prefixes appended as fallback for github.com download URLs")

function(xrtc_with_proxy_urls _out)
    set(_all ${ARGN})
    foreach(_u IN LISTS ARGN)
        if(_u MATCHES "^https://github\\.com/" OR
           _u MATCHES "^https://raw\\.githubusercontent\\.com/")
            foreach(_p IN LISTS XRTC_GH_PROXIES)
                if(_p)
                    list(APPEND _all "${_p}/${_u}")
                endif()
            endforeach()
        endif()
    endforeach()
    set(${_out} ${_all} PARENT_SCOPE)
endfunction()

# =============================================================================
# 第三方依赖目录定位与自动下载（mbedtls 4.1.0 / libsrtp v2.6.0 / usrsctp 0.9.5.0）
# =============================================================================
if(NOT DEFINED XRTC_3RDPARTY_DIR OR "${XRTC_3RDPARTY_DIR}" STREQUAL "")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/3rdpart/mbedtls/CMakeLists.txt")
        set(XRTC_3RDPARTY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdpart" CACHE PATH "Path to 3rdpart dependencies")
    elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../xrtc_native/3rdpart/mbedtls/CMakeLists.txt")
        set(XRTC_3RDPARTY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../xrtc_native/3rdpart" CACHE PATH "Path to 3rdpart dependencies")
    else()
        set(XRTC_3RDPARTY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdpart" CACHE PATH "Path to 3rdpart dependencies")
    endif()
endif()
set(XRTC_3RDPARTY_DL_DIR "${CMAKE_BINARY_DIR}/_3rdpart_download")

if(NOT EXISTS "${XRTC_3RDPARTY_DIR}")
    file(MAKE_DIRECTORY "${XRTC_3RDPARTY_DIR}")
endif()

macro(xrtc_accept_download _part _final)
    if(EXISTS "${_part}")
        file(SIZE "${_part}" _sz)
        if(_sz GREATER_EQUAL 1024)
            if(EXISTS "${_final}")
                file(REMOVE "${_final}")
            endif()
            file(RENAME "${_part}" "${_final}")
            set(XRTC_DOWNLOAD_FILE_OK TRUE PARENT_SCOPE)
            return()
        endif()
        file(REMOVE "${_part}")
    endif()
endmacro()

function(xrtc_download_file _url _final)
    set(_timeout "${ARGN}")
    if(NOT _timeout)
        set(_timeout 300)
    endif()
    get_filename_component(_outdir "${_final}" DIRECTORY)
    file(MAKE_DIRECTORY "${_outdir}")
    string(RANDOM LENGTH 8 _dl_id)
    set(_part "${_final}.${_dl_id}.part")

    # 1) curl
    find_program(XRTC_CURL_EXECUTABLE NAMES curl curl.exe)
    if(XRTC_CURL_EXECUTABLE)
        set(_curl_args -sS -L --fail --retry 3 --retry-delay 2
            --connect-timeout 20 --max-time ${_timeout}
            -A "xrtc-cmake" -o "${_part}" "${_url}")
        if(WIN32)
            list(PREPEND _curl_args --ssl-no-revoke)
        endif()
        execute_process(
            COMMAND "${XRTC_CURL_EXECUTABLE}" ${_curl_args}
            RESULT_VARIABLE _rc
            OUTPUT_QUIET
            ERROR_QUIET
            TIMEOUT ${_timeout})
        if(_rc EQUAL 0)
            xrtc_accept_download("${_part}" "${_final}")
        endif()
        message(STATUS "3rdpart: curl missed (${_rc})")
    endif()

    # 2) PowerShell
    find_program(XRTC_POWERSHELL_EXECUTABLE NAMES pwsh pwsh.exe powershell powershell.exe)
    if(XRTC_POWERSHELL_EXECUTABLE)
        set(_ps1 "${XRTC_3RDPARTY_DL_DIR}/_fetch.ps1")
        file(WRITE "${_ps1}" [=[
param([string]$Url,[string]$Out,[int]$Timeout)
$ErrorActionPreference = 'Stop'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
[Net.ServicePointManager]::CheckCertificateRevocationList = $false
$dir = Split-Path -Parent $Out
if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir | Out-Null }
try {
    Invoke-WebRequest -Uri $Url -OutFile $Out -UseBasicParsing -TimeoutSec $Timeout
} catch {
    (New-Object Net.WebClient).DownloadFile($Url, $Out)
}
if (-not (Test-Path $Out) -or (Get-Item $Out).Length -lt 1024) { exit 1 }
]=])
        execute_process(
            COMMAND "${XRTC_POWERSHELL_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
                -File "${_ps1}" -Url "${_url}" -Out "${_part}" -Timeout ${_timeout}
            RESULT_VARIABLE _rc
            OUTPUT_QUIET
            ERROR_QUIET
            TIMEOUT ${_timeout})
        if(_rc EQUAL 0)
            xrtc_accept_download("${_part}" "${_final}")
        endif()
        message(STATUS "3rdpart: PowerShell missed (${_rc})")
    endif()

    # 3) wget / Python
    find_program(XRTC_WGET_EXECUTABLE NAMES wget wget.exe)
    if(XRTC_WGET_EXECUTABLE)
        execute_process(
            COMMAND "${XRTC_WGET_EXECUTABLE}" -q --timeout=${_timeout} -O "${_part}" "${_url}"
            RESULT_VARIABLE _rc
            OUTPUT_QUIET
            ERROR_QUIET
            TIMEOUT ${_timeout})
        if(_rc EQUAL 0)
            xrtc_accept_download("${_part}" "${_final}")
        endif()
        message(STATUS "3rdpart: wget missed (${_rc})")
    endif()

    find_program(XRTC_PYTHON_EXECUTABLE NAMES python python3 py py.exe)
    if(XRTC_PYTHON_EXECUTABLE)
        execute_process(
            COMMAND "${XRTC_PYTHON_EXECUTABLE}" -c
                "import urllib.request; urllib.request.urlretrieve(r'''${_url}''', r'''${_part}''')"
            RESULT_VARIABLE _rc
            OUTPUT_QUIET
            ERROR_QUIET
            TIMEOUT ${_timeout})
        if(_rc EQUAL 0)
            xrtc_accept_download("${_part}" "${_final}")
        endif()
        message(STATUS "3rdpart: python missed (${_rc})")
    endif()

    # 4) CMake 内置下载回退
    file(DOWNLOAD "${_url}" "${_part}"
        STATUS _dl_status
        TIMEOUT 20
        INACTIVITY_TIMEOUT 10
        TLS_VERIFY ON)
    list(GET _dl_status 0 _dl_code)
    if(_dl_code EQUAL 0)
        xrtc_accept_download("${_part}" "${_final}")
    else()
        list(GET _dl_status 1 _dl_msg)
        message(STATUS "3rdpart: cmake download missed: ${_dl_msg}")
    endif()

    if(EXISTS "${_part}")
        file(REMOVE "${_part}")
    endif()
    set(XRTC_DOWNLOAD_FILE_OK FALSE PARENT_SCOPE)
endfunction()

function(xrtc_git_clone _repo _tag _dest _with_submodules)
    find_program(XRTC_GIT_EXECUTABLE NAMES git git.exe)
    if(NOT XRTC_GIT_EXECUTABLE)
        set(XRTC_GIT_CLONE_OK FALSE PARENT_SCOPE)
        return()
    endif()
    if(EXISTS "${_dest}")
        file(REMOVE_RECURSE "${_dest}")
    endif()
    set(_git_args clone --depth 1 --branch "${_tag}" --single-branch "${_repo}" "${_dest}")
    if(_with_submodules)
        list(APPEND _git_args --recurse-submodules)
    endif()
    execute_process(
        COMMAND "${XRTC_GIT_EXECUTABLE}" ${_git_args}
        RESULT_VARIABLE _git_rc
        OUTPUT_QUIET
        ERROR_VARIABLE _git_err
        TIMEOUT 300)
    if(NOT _git_rc EQUAL 0)
        message(STATUS "3rdpart: git clone missed (${_git_rc}): ${_git_err}")
        set(XRTC_GIT_CLONE_OK FALSE PARENT_SCOPE)
        return()
    endif()
    if(_with_submodules)
        execute_process(
            COMMAND "${XRTC_GIT_EXECUTABLE}" -C "${_dest}" submodule update --init --recursive --depth 1
            RESULT_VARIABLE _sub_rc
            OUTPUT_QUIET)
        if(NOT _sub_rc EQUAL 0)
            message(STATUS "3rdpart: git submodule update missed (${_sub_rc})")
        endif()
    endif()
    set(XRTC_GIT_CLONE_OK TRUE PARENT_SCOPE)
endfunction()

function(xrtc_ensure_github_dep)
    cmake_parse_arguments(ARG "GIT_SUBMODULES;OPTIONAL" "NAME;DEST;MARKER;GIT_REPO;GIT_TAG;TIMEOUT" "URLS" ${ARGN})
    xrtc_with_proxy_urls(ARG_URLS ${ARG_URLS})
    if(NOT ARG_TIMEOUT)
        set(ARG_TIMEOUT 300)
    endif()
    set(_dest "${XRTC_3RDPARTY_DIR}/${ARG_DEST}")
    set(_marker_path "${_dest}/${ARG_MARKER}")
    if(EXISTS "${_marker_path}")
        message(STATUS "3rdpart: ${ARG_NAME} OK (${_dest})")
        return()
    endif()

    if(NOT XRTC_DOWNLOAD_DEPS)
        if(ARG_OPTIONAL)
            return()
        endif()
        message(FATAL_ERROR
            "3rdpart missing ${ARG_NAME} at ${_dest} (need ${ARG_MARKER}). "
            "Enable -DXRTC_DOWNLOAD_DEPS=ON or pass -DXRTC_3RDPARTY_DIR=<path>.")
    endif()

    if(EXISTS "${_dest}")
        message(STATUS "3rdpart: ${ARG_NAME} incomplete, re-downloading")
        file(REMOVE_RECURSE "${_dest}")
    endif()

    file(MAKE_DIRECTORY "${XRTC_3RDPARTY_DL_DIR}")
    set(_ok FALSE)
    foreach(_url IN LISTS ARG_URLS)
        if(NOT _url)
            continue()
        endif()
        get_filename_component(_fname "${_url}" NAME)
        if(NOT _fname)
            set(_fname "${ARG_NAME}.archive")
        endif()
        set(_archive "${XRTC_3RDPARTY_DL_DIR}/${_fname}")
        set(_extract "${XRTC_3RDPARTY_DL_DIR}/${ARG_NAME}_extracted")

        message(STATUS "3rdpart: downloading ${ARG_NAME} from ${_url}")
        xrtc_download_file("${_url}" "${_archive}" ${ARG_TIMEOUT})
        if(NOT XRTC_DOWNLOAD_FILE_OK)
            continue()
        endif()

        file(REMOVE_RECURSE "${_extract}")
        file(MAKE_DIRECTORY "${_extract}")
        file(ARCHIVE_EXTRACT INPUT "${_archive}" DESTINATION "${_extract}")

        set(_root "")
        if(EXISTS "${_extract}/${ARG_MARKER}")
            set(_root "${_extract}")
        else()
            file(GLOB _entries LIST_DIRECTORIES true "${_extract}/*")
            set(_dirs "")
            foreach(_e IN LISTS _entries)
                get_filename_component(_n "${_e}" NAME)
                if(IS_DIRECTORY "${_e}" AND NOT _n STREQUAL "__MACOSX")
                    list(APPEND _dirs "${_e}")
                endif()
            endforeach()
            list(LENGTH _dirs _ndirs)
            if(_ndirs EQUAL 1)
                list(GET _dirs 0 _cand)
                if(EXISTS "${_cand}/${ARG_MARKER}")
                    set(_root "${_cand}")
                endif()
            else()
                foreach(_cand IN LISTS _dirs)
                    if(EXISTS "${_cand}/${ARG_MARKER}")
                        set(_root "${_cand}")
                        break()
                    endif()
                endforeach()
            endif()
        endif()

        if(NOT _root)
            message(STATUS "3rdpart: ${ARG_NAME} archive has no ${ARG_MARKER}, try next URL")
            file(REMOVE_RECURSE "${_extract}")
            continue()
        endif()

        file(MAKE_DIRECTORY "${_dest}")
        file(COPY "${_root}/" DESTINATION "${_dest}")
        file(REMOVE_RECURSE "${_extract}")
        if(EXISTS "${_marker_path}")
            set(_ok TRUE)
            break()
        endif()
        file(REMOVE_RECURSE "${_dest}")
    endforeach()

    if(NOT _ok AND ARG_GIT_REPO AND ARG_GIT_TAG)
        message(STATUS "3rdpart: cloning ${ARG_NAME} ${ARG_GIT_TAG}")
        set(_sub FALSE)
        if(ARG_GIT_SUBMODULES)
            set(_sub TRUE)
        endif()
        xrtc_git_clone("${ARG_GIT_REPO}" "${ARG_GIT_TAG}" "${_dest}" ${_sub})
        if(XRTC_GIT_CLONE_OK AND EXISTS "${_marker_path}")
            set(_ok TRUE)
        endif()
    endif()

    if(NOT _ok)
        if(ARG_OPTIONAL)
            message(WARNING
                "3rdpart: optional ${ARG_NAME} download failed. "
                "Place it at ${_dest} or pass the corresponding CMake option.")
            return()
        endif()
        message(FATAL_ERROR
            "Failed to download ${ARG_NAME} into ${_dest}. "
            "Check network access to GitHub, or place the source manually.")
    endif()
    message(STATUS "3rdpart: ${ARG_NAME} ready (${_dest})")
endfunction()

message(STATUS "Checking 3rdpart dependencies in ${XRTC_3RDPARTY_DIR}...")

xrtc_ensure_github_dep(
    NAME mbedtls DEST mbedtls MARKER CMakeLists.txt
    GIT_REPO "https://github.com/Mbed-TLS/mbedtls.git"
    GIT_TAG mbedtls-4.1.0
    GIT_SUBMODULES
    URLS
        "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-4.1.0/mbedtls-4.1.0.tar.bz2"
)

xrtc_ensure_github_dep(
    NAME libsrtp DEST libsrtp MARKER CMakeLists.txt
    GIT_REPO "https://github.com/cisco/libsrtp.git"
    GIT_TAG v2.6.0
    URLS
        "https://github.com/cisco/libsrtp/archive/refs/tags/v2.6.0.zip"
        "https://github.com/cisco/libsrtp/archive/refs/tags/v2.6.0.tar.gz"
)

xrtc_ensure_github_dep(
    NAME usrsctp DEST usrsctp MARKER CMakeLists.txt
    GIT_REPO "https://github.com/sctplab/usrsctp.git"
    GIT_TAG 0.9.5.0
    URLS
        "https://github.com/sctplab/usrsctp/archive/refs/tags/0.9.5.0.zip"
        "https://github.com/sctplab/usrsctp/archive/refs/tags/0.9.5.0.tar.gz"
)

if(XRTC_BUILD_DEMO AND WIN32 AND XRTC_DOWNLOAD_FFMPEG
        AND NOT FFMPEG_ROOT
        AND NOT DEFINED ENV{FFMPEG_ROOT}
        AND NOT DEFINED ENV{FFMPEG_DIR}
        AND NOT EXISTS "${XRTC_3RDPARTY_DIR}/ffmpeg/include/libavcodec/avcodec.h")
    xrtc_ensure_github_dep(
        NAME ffmpeg DEST ffmpeg MARKER include/libavcodec/avcodec.h
        OPTIONAL
        TIMEOUT 1800
        URLS
            "https://github.com/GyanD/codexffmpeg/releases/download/6.1.1/ffmpeg-6.1.1-full_build-shared.zip"
            "https://github.com/GyanD/codexffmpeg/releases/download/6.1.1/ffmpeg-6.1.1-full_build-shared.7z"
            "https://www.gyan.dev/ffmpeg/builds/packages/ffmpeg-6.1.1-full_build-shared.7z"
    )
endif()

# ---- mbedTLS（证书/DTLS/指纹） ----
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(DISABLE_PACKAGE_CONFIG_AND_INSTALL ON CACHE BOOL "" FORCE)
if(NOT EXISTS "${XRTC_3RDPARTY_DIR}/mbedtls/library/error.c")
    set(GEN_FILES ON CACHE BOOL "" FORCE)
endif()
add_subdirectory("${XRTC_3RDPARTY_DIR}/mbedtls" "${CMAKE_BINARY_DIR}/3rdpart_c/mbedtls" EXCLUDE_FROM_ALL)

# 版本检查：xrtc_c 需要 mbedTLS >= 4.1.0（PSA API + 分片 ClientHello 重组）
set(_xrtc_mbedtls_build_info "${XRTC_3RDPARTY_DIR}/mbedtls/include/mbedtls/build_info.h")
if(NOT EXISTS "${_xrtc_mbedtls_build_info}")
    message(FATAL_ERROR "mbedTLS version check failed: build_info.h not found")
endif()
file(STRINGS "${_xrtc_mbedtls_build_info}" _xrtc_mbedtls_version_line
     REGEX "#define MBEDTLS_VERSION_STRING[ \t]+\"[0-9.]+\"")
string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" _xrtc_mbedtls_version "${_xrtc_mbedtls_version_line}")
if(NOT _xrtc_mbedtls_version)
    message(FATAL_ERROR "mbedTLS version check failed: cannot parse MBEDTLS_VERSION_STRING")
endif()
if(_xrtc_mbedtls_version VERSION_LESS "4.1.0")
    message(FATAL_ERROR "mbedTLS version ${_xrtc_mbedtls_version} is too old, >= 4.1.0 required")
endif()
message(STATUS "mbedTLS version: ${_xrtc_mbedtls_version} (>= 4.1.0 required)")

# 开启 DTLS-SRTP 与平台线程适配
foreach(_xrtc_mbedtls_target mbedtls mbedx509 tfpsacrypto
        platform extras utilities builtin everest p256-m pqcp)
    if(TARGET ${_xrtc_mbedtls_target})
        target_compile_definitions(${_xrtc_mbedtls_target} PUBLIC
            MBEDTLS_SSL_DTLS_SRTP MBEDTLS_THREADING_C MBEDTLS_THREADING_ALT)
        target_include_directories(${_xrtc_mbedtls_target} PUBLIC
            "${CMAKE_CURRENT_SOURCE_DIR}/xrtc_c"
            "${CMAKE_CURRENT_SOURCE_DIR}/xrtc_c/crypto")
    endif()
endforeach()

# ---- libsrtp（SRTP 加解密） ----
set(LIBSRTP_TEST_APPS OFF CACHE BOOL "" FORCE)
set(ENABLE_OPENSSL OFF CACHE BOOL "" FORCE)
set(ENABLE_MBEDTLS OFF CACHE BOOL "" FORCE)
set(ENABLE_NSS OFF CACHE BOOL "" FORCE)
set(ENABLE_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory("${XRTC_3RDPARTY_DIR}/libsrtp" "${CMAKE_BINARY_DIR}/3rdpart_c/libsrtp" EXCLUDE_FROM_ALL)

set(_xrtc_srtp2_dir "${XRTC_3RDPARTY_DIR}/libsrtp/include/srtp2")
if(NOT EXISTS "${_xrtc_srtp2_dir}/srtp.h")
    file(MAKE_DIRECTORY "${_xrtc_srtp2_dir}")
    file(COPY_FILE "${XRTC_3RDPARTY_DIR}/libsrtp/include/srtp.h"
         "${_xrtc_srtp2_dir}/srtp.h" ONLY_IF_DIFFERENT)
endif()

# ---- usrsctp（DataChannel） ----
set(sctp_build_programs OFF CACHE BOOL "" FORCE)
set(sctp_build_fuzzer OFF CACHE BOOL "" FORCE)
set(sctp_werror OFF CACHE BOOL "" FORCE)
set(sctp_debug OFF CACHE BOOL "" FORCE)
add_subdirectory("${XRTC_3RDPARTY_DIR}/usrsctp" "${CMAKE_BINARY_DIR}/3rdpart_c/usrsctp" EXCLUDE_FROM_ALL)

# ---- xrtc_c 静态库 ----

set(XRTC_C_SRC
    xrtc_c/xrtc.c
    xrtc_c/platform/plat_thread.c
    xrtc_c/platform/plat_time.c
    xrtc_c/platform/plat_socket.c
    xrtc_c/platform/plat_netiface.c
    xrtc_c/util/log.c
    xrtc_c/util/pool.c
    xrtc_c/util/task_ref.c
    xrtc_c/util/mem_track.c
    xrtc_c/util/io_buffer.c
    xrtc_c/util/crc32.c
    xrtc_c/util/random.c
    xrtc_c/net/work_queue.c
    xrtc_c/net/timer_queue.c
    xrtc_c/net/event_loop.c
    xrtc_c/net/udp_transport.c
    xrtc_c/net/dns_resolver.c
    xrtc_c/crypto/certificate.c
    xrtc_c/crypto/srtp_session.c
    xrtc_c/crypto/dtls_session.c
    xrtc_c/data/data_channel.c
    xrtc_c/data/data_channel_registry.c
    xrtc_c/data/sctp_session.c
    xrtc_c/data/data_channel_manager.c
    xrtc_c/ice/stun_message.c
    xrtc_c/ice/ice_utils.c
    xrtc_c/ice/ice_agent.c
    xrtc_c/rtp/rtp_packet.c
    xrtc_c/rtp/h264_payloader.c
    xrtc_c/rtp/h264_depayloader.c
    xrtc_c/rtp/opus_payloader.c
    xrtc_c/rtp/jitter_buffer.c
    xrtc_c/rtp/audio_jitter_buffer.c
    xrtc_c/rtp/video_jitter_buffer.c
    xrtc_c/nack/packet_history.c
    xrtc_c/nack/rtp_rtx_sender.c
    xrtc_c/rtcp/rtcp_packet.c
    xrtc_c/rtcp/rtcp_handler.c
    xrtc_c/rtcp/rtcp_agent.c
    xrtc_c/cc/twcc_sequence_allocator.c
    xrtc_c/cc/twcc_feedback_generator.c
    xrtc_c/cc/twcc_feedback_parser.c
    xrtc_c/cc/packet_send_record.c
    xrtc_c/cc/probe_estimator.c
    xrtc_c/cc/probe_controller.c
    xrtc_c/cc/gcc_controller.c
    xrtc_c/cc/trendline.c
    xrtc_c/cc/inter_arrival.c
    xrtc_c/rtp/rtp_sender.c
    xrtc_c/rtp/rtp_receiver.c
    xrtc_c/sdp/sdp_description.c
    xrtc_c/sdp/sdp_negotiation.c
    xrtc_c/pc/media_track.c
    xrtc_c/pc/peer_connection.c
    xrtc_c/pc/rtc_stats.c
)

add_library(xrtc_c STATIC ${XRTC_C_SRC})

target_include_directories(xrtc_c
    PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/xrtc_c
)

if(UNIX)
    target_compile_definitions(xrtc_c PUBLIC _POSIX_C_SOURCE=200809L)
    target_link_libraries(xrtc_c PUBLIC pthread)
endif()

if(WIN32)
    target_link_libraries(xrtc_c PUBLIC ws2_32)
    # Windows 下 select 的 fd_set 默认仅容纳 64 个 socket
    target_compile_definitions(xrtc_c PUBLIC FD_SETSIZE=1024)
endif()

target_link_libraries(xrtc_c PUBLIC mbedtls mbedx509 tfpsacrypto srtp2 usrsctp)

if(XRTC_MEM_TRACK)
    target_compile_definitions(xrtc_c PUBLIC XRTC_MEM_TRACK)
endif()

if(MSVC)
    target_compile_definitions(xrtc_c PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(xrtc_c PRIVATE /utf-8 /W4 /wd4100)
else()
    target_compile_options(xrtc_c PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wno-unused-parameter)
endif()

# MEM_TRACK：GNU ld --wrap 需要下发到每个可执行目标的链接选项
function(xrtc_apply_mem_track tgt)
    if(XRTC_MEM_TRACK AND NOT MSVC)
        target_link_options(${tgt} PRIVATE
            -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=free)
    endif()
endfunction()

# ---- 自测（默认关闭；需存在 tests/ 目录） ----

if(XRTC_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    enable_testing()
    foreach(t test_pool test_work_queue test_timer test_udp_loopback test_dtls_handshake test_ice_role_conflict test_recv_path test_sdp test_pc_loopback test_data_channel test_dc_loopback test_twcc_parser test_packet_send_record test_gcc_controller test_trendline test_plat_thread test_rtp_sender test_probe_estimator test_probe_controller)
        add_executable(${t} tests/${t}.c)
        target_link_libraries(${t} PRIVATE xrtc_c)
        target_include_directories(${t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/xrtc_c)
        xrtc_apply_mem_track(${t})
        add_test(NAME ${t} COMMAND ${t})
        if(t STREQUAL "test_plat_thread" OR t STREQUAL "test_rtp_sender")
            set_tests_properties(${t} PROPERTIES TIMEOUT 15)
        endif()
        if(MSVC)
            target_compile_definitions(${t} PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
            target_compile_options(${t} PRIVATE /utf-8 /W4 /wd4100)
        else()
            target_compile_options(${t} PRIVATE -Wall -Wextra -Wpedantic)
        endif()
    endforeach()
endif()

# ---- demo ----

if(XRTC_BUILD_DEMO)
    # FFmpeg 查找顺序：
    #   1. -DFFMPEG_ROOT=...  2. 环境变量 FFMPEG_ROOT / FFMPEG_DIR
    #   3. ${XRTC_3RDPARTY_DIR}/ffmpeg（Windows 预编译包）
    #   4. 系统安装（find_path/find_library）
    set(XRTC_C_FFMPEG_ROOT "")
    if(FFMPEG_ROOT)
        set(XRTC_C_FFMPEG_ROOT "${FFMPEG_ROOT}")
    elseif(DEFINED ENV{FFMPEG_ROOT})
        set(XRTC_C_FFMPEG_ROOT "$ENV{FFMPEG_ROOT}")
    elseif(DEFINED ENV{FFMPEG_DIR})
        set(XRTC_C_FFMPEG_ROOT "$ENV{FFMPEG_DIR}")
    elseif(EXISTS "${XRTC_3RDPARTY_DIR}/ffmpeg/include/libavcodec/avcodec.h")
        if(WIN32)
            set(XRTC_C_FFMPEG_ROOT "${XRTC_3RDPARTY_DIR}/ffmpeg")
        endif()
    endif()

    set(XRTC_C_FFMPEG_FOUND FALSE)
    set(XRTC_C_FFMPEG_BIN_DIR "")
    if(XRTC_C_FFMPEG_ROOT AND EXISTS "${XRTC_C_FFMPEG_ROOT}/include/libavcodec/avcodec.h")
        if(EXISTS "${XRTC_C_FFMPEG_ROOT}/lib/x64")
            set(_ff_lib_dir "${XRTC_C_FFMPEG_ROOT}/lib/x64")
        else()
            set(_ff_lib_dir "${XRTC_C_FFMPEG_ROOT}/lib")
        endif()
        if(EXISTS "${XRTC_C_FFMPEG_ROOT}/bin")
            set(XRTC_C_FFMPEG_BIN_DIR "${XRTC_C_FFMPEG_ROOT}/bin")
        endif()
        set(XRTC_C_FFMPEG_INCLUDE "${XRTC_C_FFMPEG_ROOT}/include")
        set(XRTC_C_FFMPEG_LIB_DIR "${_ff_lib_dir}")
        set(XRTC_C_FFMPEG_FOUND TRUE)
    else()
        find_path(XRTC_C_SYS_FF_INC libavcodec/avcodec.h)
        if(XRTC_C_SYS_FF_INC)
            set(XRTC_C_FFMPEG_INCLUDE "${XRTC_C_SYS_FF_INC}")
            set(XRTC_C_FFMPEG_LIB_DIR "")
            set(XRTC_C_FFMPEG_FOUND TRUE)
        endif()
    endif()

    if(XRTC_C_FFMPEG_FOUND)
        set(_ff_names avcodec avformat avutil avdevice swscale swresample)
        set(_ff_libs "")
        set(_ff_ok TRUE)
        foreach(_n IN LISTS _ff_names)
            find_library(XRTC_C_FF_LIB_${_n}
                NAMES ${_n} lib${_n}
                PATHS "${XRTC_C_FFMPEG_LIB_DIR}" "${XRTC_C_FFMPEG_BIN_DIR}")
            if(NOT XRTC_C_FF_LIB_${_n})
                message(WARNING "FFmpeg library '${_n}' not found; skip demo_web_c / demo_mediasoup_c")
                set(_ff_ok FALSE)
            endif()
            list(APPEND _ff_libs "${XRTC_C_FF_LIB_${_n}}")
        endforeach()
    endif()

    # cJSON v1.7.18（内置于 demo/demo_mediasoup/cjson）
    add_library(cjson STATIC demo/demo_mediasoup/cjson/cJSON.c)
    target_include_directories(cjson PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/demo/demo_mediasoup/cjson)
    if(MSVC)
        target_compile_definitions(cjson PRIVATE _CRT_SECURE_NO_WARNINGS)
        target_compile_options(cjson PRIVATE /W3)
    endif()

    if(XRTC_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests")
        add_executable(test_ms_subscriber tests/test_ms_subscriber.c)
        target_link_libraries(test_ms_subscriber PRIVATE xrtc_c cjson)
        target_include_directories(test_ms_subscriber PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/xrtc_c)
        xrtc_apply_mem_track(test_ms_subscriber)
        add_test(NAME test_ms_subscriber COMMAND test_ms_subscriber)
        if(MSVC)
            target_compile_definitions(test_ms_subscriber PRIVATE
                _CRT_SECURE_NO_WARNINGS NOMINMAX)
            target_compile_options(test_ms_subscriber PRIVATE /utf-8 /W4 /wd4100)
        else()
            target_compile_options(test_ms_subscriber PRIVATE
                -Wall -Wextra -Wpedantic)
        endif()
    endif()

    if(XRTC_C_FFMPEG_FOUND AND _ff_ok)
        # ---- demo_web_c：内置 HTTP/WS 信令 + 浏览器直连互通 ----
        add_executable(demo_web_c
            demo/demo_web/main.c
            demo/demo_web/rtc_json_util.c
            demo/demo_web/rtc_manager.c
            demo/demo_web/rtc_session.c
            demo/demo_web/rtc_ws_http.c
            demo/demo_web/rtc_capture.c
        )
        target_link_libraries(demo_web_c PRIVATE xrtc_c ${_ff_libs})
        target_include_directories(demo_web_c PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/xrtc_c
            ${CMAKE_CURRENT_SOURCE_DIR}/demo/demo_web)
        target_include_directories(demo_web_c SYSTEM PRIVATE
            "${XRTC_C_FFMPEG_INCLUDE}")
        xrtc_apply_mem_track(demo_web_c)
        if(MSVC)
            target_compile_definitions(demo_web_c PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
            target_compile_options(demo_web_c PRIVATE /utf-8 /W4 /wd4100)
        else()
            target_compile_options(demo_web_c PRIVATE -Wall -Wextra -Wpedantic)
        endif()
        add_custom_command(TARGET demo_web_c POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_CURRENT_SOURCE_DIR}/demo/demo_web/web"
                "$<TARGET_FILE_DIR:demo_web_c>/web")

        # ---- demo_mediasoup_c：对接 mediasoup SFU 的推流/订阅 ----
        add_executable(demo_mediasoup_c
            demo/demo_mediasoup/main.c
            demo/demo_mediasoup/ms_signaling.c
            demo/demo_mediasoup/ms_publisher.c
            demo/demo_mediasoup/ms_subscriber.c
            demo/demo_mediasoup/rtc_ws_http.c
            demo/demo_mediasoup/rtc_capture.c
        )
        target_link_libraries(demo_mediasoup_c PRIVATE xrtc_c ${_ff_libs} cjson)
        target_include_directories(demo_mediasoup_c PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/xrtc_c
            ${CMAKE_CURRENT_SOURCE_DIR}/demo/demo_mediasoup)
        target_include_directories(demo_mediasoup_c SYSTEM PRIVATE
            "${XRTC_C_FFMPEG_INCLUDE}")
        xrtc_apply_mem_track(demo_mediasoup_c)
        if(MSVC)
            target_compile_definitions(demo_mediasoup_c PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
            target_compile_options(demo_mediasoup_c PRIVATE /utf-8 /W4 /wd4100)
        else()
            target_compile_options(demo_mediasoup_c PRIVATE -Wall -Wextra -Wpedantic)
        endif()

        # Windows：将 FFmpeg DLL 拷贝到可执行文件同目录
        if(WIN32 AND XRTC_C_FFMPEG_BIN_DIR)
            file(GLOB _ff_dlls "${XRTC_C_FFMPEG_BIN_DIR}/*.dll")
            if(_ff_dlls)
                add_custom_command(TARGET demo_web_c POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        ${_ff_dlls} "$<TARGET_FILE_DIR:demo_web_c>")
                add_custom_command(TARGET demo_mediasoup_c POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        ${_ff_dlls} "$<TARGET_FILE_DIR:demo_mediasoup_c>")
            endif()
        endif()
    else()
        message(WARNING "FFmpeg not found; skip demo_web_c / demo_mediasoup_c "
            "(pass -DFFMPEG_ROOT=... or install system FFmpeg dev packages)")
    endif()
endif()
