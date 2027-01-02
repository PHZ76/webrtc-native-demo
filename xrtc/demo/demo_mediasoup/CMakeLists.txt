# xrtc_ms_client：xrtc C++ 客户端推流/订阅 mediasoup（原 xrtc_sfu/client，已并入 xrtc_native 统一归类）。
# 由 xrtc_native 工程统一编译；xrtc_sfu 仅保留 Node 信令服务端与 web 前端。
#
# 依赖：
#   - xrtc 及全部传递依赖 target（xrtc_native 根工程提供）
#   - cJSON（下沉在 xrtc_native/demo/cjson，纯 C 无异常）
#   - cpp-httplib（复用 xrtc_native/3rdpart 固定的 v0.43.1 单头文件；WebSocketClient 在此）
#   - FFmpeg：复用 demo_web 已探测好的 xrtc_ffmpeg_deps target（media_capture 需要 avdevice）
#   - SDL2：可选；demo_web 探测到 xrtc_sdl2_deps target 时启用网格渲染，否则 --headless

cmake_minimum_required(VERSION 3.21)

# ----------------------------------------------------------------------------
# cJSON（本 demo 自包含，无异常）
# ----------------------------------------------------------------------------
set(XRTC_DEMO_CJSON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/cjson")
if(NOT TARGET xrtc_demo_cjson)
    add_library(xrtc_demo_cjson STATIC "${XRTC_DEMO_CJSON_DIR}/cJSON.c")
    target_include_directories(xrtc_demo_cjson PUBLIC "${XRTC_DEMO_CJSON_DIR}")
    if(MSVC)
        target_compile_options(xrtc_demo_cjson PRIVATE /W1)
        target_compile_definitions(xrtc_demo_cjson PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(xrtc_demo_cjson PRIVATE -w)
    endif()
endif()

# ----------------------------------------------------------------------------
# cpp-httplib（复用 xrtc_native 固定的 v0.43.1 单头文件）
# ----------------------------------------------------------------------------
set(CPPHTTPLIB_ROOT "${CMAKE_SOURCE_DIR}/3rdpart/cpp_httplib")
if(NOT EXISTS "${CPPHTTPLIB_ROOT}/httplib.h")
    message(FATAL_ERROR "cpp-httplib missing at ${CPPHTTPLIB_ROOT}")
endif()
add_library(cpp_httplib INTERFACE)
target_include_directories(cpp_httplib INTERFACE "${CPPHTTPLIB_ROOT}")
target_compile_definitions(cpp_httplib INTERFACE
    CPPHTTPLIB_NO_BROTLI
    CPPHTTPLIB_NO_ZLIB
)

# ----------------------------------------------------------------------------
# FFmpeg / SDL2：复用 demo_web 探测结果；FFmpeg 缺失时跳过本目录。
# ----------------------------------------------------------------------------
if(NOT TARGET xrtc_ffmpeg_deps)
    message(WARNING "Skip demo_mediasoup: FFmpeg not found (demo_web skipped).")
    return()
endif()

set(MS_SDL2_FOUND FALSE)
if(TARGET xrtc_sdl2_deps)
    set(MS_SDL2_FOUND TRUE)
else()
    message(WARNING
        "demo_mediasoup: SDL2 not found; building without grid rendering "
        "(client behaves as --headless).")
endif()

# ----------------------------------------------------------------------------
# Dear ImGui（固定 v1.91.5，源在 xrtc_native/3rdpart/imgui）：仅 --ui 会议 App 需要。
# 后端用 SDL2 + SDLRenderer，与 MediaGrid 宿主模式共用同一个 SDL_Renderer。
# 依赖缺失或 SDL2 不可用时关闭 UI，不影响 CLI/headless 客户端。
# ----------------------------------------------------------------------------
set(MS_IMGUI_UI_FOUND FALSE)
if(XRTC_BUILD_IMGUI_UI AND MS_SDL2_FOUND)
    set(_imgui_root "${CMAKE_SOURCE_DIR}/3rdpart/imgui")
    if(EXISTS "${_imgui_root}/imgui.h" AND
       EXISTS "${_imgui_root}/backends/imgui_impl_sdl2.h" AND
       EXISTS "${_imgui_root}/backends/imgui_impl_sdlrenderer2.h")
        add_library(xrtc_imgui STATIC
            "${_imgui_root}/imgui.cpp"
            "${_imgui_root}/imgui_draw.cpp"
            "${_imgui_root}/imgui_tables.cpp"
            "${_imgui_root}/imgui_widgets.cpp"
            "${_imgui_root}/backends/imgui_impl_sdl2.cpp"
            "${_imgui_root}/backends/imgui_impl_sdlrenderer2.cpp"
        )
        target_include_directories(xrtc_imgui PUBLIC
            "${_imgui_root}"
            "${_imgui_root}/backends"
        )
        target_link_libraries(xrtc_imgui PUBLIC xrtc_sdl2_deps)
        if(MSVC)
            target_compile_options(xrtc_imgui PRIVATE /utf-8 /W3 /wd4244 /wd4267)
            target_compile_definitions(xrtc_imgui PRIVATE
                _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
        endif()
        set(MS_IMGUI_UI_FOUND TRUE)
        message(STATUS "demo_mediasoup: ImGui UI (--ui) enabled")
    else()
        message(WARNING
            "demo_mediasoup: imgui sources missing at ${_imgui_root}; "
            "the --ui conference app is disabled.")
    endif()
endif()

# ----------------------------------------------------------------------------
# 阶段 0 冒烟目标：验证 xrtc 传递依赖、cJSON、cpp-httplib 三者可同进程编译链接。
# ----------------------------------------------------------------------------
add_executable(xrtc_ms_client_smoke smoke_main.cpp)
target_link_libraries(xrtc_ms_client_smoke PRIVATE
    xrtc
    xrtc_demo_cjson
    cpp_httplib
)
if(WIN32)
    target_compile_definitions(xrtc_ms_client_smoke PRIVATE
        _CRT_SECURE_NO_WARNINGS
        NOMINMAX
        WIN32_LEAN_AND_MEAN
    )
    target_compile_options(xrtc_ms_client_smoke PRIVATE /utf-8 /W3)
endif()

# ----------------------------------------------------------------------------
# 正式客户端 xrtc_ms_client。
# 本 demo 自包含：采集/渲染实现（media_capture/media_grid/demo_log）已从
# demo_web 拷贝到 src/ 下维护，不再跨目录引用其他 demo 的源码。
# ----------------------------------------------------------------------------
set(DEMO_MEDIASOUP_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
set(MS_CLIENT_SRC
    "${DEMO_MEDIASOUP_DIR}/main.cpp"
    "${DEMO_MEDIASOUP_DIR}/ms_signaling.cpp"
    "${DEMO_MEDIASOUP_DIR}/ms_publish_session.cpp"
    "${DEMO_MEDIASOUP_DIR}/ms_subscribe_session.cpp"
    "${DEMO_MEDIASOUP_DIR}/ms_subscriber.cpp"
    "${DEMO_MEDIASOUP_DIR}/src/media/media_capture.cpp"
    "${DEMO_MEDIASOUP_DIR}/src/media/media_grid.cpp"
)
# --ui 会议 App 源（ImGui 可用时才编译进主目标）。
if(MS_IMGUI_UI_FOUND)
    list(APPEND MS_CLIENT_SRC
        "${DEMO_MEDIASOUP_DIR}/ui/conference_controller.cpp"
        "${DEMO_MEDIASOUP_DIR}/ui/app_ui.cpp"
    )
endif()
add_executable(xrtc_ms_client ${MS_CLIENT_SRC})
target_include_directories(xrtc_ms_client PRIVATE
    "${DEMO_MEDIASOUP_DIR}"
    "${DEMO_MEDIASOUP_DIR}/src"
)
target_link_libraries(xrtc_ms_client PRIVATE
    xrtc
    xrtc_demo_cjson
    cpp_httplib
    xrtc_ffmpeg_deps
)
if(MS_SDL2_FOUND)
    target_link_libraries(xrtc_ms_client PRIVATE xrtc_sdl2_deps)
    target_compile_definitions(xrtc_ms_client PRIVATE XRTC_DEMO_HAVE_SDL2)
endif()
if(MS_IMGUI_UI_FOUND)
    target_link_libraries(xrtc_ms_client PRIVATE xrtc_imgui)
    target_compile_definitions(xrtc_ms_client PRIVATE XRTC_DEMO_HAVE_IMGUI)
endif()
if(WIN32)
    target_link_libraries(xrtc_ms_client PRIVATE
        ws2_32 iphlpapi ole32 oleaut32 strmiids uuid bcrypt)
    target_compile_definitions(xrtc_ms_client PRIVATE
        _CRT_SECURE_NO_WARNINGS
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        CPPHTTPLIB_NO_BROTLI
        CPPHTTPLIB_NO_ZLIB
    )
    target_compile_options(xrtc_ms_client PRIVATE /utf-8 /W3)
    # Release 也生成 PDB：用户环境崩溃/卡死时可直接对转储做符号化分析。
    target_compile_options(xrtc_ms_client PRIVATE $<$<CONFIG:Release>:/Zi>)
    target_link_options(xrtc_ms_client PRIVATE $<$<CONFIG:Release>:/DEBUG /OPT:REF /OPT:ICF>)
else()
    target_link_libraries(xrtc_ms_client PRIVATE pthread)
    target_compile_options(xrtc_ms_client PRIVATE -Wall -Wextra)
endif()

# Windows shared FFmpeg / SDL2：把 DLL 拷到 exe 旁。
if(WIN32)
    xrtc_ffmpeg_copy_dlls(xrtc_ms_client)
    if(MS_SDL2_FOUND)
        xrtc_sdl2_copy_dlls(xrtc_ms_client)
    endif()
endif()
