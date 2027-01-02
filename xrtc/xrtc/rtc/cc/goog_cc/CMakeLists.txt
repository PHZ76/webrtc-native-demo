# xrtc_goog_cc — Google WebRTC GoogCC 拥塞控制内核静态库。
# 遵循 LICENSE (BSD-3-Clause) 与 PATENTS。
# 仅包含算法内核（webrtc/）与最小 C++17 兼容层（compat/），无外部运行库依赖。

add_library(xrtc_goog_cc STATIC)
add_library(xrtc_goog_cc::xrtc_goog_cc ALIAS xrtc_goog_cc)

file(GLOB_RECURSE XRTC_GOOG_CC_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/webrtc/*.cc")

target_sources(xrtc_goog_cc PRIVATE ${XRTC_GOOG_CC_SOURCES})

target_include_directories(xrtc_goog_cc
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/compat"
        "${CMAKE_CURRENT_SOURCE_DIR}/webrtc"
    PRIVATE
        # compat/cc_log.h 映射到 xrtc 日志（net/logger.h）。
        "${CMAKE_CURRENT_SOURCE_DIR}/../../..")

target_compile_features(xrtc_goog_cc PUBLIC cxx_std_17)

if(MSVC)
    target_compile_options(xrtc_goog_cc PRIVATE /utf-8 /W1 /wd4244 /wd4267 /wd4309 /wd4018 /wd4146)
    target_compile_definitions(xrtc_goog_cc PRIVATE
        _CRT_SECURE_NO_WARNINGS
        NOMINMAX
        WIN32_LEAN_AND_MEAN)
else()
    target_compile_options(xrtc_goog_cc PRIVATE -w)
endif()
