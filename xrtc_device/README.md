# xrtc_device

纯 C11 实现的轻量级 WebRTC 客户端库（`xrtc_c`）及示例程序，面向嵌入式设备与跨平台场景。

## 功能特性

- **协议栈**：ICE（UDP / STUN / 角色冲突）、DTLS-SRTP（mbedTLS 4.x PSA）、RTP/RTCP、NACK/RTX 重传、TWCC + GCC 拥塞控制与带宽探测、Unified Plan SDP、DataChannel（usrsctp）。
- **媒体格式**：H.264 视频、Opus 音频。
- **示例程序**：
  - `demo/demo_web/`：内置 WebSocket/HTTP 信令服务 + 浏览器直连互通
  - `demo/demo_mediasoup/`：对接 `xrtc_sfu`（mediasoup SFU）的推流/订阅客户端

## 依赖

- CMake ≥ 3.21、C11 编译器（MSVC / GCC / Clang）
- 第三方依赖在 CMake 配置阶段缺失时会自动从 GitHub 下载到 `3rdpart/`（也支持通过 `-DXRTC_3RDPARTY_DIR=<路径>` 复用已有目录）：
  - `mbedtls` 4.1.0（需 ≥ 4.1.0）
  - `libsrtp` v2.6.0
  - `usrsctp` 0.9.5.0
  - `FFmpeg` 6.1.1（仅构建 demo 需要；Windows 下默认自动下载预编译包，Linux 下使用系统 `libavcodec-dev` 等开发包）
- `cJSON` 已内置于 `demo/demo_mediasoup/cjson/`。

## 构建

```bash
cmake -S xrtc_device -B xrtc_device/build
cmake --build xrtc_device/build --config Release
```

常用 CMake 选项：
- `-DXRTC_BUILD_DEMO=OFF`：仅编译 `xrtc_c` 静态库，不编译 demo
- `-DXRTC_DOWNLOAD_DEPS=OFF`：禁用自动下载（需自行准备 `3rdpart/`）
- `-DXRTC_3RDPARTY_DIR=<路径>`：指定第三方源码目录
- `-DFFMPEG_ROOT=<路径>`：指定自定义 FFmpeg 路径
- `-DXRTC_GH_PROXIES=""`：禁用 GitHub 代理镜像回退
- `-DXRTC_MEM_TRACK=ON`：开启内存统计（Linux GNU ld `--wrap`）
