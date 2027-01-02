# xrtc — C++20 WebRTC client static library.
#
# 由根 CMakeLists.txt add_subdirectory(xrtc) 引入。
# 父项目必须先提供：mbedtls / mbedx509 / tfpsacrypto / srtp2 / usrsctp。

cmake_minimum_required(VERSION 3.21)

if(NOT DEFINED PROJECT_NAME OR PROJECT_NAME STREQUAL "")
    project(xrtc CXX)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

foreach(_dep mbedtls mbedx509 tfpsacrypto srtp2 usrsctp)
    if(NOT TARGET ${_dep})
        message(FATAL_ERROR
            "xrtc requires target '${_dep}' but it was not found. "
            "Configure from the repository root CMakeLists.txt.")
    endif()
endforeach()

file(GLOB XRTC_NET_SRC CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/net/*.cpp")
file(GLOB_RECURSE XRTC_RTC_SRC CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/rtc/*.cpp")

# goog_cc 是独立的 Google WebRTC GoogCC 内核静态库（自有 CMakeLists 与编译选项），
# 不并入 xrtc 的 GLOB 源集。
list(FILTER XRTC_RTC_SRC EXCLUDE REGEX "/rtc/cc/goog_cc/")

add_subdirectory(rtc/cc/goog_cc)

set(XRTC_ALL_SRC
    ${XRTC_NET_SRC}
    ${XRTC_RTC_SRC}
)

if(NOT XRTC_ALL_SRC)
    message(FATAL_ERROR "xrtc: no source files found")
endif()

add_library(xrtc STATIC ${XRTC_ALL_SRC})
add_library(xrtc::xrtc ALIAS xrtc)

target_include_directories(xrtc
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../3rdpart/libsrtp/include
)

target_link_libraries(xrtc
    PUBLIC
        mbedtls
        mbedx509
        tfpsacrypto
        srtp2
        usrsctp
        xrtc_goog_cc
)

if(UNIX)
    target_link_libraries(xrtc PUBLIC pthread)
endif()

# 内存统计（XRTC_MEM_TRACK=ON 时定义同名宏，见 net/mem_track.h/.cpp）。
# 注意：demo_ipc 不经 CMake（自带 Makefile），其 MEM_TRACK=1 独立下发该宏。
if(XRTC_MEM_TRACK)
    target_compile_definitions(xrtc PRIVATE XRTC_MEM_TRACK)
endif()

if(WIN32)
    target_link_libraries(xrtc PUBLIC ws2_32 iphlpapi)
    # select 的 fd_set 默认仅容纳 64 个 socket（ICE 每网卡一个，不够用），
    # 提升到 1024。必须作为编译定义下发，保证所有包含 winsock2.h 的 TU
    # 看到的 fd_set 大小一致；在单个头文件里 #define 会因包含顺序失效。
    target_compile_definitions(xrtc PUBLIC FD_SETSIZE=1024)
endif()

if(MSVC)
    target_compile_definitions(xrtc PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(xrtc PRIVATE /utf-8 /W4 /wd4127 /wd4324)
else()
    target_compile_options(xrtc PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

option(XRTC_BUILD_TESTS "Build xrtc lightweight self-tests" ON)
if(XRTC_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/recv_path_tests.cpp")
    enable_testing()
    add_executable(xrtc_recv_tests tests/recv_path_tests.cpp)
    target_link_libraries(xrtc_recv_tests PRIVATE xrtc)
    add_test(NAME xrtc_recv_tests COMMAND xrtc_recv_tests)
    if(MSVC)
        target_compile_definitions(xrtc_recv_tests PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
        target_compile_options(xrtc_recv_tests PRIVATE /utf-8 /W4 /wd4127)
    endif()
endif()
if(XRTC_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/net_ipv6_tests.cpp")
    enable_testing()
    add_executable(xrtc_net_tests tests/net_ipv6_tests.cpp)
    target_link_libraries(xrtc_net_tests PRIVATE xrtc)
    add_test(NAME xrtc_net_tests COMMAND xrtc_net_tests)
    if(MSVC)
        target_compile_definitions(xrtc_net_tests PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
        target_compile_options(xrtc_net_tests PRIVATE /utf-8 /W4 /wd4127)
    endif()
endif()
if(XRTC_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/defect_fix_tests.cpp")
    enable_testing()
    add_executable(xrtc_defect_tests tests/defect_fix_tests.cpp)
    target_link_libraries(xrtc_defect_tests PRIVATE xrtc)
    add_test(NAME xrtc_defect_tests COMMAND xrtc_defect_tests)
    if(MSVC)
        target_compile_definitions(xrtc_defect_tests PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
        target_compile_options(xrtc_defect_tests PRIVATE /utf-8 /W4 /wd4127)
    endif()
endif()
if(XRTC_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/ice_role_conflict_tests.cpp")
    enable_testing()
    add_executable(xrtc_ice_role_tests tests/ice_role_conflict_tests.cpp)
    target_link_libraries(xrtc_ice_role_tests PRIVATE xrtc)
    add_test(NAME xrtc_ice_role_tests COMMAND xrtc_ice_role_tests)
    if(MSVC)
        target_compile_definitions(xrtc_ice_role_tests PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
        target_compile_options(xrtc_ice_role_tests PRIVATE /utf-8 /W4 /wd4127)
    endif()
endif()
if(XRTC_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/simulcast_rate_tests.cpp")
    enable_testing()
    add_executable(xrtc_simulcast_rate_tests tests/simulcast_rate_tests.cpp)
    target_link_libraries(xrtc_simulcast_rate_tests PRIVATE xrtc)
    add_test(NAME xrtc_simulcast_rate_tests COMMAND xrtc_simulcast_rate_tests)
    if(MSVC)
        target_compile_definitions(xrtc_simulcast_rate_tests PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
        target_compile_options(xrtc_simulcast_rate_tests PRIVATE /utf-8 /W4 /wd4127)
    endif()
endif()
if(XRTC_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/weak_network_tests.cpp")
    enable_testing()
    add_executable(xrtc_weak_network_tests tests/weak_network_tests.cpp)
    target_link_libraries(xrtc_weak_network_tests PRIVATE xrtc)
    add_test(NAME xrtc_weak_network_tests COMMAND xrtc_weak_network_tests)
    if(MSVC)
        target_compile_definitions(xrtc_weak_network_tests PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
        target_compile_options(xrtc_weak_network_tests PRIVATE /utf-8 /W4 /wd4127)
    endif()
endif()
