# xrtc_sfu

基于 Node.js 和 mediasoup 的音视频 SFU 示例，支持浏览器与自研 C++ 客户端 xrtc 互通。

功能：H.264/Opus 音视频、多人房间、Simulcast、下行弱网自适应升降档、按需推流、DataChannel 转发和 Token 鉴权。

## 快速启动

要求 Node.js 22 或更高版本，支持 Windows 和 Linux。前端已随仓库提供，无需单独打包。

```bash
cd xrtc_sfu/server
npm ci --omit=dev
npm start
```

浏览器打开 <http://127.0.0.1:28000>，健康检查地址为 <http://127.0.0.1:28000/health>。

首次安装时 mediasoup 会下载 worker；没有预编译包时需要 Python 3 和 C/C++ 编译工具。

## 跨机部署

放行以下端口，并将 `MS_ANNOUNCED_IP` 设置为客户端可访问的服务器 IP：

- `28000/TCP`：网页、HTTP API 和 WebSocket 信令
- `40000-40999/UDP`：WebRTC 媒体

```bash
MS_ANNOUNCED_IP=<服务器IP> npm start
```

公网环境还应设置私有鉴权密钥：

```bash
SFU_TOKEN_SECRET=<私有密钥> MS_ANNOUNCED_IP=<服务器IP> npm start
node sign_token.js --secret <私有密钥> --room test --name viewer --role pubsub --hours 2
```

默认 token `xrtc` 仅用于本地调试。公网网页使用摄像头或麦克风时需要 HTTPS，`/debug/*` 接口应通过防火墙或反向代理限制访问。

### 常用环境变量

| 变量 | 默认值 | 说明 |
|---|---|---|
| `MS_HTTP_HOST` | `0.0.0.0` | HTTP / WebSocket 监听地址 |
| `MS_HTTP_PORT` | `28000` | HTTP / WebSocket 监听端口 |
| `MS_ANNOUNCED_IP` | 自动探测本机非回环 IPv4 | 客户端可访问的公网或局域网 IP |
| `MS_RTC_MIN_PORT` / `MS_RTC_MAX_PORT` | `40000` / `40999` | WebRTC UDP 媒体端口范围 |
| `SFU_TOKEN_SECRET` | 内置调试密钥 | HS256 鉴权密钥；设为 `off` 关闭鉴权 |
| `SFU_AUTH_REQUIRED` | `0` | 设为 `1` 时密钥为空也拒绝匿名入房 |
| `MS_DOWNLINK_ADAPT` | `1` | 设为 `0` 关闭下行弱网自动升降档 |
| `MS_DEMAND_IDLE_MS` | `5000` | 按需推流无订阅者后的停推防抖延迟（ms） |

## 开发与测试

```bash
cd xrtc_sfu/server
npm ci
npm test
```

修改 `web/src/` 后重新生成并提交前端 bundle：

```bash
npm run build:web
```

协议与消息格式详见 [信令接口文档](docs/SIGNALING.md)。
