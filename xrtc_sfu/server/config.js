// xrtc_sfu 服务端配置。
// 跨机联调时把 announcedAddress 改成对端可路由到的本机 IPv4；本机互通可用 127.0.0.1。
import os from 'node:os';
import { DEBUG_SECRET } from './auth.js';

function detectAnnouncedIp() {
  const nets = os.networkInterfaces();
  for (const name of Object.keys(nets)) {
    for (const net of nets[name] ?? []) {
      if (net.family === 'IPv4' && !net.internal) {
        return net.address;
      }
    }
  }
  return '127.0.0.1';
}

// 允许经环境变量覆盖，便于跨机/CI 不改文件。
const announcedAddress =
  process.env.MS_ANNOUNCED_IP || detectAnnouncedIp();

// D4：Router 只放 Opus + H264(constrained-baseline 42e01f, pm=1)，不放 VP8。
// 主 codec 的 preferredPayloadType 显式固定为 xrtc 协商 PT（Opus=111、H264=125），
// 让 mediasoup 实际发包 PT 与发给 xrtc 的 SDP 天然一致；RTX 由 mediasoup 自动派生
// （其 PT 与 apt 经 consumer.rtpParameters 透传，xrtc 从 SDP 动态学习，不硬编码）。
const mediaCodecs = [
  {
    kind: 'audio',
    mimeType: 'audio/opus',
    clockRate: 48000,
    channels: 2,
    preferredPayloadType: 111,
    rtcpFeedback: [{ type: 'transport-cc' }],
    parameters: { useinbandfec: 1 },
  },
  {
    kind: 'video',
    mimeType: 'video/H264',
    clockRate: 90000,
    preferredPayloadType: 125,
    parameters: {
      'packetization-mode': 1,
      'profile-level-id': '42e01f',
      'level-asymmetry-allowed': 1,
    },
    rtcpFeedback: [
      { type: 'nack' },
      { type: 'nack', parameter: 'pli' },
      { type: 'transport-cc' },
    ],
  },
];

export const config = {
  http: {
    host: process.env.MS_HTTP_HOST || '0.0.0.0',
    port: Number(process.env.MS_HTTP_PORT || 28000),
  },
  // 信令 Token 鉴权（auth.js，HS256）。默认启用调试密钥 DEBUG_SECRET：
  // 各 demo 客户端硬编码的通用调试 token "xrtc" 可直接通过，调试期
  // 开箱即通。生产部署必须用环境变量 SFU_TOKEN_SECRET 换成私有密钥
  // （此后 "xrtc" 与旧 token 全部失效，用 sign_token.js 重签，见
  // README「跨机部署」）。SFU_TOKEN_SECRET=off 显式关闭鉴权；
  // SFU_AUTH_REQUIRED=1 在密钥为空时也拒绝匿名 join。
  auth: {
    tokenSecret:
      process.env.SFU_TOKEN_SECRET === 'off'
        ? ''
        : process.env.SFU_TOKEN_SECRET || DEBUG_SECRET,
    required: process.env.SFU_AUTH_REQUIRED === '1',
  },
  // 信令健壮性：单连接请求体与速率护栏（D3：超大 JSON 拒绝）。
  // demandIdleDelayMs：按需推流（方案 2）最后一个订阅者离开后的停推防抖延迟（ms）。
  signaling: {
    maxPayloadBytes: 64 * 1024,
    maxRequestsPerSecond: 30,
    demandIdleDelayMs: Number(process.env.MS_DEMAND_IDLE_MS ?? 5000),
  },
  // 下行弱网自动升降档（downlinkAdapt.js）：周期性轮询 auto 档 video consumer，
  // 混合策略（丢包快降 + BWE 预降，双信号许可升档）调 setPreferredLayers。
  // MS_DOWNLINK_ADAPT=0 关闭。
  downlinkAdapt: {
    enabled: process.env.MS_DOWNLINK_ADAPT !== '0',
    intervalMs: Number(process.env.MS_DOWNLINK_INTERVAL_MS || 2000),
    downgradeLoss: 0.05,   // 快降触发丢包率
    upgradeLoss: 0.01,     // 升档许可丢包率（与降级阈值分离构成迟滞带）
    downgradeWindows: 2,   // 快降确认窗口数（≈4s）
    upgradeWindows: 4,     // 升档确认窗口数（≈8s）
    cooldownMs: 10_000,    // 降档后冷却，防乒乓
    bweRatio: Number(process.env.MS_DOWNLINK_BWE_RATIO || 0.8), // BWE 门安全系数
    // BWE 僵死逃逸：GoogCC 在丢包事件后可能把 availableOutgoingBitrate 冻结在
    // 低位数分钟，连续 N 窗口 |Δbwe| ≤ eps 即判僵死，升/预降的 BWE 门同时失效，
    // 改信丢包信号（快降分支不受影响）。
    bweStaleWindows: Number(process.env.MS_DOWNLINK_BWE_STALE_WINDOWS || 15),
    bweStaleEpsKbps: Number(process.env.MS_DOWNLINK_BWE_STALE_EPS_KBPS || 50),
  },
  mediasoup: {
    worker: {
      logLevel: process.env.MS_LOG_LEVEL || 'warn',
      logTags: (process.env.MS_LOG_TAGS || '').split(',').filter(Boolean),
      rtcMinPort: Number(process.env.MS_RTC_MIN_PORT || 40000),
      rtcMaxPort: Number(process.env.MS_RTC_MAX_PORT || 40999),
    },    // RoomManager 直接消费：mediaCodecs 建 Router，options 建 WebRtcTransport。
    webRtcTransportDefaults: {
      mediaCodecs,
      options: {
        listenInfos: [
          {
            protocol: 'udp',
            ip: '0.0.0.0',
            announcedAddress,
          },
        ],
        enableUdp: true,
        enableTcp: false,
        preferUdp: true,
        // 下行 BWE：开启后 transport.getStats() 才有 availableOutgoingBitrate，
        // 供下行自适应的 BWE 预降/升档门使用；客户端需协商 transport-cc
        // （xrtc 默认开启，XRTC_DISABLE_TWCC=1 时该字段缺失，自动退回纯丢包）。
        // 初始值给足 720p 舒适线（L2=1800kbps），避免建流初期 GCC 未收敛时
        // 被 BWE 预降误降档；GCC 会按真实链路快速收敛。
        enableBwe: true,
        initialAvailableOutgoingBitrate: 3_000_000,
        // DataChannel 转发（DC_FORWARD §5.1）：SCTP 必须在建 transport 时开启，
        // 事后无法打开；流数与 xrtc INIT（OS=300, MIS=300）对齐。
        enableSctp: true,
        numSctpStreams: { OS: 300, MIS: 300 },
        maxSctpMessageSize: 262144,
      },
    },
  },
};

export { announcedAddress, mediaCodecs };
