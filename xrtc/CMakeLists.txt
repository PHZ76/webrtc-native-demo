# xrtc — C++20 WebRTC 客户端（重构后）+ Demo
#
# 构建：
#   cmake -S . -B build
#   cmake --build build --config Release
#   bash build_hisi_deps.sh  # 海思第三方 C 库：本地源码交叉编译并自动部署到 demo_hisi
#
# 配置阶段会检查 3rdpart：目录不存在则创建，缺失的依赖从 GitHub 下载。
#
# 可选：
#   -DXRTC_BUILD_DEMO=OFF          只编 xrtc 库
#   -DXRTC_BUILD_TESTS=OFF         不编轻量自测
#   -DXRTC_DOWNLOAD_DEPS=OFF       禁止自动下载（需自行备齐 3rdpart）
#   -DXRTC_GH_PROXIES=""           禁用 GitHub 代理镜像回退（默认直连失败后
#                                  依次尝试 gh-proxy.com / ghproxy.net）
#   -DFFMPEG_ROOT=C:/path/to/ffmpeg
#   -DXRTC_DOWNLOAD_FFMPEG=ON      Windows 下未找到 FFmpeg 时自动下载预编译包
#   -DXRTC_MEM_TRACK=ON            开启进程级内存统计（全局 new/delete 拦截，
#                                  统计 C++ 堆；C 库桶需 GNU ld --wrap，见
#                                  xrtc/net/mem_track.h 与 demo_ipc Makefile）
#
# 详见 docs/REWRITE_PLAN.md

cmake_minimum_required(VERSION 3.21)
# usrsctp 仍声明 cmake_minimum_required < 3.5，
# CMake 4+ 会直接拒绝；统一抬到 3.5 以沿用旧第三方脚本。
set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "" FORCE)
project(xrtc_workspace LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

option(XRTC_BUILD_DEMO  "Build the camera/signaling demo" ON)
option(XRTC_BUILD_TESTS "Build xrtc lightweight self-tests" ON)
option(XRTC_DOWNLOAD_DEPS "Download missing 3rdpart dependencies from GitHub" ON)
option(XRTC_DOWNLOAD_FFMPEG "Download a Windows FFmpeg shared build when FFMPEG_ROOT is unset" ON)
option(XRTC_DOWNLOAD_SDL2 "Download a Windows SDL2 VC development package when SDL2_ROOT is unset" ON)
option(XRTC_MEM_TRACK "Enable xrtc memory tracking (global new/delete interception; see xrtc/net/mem_track.h)" OFF)

# GitHub 直连失败时的代理镜像前缀（国内网络常见；直连 URL 总是最先尝试）。
# 传 -DXRTC_GH_PROXIES="" 可彻底禁用。
set(XRTC_GH_PROXIES "https://gh-proxy.com;https://ghproxy.net"
    CACHE STRING "Proxy prefixes appended as fallback for github.com download URLs")

# xrtc_with_proxy_urls(<out> <url...>)：原样保留直连 URL，并为每个
# github.com / raw.githubusercontent.com URL 追加代理镜像变体（排最后）。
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

set(XRTC_3RDPARTY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdpart")
set(XRTC_3RDPARTY_DL_DIR "${CMAKE_BINARY_DIR}/_3rdpart_download")

# ----------------------------------------------------------------------------
# 3rdpart：缺失则创建；依赖不齐则从 GitHub 下载到 3rdpart/<name>
# ----------------------------------------------------------------------------
if(NOT EXISTS "${XRTC_3RDPARTY_DIR}")
    message(STATUS "3rdpart not found, creating ${XRTC_3RDPARTY_DIR}")
    file(MAKE_DIRECTORY "${XRTC_3RDPARTY_DIR}")
endif()

# 下载不依赖某一种工具。GitHub Release 会 302，且部分环境 CMake TLS 会握手失败；
# 必须先走能跟跳转、能绕过吊销检查的客户端，CMake 内置下载放最后并快速放弃。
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

    # 1) curl：Win10+ 常自带；-L 跟 GitHub 302；Windows 跳过吊销检查。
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

    # 2) PowerShell（Windows 必有，无 curl 时的主路径）
    find_program(XRTC_POWERSHELL_EXECUTABLE NAMES pwsh pwsh.exe powershell powershell.exe)
    if(XRTC_POWERSHELL_EXECUTABLE)
        set(_ps1 "${CMAKE_BINARY_DIR}/_3rdpart_download/_fetch.ps1")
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

    # 4) CMake 内置：干净网络可用；SSL 失败立即停，绝不卡满大文件 TIMEOUT。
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

# xrtc_ensure_github_dep(NAME <n> DEST <rel> MARKER <file> URLS <url...>
#                        [OPTIONAL] [GIT_REPO <url> GIT_TAG <tag> [GIT_SUBMODULES]])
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
        message(FATAL_ERROR
            "3rdpart missing ${ARG_NAME} at ${_dest} (need ${ARG_MARKER}). "
            "Enable -DXRTC_DOWNLOAD_DEPS=ON or place the source there.")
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

        # 单文件依赖（如 cpp-httplib 的 httplib.h）直接落盘，不解压。
        get_filename_component(_marker_name "${ARG_MARKER}" NAME)
        if(_fname STREQUAL "${_marker_name}")
            file(MAKE_DIRECTORY "${_dest}")
            file(COPY_FILE "${_archive}" "${_marker_path}")
            if(EXISTS "${_marker_path}")
                set(_ok TRUE)
                break()
            endif()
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

message(STATUS "Checking 3rdpart dependencies...")

# mbedTLS 4.1.0 LTS（内含 TF-PSA-Crypto 1.1.0 子树）：优先官方 release 包。
# 4.x 起分片 ClientHello 由 mbedTLS 服务端原生重组（3.6.4 不支持）。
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

if(XRTC_BUILD_DEMO)
    xrtc_ensure_github_dep(
        NAME cpp_httplib DEST cpp_httplib MARKER httplib.h
        GIT_REPO "https://github.com/yhirose/cpp-httplib.git"
        GIT_TAG v0.43.1
        URLS
            "https://github.com/yhirose/cpp-httplib/archive/refs/tags/v0.43.1.zip"
            "https://github.com/yhirose/cpp-httplib/archive/refs/tags/v0.43.1.tar.gz"
            "https://raw.githubusercontent.com/yhirose/cpp-httplib/v0.43.1/httplib.h"
    )
    # Dear ImGui（固定 v1.91.5）：demo_mediasoup 的 --ui 会议 App 使用，
    # 后端选 SDL2 + SDLRenderer（复用 xrtc_sdl2_deps 的窗口/渲染器）。
    # 可选依赖：下载失败不阻断 CLI/headless 构建，仅关闭 --ui。
    option(XRTC_BUILD_IMGUI_UI "Build the ImGui conference UI (--ui) for demo_mediasoup" ON)
    if(XRTC_BUILD_IMGUI_UI)
        xrtc_ensure_github_dep(
            NAME imgui DEST imgui MARKER imgui.h
            OPTIONAL
            GIT_REPO "https://github.com/ocornut/imgui.git"
            GIT_TAG v1.91.5
            URLS
                "https://github.com/ocornut/imgui/archive/refs/tags/v1.91.5.zip"
                "https://github.com/ocornut/imgui/archive/refs/tags/v1.91.5.tar.gz"
        )
    endif()
    if(WIN32 AND XRTC_DOWNLOAD_FFMPEG
            AND NOT FFMPEG_ROOT
            AND NOT DEFINED ENV{FFMPEG_ROOT}
            AND NOT DEFINED ENV{FFMPEG_DIR}
            AND NOT EXISTS "${XRTC_3RDPARTY_DIR}/ffmpeg/include/libavcodec/avcodec.h")
        # Demo 需要 avdevice（摄像头），必须用 full/gpl-shared，不能用 essentials。
        # 下载失败只警告，不阻断 xrtc 库配置。
        # 版本固定 6.1.1：与 Ubuntu 24.04 系统 FFmpeg（6.1）对齐，
        # 保证 Windows/Linux 两端 demo 编译行为一致。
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
endif()

# ----------------------------------------------------------------------------
# mbedTLS 4.1 LTS（含 TF-PSA-Crypto 子模块）
# ----------------------------------------------------------------------------
# 硬性版本门槛：xrtc 的 crypto 代码使用 4.x 专有 API（PSA 密钥生成、
# mbedtls_pk_copy_from_psa 等），且 < 3.6.6 / < 4.1.0 的服务端不支持分片
# ClientHello 重组（真实浏览器握手会失败）。低版本直接配置期报错，
# 避免编译出一堆莫名其妙的错误。
set(_mbedtls_ver_hdr "${XRTC_3RDPARTY_DIR}/mbedtls/include/mbedtls/build_info.h")
if(EXISTS "${_mbedtls_ver_hdr}")
    file(STRINGS "${_mbedtls_ver_hdr}" _mbedtls_ver_line
         REGEX "#define MBEDTLS_VERSION_STRING[ \t]+\"[0-9.]+\"")
    string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+"
           XRTC_MBEDTLS_VERSION "${_mbedtls_ver_line}")
endif()
if(NOT XRTC_MBEDTLS_VERSION)
    message(FATAL_ERROR
        "mbedTLS 版本无法识别：缺少 ${_mbedtls_ver_hdr}。"
        "请删除 3rdpart/mbedtls 后重新配置（将自动下载 4.1.0）。")
elseif(XRTC_MBEDTLS_VERSION VERSION_LESS "4.1.0")
    message(FATAL_ERROR
        "mbedTLS >= 4.1.0 必需，当前 3rdpart/mbedtls 为 ${XRTC_MBEDTLS_VERSION}。"
        "请删除 3rdpart/mbedtls 后重新配置（将自动下载 4.1.0）。")
endif()
message(STATUS "mbedTLS version: ${XRTC_MBEDTLS_VERSION}")

set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING  OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(DISABLE_PACKAGE_CONFIG_AND_INSTALL ON CACHE BOOL "" FORCE)
# 若 3rdpart/mbedtls 是 git 快照（无预生成文件），需要 Perl+Python 现场生成；
# 官方 release 包自带生成文件，可保持 GEN_FILES 默认（Windows 上 OFF）。
if(NOT EXISTS "${XRTC_3RDPARTY_DIR}/mbedtls/library/error.c")
    set(GEN_FILES ON CACHE BOOL "" FORCE)
endif()
add_subdirectory("${XRTC_3RDPARTY_DIR}/mbedtls" EXCLUDE_FROM_ALL)

# DTLS-SRTP 在默认 mbedtls_config.h 里是注释掉的；必须在编译库本身时打开。
# PUBLIC 使定义经 target_link_libraries 传播给 xrtc（dtls_session.cpp 依赖）。
foreach(_mbed_tgt mbedtls mbedx509 tfpsacrypto)
    if(TARGET ${_mbed_tgt})
        target_compile_definitions(${_mbed_tgt} PUBLIC MBEDTLS_SSL_DTLS_SRTP)
    endif()
endforeach()

# ----------------------------------------------------------------------------
# libsrtp 2.6
# ----------------------------------------------------------------------------
set(LIBSRTP_TEST_APPS OFF CACHE BOOL "" FORCE)
set(ENABLE_OPENSSL OFF CACHE BOOL "" FORCE)
set(ENABLE_MBEDTLS OFF CACHE BOOL "" FORCE)
set(ENABLE_NSS OFF CACHE BOOL "" FORCE)
set(ENABLE_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory("${XRTC_3RDPARTY_DIR}/libsrtp" EXCLUDE_FROM_ALL)

# KVS / xrtc 一律按 <srtp2/srtp.h> 引用。仓库里已有 shim；缺失时补一份。
set(_srtp_inc "${XRTC_3RDPARTY_DIR}/libsrtp/include")
if(NOT EXISTS "${_srtp_inc}/srtp2/srtp.h" AND EXISTS "${_srtp_inc}/srtp.h")
    file(MAKE_DIRECTORY "${_srtp_inc}/srtp2")
    file(COPY_FILE "${_srtp_inc}/srtp.h" "${_srtp_inc}/srtp2/srtp.h")
endif()

# ----------------------------------------------------------------------------
# usrsctp（DataChannel / SctpSession 已提前落地，必须链接）
# ----------------------------------------------------------------------------
set(sctp_build_programs OFF CACHE BOOL "" FORCE)
set(sctp_build_fuzzer OFF CACHE BOOL "" FORCE)
set(sctp_werror OFF CACHE BOOL "" FORCE)
set(sctp_debug OFF CACHE BOOL "" FORCE)
add_subdirectory("${XRTC_3RDPARTY_DIR}/usrsctp" EXCLUDE_FROM_ALL)

# ----------------------------------------------------------------------------
# xrtc 静态库
# ----------------------------------------------------------------------------
set(XRTC_BUILD_TESTS ${XRTC_BUILD_TESTS} CACHE BOOL "" FORCE)
add_subdirectory(xrtc)

# ----------------------------------------------------------------------------
# Demo
# ----------------------------------------------------------------------------
if(XRTC_BUILD_DEMO)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/demo/demo_web/CMakeLists.txt")
        add_subdirectory(demo/demo_web)
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/demo/demo_mediasoup/CMakeLists.txt")
        add_subdirectory(demo/demo_mediasoup)
    endif()
endif()

message(STATUS "xrtc workspace configured")
message(STATUS "  C++ standard : ${CMAKE_CXX_STANDARD}")
message(STATUS "  3rdpart dir  : ${XRTC_3RDPARTY_DIR}")
message(STATUS "  Build demo   : ${XRTC_BUILD_DEMO}")
message(STATUS "  Build tests  : ${XRTC_BUILD_TESTS}")
