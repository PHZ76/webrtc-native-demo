# xrtc_native

自研 C++20 WebRTC 客户端静态库（`xrtc`）及配套示例程序。

## 目录结构

- `xrtc/`：核心静态库（ICE / DTLS-SRTP / RTP & RTCP / NACK & RTX / TWCC + GCC 拥塞控制 / Unified Plan SDP / DataChannel）与自测（`xrtc/tests/`），公开接口见 `xrtc/rtc/xrtc_api.h`
- `demo/demo_web/`：摄像头采集（FFmpeg）+ WebSocket 信令 + 浏览器直连互通
- `demo/demo_mediasoup/`：对接 `xrtc_sfu`（mediasoup SFU）的 C++ 客户端，支持推流/订阅、Simulcast、屏幕共享、DataChannel 与可选 ImGui 界面
- `docker/`：Linux 构建镜像定义（Ubuntu 24.04）
- `docs/`：架构与专题设计文档

## 构建与测试

要求 CMake ≥ 3.21、C++20 编译器（Windows VS2022 或 Linux GCC/Clang）。配置阶段会自动从 GitHub 下载所需第三方依赖（mbedTLS ≥ 4.1.0、libsrtp 2.6.0、usrsctp 0.9.5.0、cpp-httplib 等）。

### Windows

```powershell
cmake -S xrtc_native -B xrtc_native/build
cmake --build xrtc_native/build --config Release
ctest --test-dir xrtc_native/build -C Release
```

### Linux

```bash
cd xrtc_native
./build_linux.sh            # 默认 Docker 构建，产物在 build_docker/
./build_linux.sh --native   # 本机编译（需系统安装 FFmpeg/SDL2 开发包）
```

常用 CMake 选项：
- `-DXRTC_BUILD_DEMO=OFF`：不编译 demo
- `-DXRTC_BUILD_TESTS=OFF`：不编译自测
- `-DXRTC_DOWNLOAD_DEPS=OFF`：关闭配置期自动下载依赖
- `-DXRTC_MEM_TRACK=ON`：开启进程级内存统计
