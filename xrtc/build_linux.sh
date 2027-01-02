#!/usr/bin/env bash
# =============================================================
# xrtc Linux 构建脚本
#   - 默认走 Docker：自动构建镜像（docker/Dockerfile，Ubuntu 24.04 +
#     FFmpeg/SDL2 开发包），在容器内编译 xrtc 库与全部 demo，
#     本机无需安装任何依赖（只要 docker）。
#   - 加 --native 回到本机编译模式（需自行 apt 安装依赖）。
#   - 默认 Release 配置，可指定：./build_linux.sh Debug
#   - Docker 模式构建目录为 build_docker/，本机模式为 build_linux/，
#     两者互不污染。
#   - 3rdpart 依赖缺失时由 CMake 配置阶段自动下载。
#
# 用法：
#   ./build_linux.sh [Release|Debug] [--native]
# =============================================================
set -e

CONFIG="Release"
NATIVE=0
for arg in "$@"; do
    case "$arg" in
        --native) NATIVE=1 ;;
        Release|Debug|RelWithDebInfo|MinSizeRel) CONFIG="$arg" ;;
        *) echo "未知参数: $arg"; echo "用法: $0 [Release|Debug] [--native]"; exit 1 ;;
    esac
done

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
IMAGE="xrtc-linux-build:ubuntu24.04"

echo "=========================================="
echo " xrtc build script"
echo " Config:    ${CONFIG}"
echo " Mode:      $([ ${NATIVE} -eq 1 ] && echo native || echo docker)"
echo "=========================================="

if [ ${NATIVE} -eq 1 ]; then
    # ---------------- 本机编译 ----------------
    BUILD_DIR="${SCRIPT_DIR}/build_linux"

    missing=()
    for cmd in cmake g++ make; do
        command -v "$cmd" >/dev/null 2>&1 || missing+=("$cmd")
    done
    if [ ${#missing[@]} -gt 0 ]; then
        echo "[ERROR] 缺少构建工具: ${missing[*]}"
        echo "请先安装: sudo apt install -y build-essential cmake \\"
        echo "    libavcodec-dev libavformat-dev libavutil-dev libavdevice-dev \\"
        echo "    libswscale-dev libswresample-dev libsdl2-dev"
        exit 1
    fi

    cmake -S "${SCRIPT_DIR}" -B "${BUILD_DIR}" \
        -G "Unix Makefiles" \
        -DCMAKE_BUILD_TYPE="${CONFIG}" \
        -DXRTC_BUILD_TESTS=OFF
    cmake --build "${BUILD_DIR}" -j"$(nproc)"
else
    # ---------------- Docker 编译 ----------------
    BUILD_DIR="${SCRIPT_DIR}/build_docker"

    if ! command -v docker >/dev/null 2>&1; then
        echo "[ERROR] 未找到 docker，请先安装: sudo apt install -y docker.io"
        echo "或改用本机编译: $0 ${CONFIG} --native"
        exit 1
    fi

    # 每次配置前确保镜像与 Dockerfile 同步（层缓存命中时只需几秒）
    docker build -t "${IMAGE}" "${SCRIPT_DIR}/docker"

    docker run --rm \
        -v "${SCRIPT_DIR}:/workspace" \
        -w /workspace \
        "${IMAGE}" \
        bash -c "cmake -S . -B build_docker -G 'Unix Makefiles' \
            -DCMAKE_BUILD_TYPE=${CONFIG} \
            -DXRTC_BUILD_TESTS=OFF \
        && cmake --build build_docker -j\$(nproc)"
fi

echo
echo "=========================================="
echo " Build success (${CONFIG})"
echo " 产物目录: ${BUILD_DIR}/bin"
echo "=========================================="
