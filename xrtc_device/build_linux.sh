#!/usr/bin/env bash
# =============================================================
# xrtc_device（xrtc 纯 C 版）Linux 构建脚本
#   - 默认走 Docker：复用 xrtc_native/docker 的镜像（Ubuntu 24.04），
#     容器内编译 xrtc_device 库与 demo，本机只需 docker。
#   - 加 --native 回到本机编译模式（需 build-essential + cmake）。
#   - 加 --mem-track 打开 XRTC_MEM_TRACK（GNU ld --wrap 拦截
#     malloc 系列的内存统计，demo 每 10s 打印口径即生效）。
#   - 默认 Release 配置，可指定：./build_linux.sh Debug
#   - Docker 模式构建目录为 build_docker/，本机模式为 build_linux/，
#     两者互不污染。
#   - 依赖 xrtc_native/3rdpart 源码已下载：先跑一次 xrtc_native 的构建
#     脚本（其 CMake 配置阶段会自动下载），本脚本只做检查。
#
# 用法：
#   ./build_linux.sh [Release|Debug] [--native] [--mem-track]
# =============================================================
set -e

CONFIG="Release"
NATIVE=0
MEM_TRACK=0
for arg in "$@"; do
    case "$arg" in
        --native) NATIVE=1 ;;
        --mem-track) MEM_TRACK=1 ;;
        Release|Debug|RelWithDebInfo|MinSizeRel) CONFIG="$arg" ;;
        *) echo "未知参数: $arg"; echo "用法: $0 [Release|Debug] [--native] [--mem-track]"; exit 1 ;;
    esac
done

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
IMAGE="xrtc-linux-build:ubuntu24.04"

echo "=========================================="
echo " xrtc_device build script"
echo " Config:    ${CONFIG}"
echo " Mode:      $([ ${NATIVE} -eq 1 ] && echo native || echo docker)"
echo " MemTrack:  $([ ${MEM_TRACK} -eq 1 ] && echo ON || echo OFF)"
echo "=========================================="

# 第三方源码检查：xrtc_device 直接 add_subdirectory xrtc_native/3rdpart，
# 源码缺失时 CMake 配置阶段会 FATAL，这里提前给出可操作的指引。
if [ ! -d "${REPO_ROOT}/xrtc_native/3rdpart/mbedtls" ]; then
    echo "[ERROR] 未找到 xrtc_native/3rdpart/mbedtls 源码。"
    echo "请先运行 xrtc_native/build_linux.sh（其 CMake 配置阶段会自动"
    echo "下载 3rdpart 依赖），再运行本脚本。"
    exit 1
fi

if [ ${NATIVE} -eq 1 ]; then
    # ---------------- 本机编译 ----------------
    BUILD_DIR="${SCRIPT_DIR}/build_linux"

    missing=()
    for cmd in cmake gcc make; do
        command -v "$cmd" >/dev/null 2>&1 || missing+=("$cmd")
    done
    if [ ${#missing[@]} -gt 0 ]; then
        echo "[ERROR] 缺少构建工具: ${missing[*]}"
        echo "请先安装: sudo apt install -y build-essential cmake"
        echo "（若 3rdpart/mbedtls 为无预生成文件的 git 快照，还需 perl/python3）"
        exit 1
    fi

    cmake -S "${SCRIPT_DIR}" -B "${BUILD_DIR}" \
        -G "Unix Makefiles" \
        -DCMAKE_BUILD_TYPE="${CONFIG}" \
        -DXRTC_BUILD_TESTS=OFF \
        -DXRTC_MEM_TRACK=$([ ${MEM_TRACK} -eq 1 ] && echo ON || echo OFF)
    cmake --build "${BUILD_DIR}" -j"$(nproc)"
else
    # ---------------- Docker 编译 ----------------
    BUILD_DIR="${SCRIPT_DIR}/build_docker"

    if ! command -v docker >/dev/null 2>&1; then
        echo "[ERROR] 未找到 docker，请先安装: sudo apt install -y docker.io"
        echo "或改用本机编译: $0 ${CONFIG} --native"
        exit 1
    fi

    # 镜像与 xrtc_native/docker 同步（层缓存命中时只需几秒）；
    # xrtc_device 不需要镜像里的 FFmpeg/SDL2，但复用可少维护一份。
    docker build -t "${IMAGE}" "${REPO_ROOT}/xrtc_native/docker"

    # 挂载仓库根目录：容器内 xrtc_device 经 ../xrtc_native/3rdpart 引用源码。
    docker run --rm \
        -v "${REPO_ROOT}:/workspace" \
        -w /workspace/xrtc_device \
        "${IMAGE}" \
        bash -c "cmake -S . -B build_docker -G 'Unix Makefiles' \
            -DCMAKE_BUILD_TYPE=${CONFIG} \
            -DXRTC_BUILD_TESTS=OFF \
            -DXRTC_MEM_TRACK=$([ ${MEM_TRACK} -eq 1 ] && echo ON || echo OFF) \
        && cmake --build build_docker -j\$(nproc)"
fi

echo
echo "=========================================="
echo " Build success (${CONFIG})"
echo " 产物目录: ${BUILD_DIR}/bin"
echo "=========================================="
