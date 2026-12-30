# XRTC

围绕自研 C++ WebRTC 客户端库 **xrtc** 的音视频互通工程集合。

## 目录结构

| 目录 | 说明 | 文档 |
|---|---|---|
| `xrtc_sfu/` | 基于 Node.js + mediasoup 的 SFU 服务端与 Web 端，支持浏览器与 xrtc 互通 | [xrtc_sfu/README.md](xrtc_sfu/README.md) |
| `xrtc_native/` | 自研 C++20 WebRTC 客户端静态库及 demo（Web 直连 / mediasoup SFU 互通） | [xrtc_native/README.md](xrtc_native/README.md) |
| `xrtc_device/` | 纯 C11 实现的轻量级 WebRTC 客户端库及 demo（回环 / Web 直连 / SFU 互通） | [xrtc_device/README.md](xrtc_device/README.md) |

> 其他子工程（如 C++ 客户端库与嵌入式推流 demo）将陆续整理提交。

## 快速开始

请进入对应子目录查看各自的构建与运行说明：

- SFU 服务端与 Web 前端：见 [xrtc_sfu/README.md](xrtc_sfu/README.md)
- C++ 客户端库与 demo：见 [xrtc_native/README.md](xrtc_native/README.md)
- 纯 C 客户端库与 demo：见 [xrtc_device/README.md](xrtc_device/README.md)
