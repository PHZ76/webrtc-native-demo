// xrtc_sfu 信令服务入口（P0：web↔web；P1 起在此接入 cppBridge 的 SDP 方法）。
import express from 'express';
import { WebSocketServer } from 'ws';
import { createWorker } from 'mediasoup';
import http from 'node:http';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

import { config } from './config.js';
import { logger } from './logger.js';
import { RoomManager } from './room.js';
import { handleCommonRequest, SignalingError } from './handler.js';
import { handleCppRequest, cleanupPeerCppState } from './cppHandler.js';
import { verifyToken, ROLE_PUB, ROLE_SUB } from './auth.js';
import {
  runDownlinkAdaptation,
  collectAdaptSnapshots,
} from './downlinkAdapt.js';
import { getProducerDemandSnapshot } from './producerDemand.js';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const WEB_DIR = path.resolve(__dirname, '..', 'web');

// 简单滑动窗口限流：每连接每秒最多 maxRequestsPerSecond 个请求。
class RateLimiter {
  constructor(limitPerSecond) {
    this.limit = limitPerSecond;
    this.timestamps = [];
  }
  allow(nowMs) {
    const cutoff = nowMs - 1000;
    while (this.timestamps.length && this.timestamps[0] <= cutoff) {
      this.timestamps.shift();
    }
    if (this.timestamps.length >= this.limit) {
      return false;
    }
    this.timestamps.push(nowMs);
    return true;
  }
}

async function main() {
  process.on('uncaughtException', (err) => {
    logger.error('[server] uncaughtException:', err);
    process.exit(1);
  });
  process.on('unhandledRejection', (reason) => {
    logger.error('[server] unhandledRejection:', reason);
  });
  const worker = await createWorker({
    logLevel: config.mediasoup.worker.logLevel,
    logTags: config.mediasoup.worker.logTags,
    rtcMinPort: config.mediasoup.worker.rtcMinPort,
    rtcMaxPort: config.mediasoup.worker.rtcMaxPort,
  });
  worker.on('died', (err) => {
    logger.error('[server] mediasoup worker died:', err);
    process.exit(1);
  });

  const manager = new RoomManager(
    worker,
    config.mediasoup.webRtcTransportDefaults,
  );

  // 下行弱网自动升降档：周期性轮询 auto 档 video consumer 并决策改档。
  // 轮询壳不含定时器，单轮失败已在内部 try/catch 兜底；防重入避免慢轮询叠加。
  let adaptTimer = null;
  let adaptRunning = false;
  if (config.downlinkAdapt.enabled) {
    adaptTimer = setInterval(() => {
      if (adaptRunning) {
        return;
      }
      adaptRunning = true;
      runDownlinkAdaptation(manager, config.downlinkAdapt)
        .catch((err) => {
          logger.error('[downlink-adapt] poll failed:', err.message);
        })
        .finally(() => {
          adaptRunning = false;
        });
    }, config.downlinkAdapt.intervalMs);
    adaptTimer.unref?.();
  }

  const app = express();
  const httpServer = http.createServer(app);

  app.use(express.static(WEB_DIR));
  app.get('/health', (_req, res) => {
    res.json({
      ok: true,
      workerPid: worker.pid,
      resources: manager.allResourceCounts(),
    });
  });
  // 验收辅助：查看各房间资源计数，验证断开后的 transport/producer 释放。
  app.get('/debug/resources', (_req, res) => {
    res.json({ rooms: manager.allResourceCounts() });
  });
  // 调试/验收：dump consumer/producer 的 score 与 paused 状态（P2/P4 收流质量用）。
  app.get('/debug/score', async (_req, res) => {
    const out = [];
    for (const room of manager.rooms.values()) {
      for (const peer of room.peers.values()) {
        for (const [id, c] of peer.consumers) {
          out.push({
            peer: peer.name, kind: 'consumer', id, paused: c.paused,
            score: c.score, producerPaused: c.producerPaused,
            currentLayers: c.currentLayers, preferredLayers: c.preferredLayers,
          });
        }
        for (const [id, p] of peer.producers) {
          out.push({
            peer: peer.name, kind: 'producer', id, paused: p.paused, score: p.score,
            demand: getProducerDemandSnapshot(p),
          });
        }
      }
    }
    res.json(out);
  });

  // 调试/验收：downlink adaptation 各 consumer 的当前层/样本/冷却/BWE 状态。
  app.get('/debug/adapt', (_req, res) => {
    res.json({ enabled: config.downlinkAdapt.enabled, consumers: collectAdaptSnapshots(manager) });
  });

  const wss = new WebSocketServer({
    server: httpServer,
    path: '/ws',
    maxPayload: config.signaling.maxPayloadBytes,
  });

  function safeSend(ws, obj) {
    if (ws.readyState !== 1) {
      return;
    }
    try {
      ws.send(JSON.stringify(obj));
    } catch (err) {
      logger.warn(`[ws] reply send failed peer=${ws.__peerId ?? 'unjoined'}: ${err.message}`);
    }
  }

  // WS 应用层心跳：客户端假死（合盖睡眠、断网无 TCP RST、标签页 bfcache
  // 冻结等）不会发 close 帧，服务端无保活时房间里残留幽灵成员（用户列表
  // 不更新：listPeers 一直返回已死 peer，demo 也收不到 producerClosed）。
  // 浏览器与 cpp-httplib 客户端都会自动回复 pong；连续 WS_MAX_MISSED_PINGS
  // 个周期未响应才 terminate 强杀，触发 close 清理（removePeer，级联关闭
  // transport 时由 registerProducer 的 transportclose 钩子广播 producerClosed）。
  // 用计数器而非单次布尔量，容忍媒体负载下客户端偶尔不调度读线程，避免误杀健康连接。
  // 默认 10s 周期 + 容忍 2 次 → 幽灵成员约 20~30s 内回收。
  const WS_PING_INTERVAL_MS = Number(process.env.MS_PING_INTERVAL_MS || 10000);
  const WS_MAX_MISSED_PINGS = Number(process.env.MS_MAX_MISSED_PINGS || 2);
  const keepAliveTimer = setInterval(() => {
    for (const ws of wss.clients) {
      if (ws.missedPings >= WS_MAX_MISSED_PINGS) {
        logger.info(
          `[ws] keepalive timeout (${ws.missedPings} pings unacked), terminating peer=${ws.__peerId ?? 'unjoined'}`,
        );
        ws.terminate();
        continue;
      }
      ws.missedPings += 1;
      try {
        ws.ping();
      } catch {
        // 发送失败留待下一周期 terminate。
      }
    }
  }, WS_PING_INTERVAL_MS);
  wss.on('close', () => clearInterval(keepAliveTimer));

  wss.on('connection', (ws) => {
    ws.missedPings = 0;
    ws.__peerId = null;
    ws.on('pong', () => {
      ws.missedPings = 0;
    });
    ws.on('error', (err) => {
      logger.info('[ws] socket error:', err && err.message);
    });
    // 连接级状态：未 join 前只能调用 join。
    // auth 为 join 验签后的 {role, name, room}；鉴权关闭时恒为 null。
    const ctx = {
      peerId: null,
      roomId: null,
      joining: false,
      limiter: new RateLimiter(config.signaling.maxRequestsPerSecond),
      seenIds: new Set(),
      auth: null,
    };

    ws.on('message', async (raw) => {
      if (raw.length > config.signaling.maxPayloadBytes) {
        safeSend(ws, { id: null, ok: false, error: 'payload too large' });
        return;
      }
      let req;
      try {
        req = JSON.parse(raw.toString());
      } catch {
        safeSend(ws, { id: null, ok: false, error: 'bad json' });
        return;
      }
      if (!req || typeof req.method !== 'string' || !('id' in req)) {
        safeSend(ws, { id: req?.id ?? null, ok: false, error: 'bad envelope' });
        return;
      }
      // D3：请求 id 必须唯一（连接生命周期内），重复直接拒绝。
      if (ctx.seenIds.has(req.id)) {
        safeSend(ws, { id: req.id, ok: false, error: 'duplicate request id' });
        return;
      }
      ctx.seenIds.add(req.id);
      if (ctx.seenIds.size > 4096) {
        // 防止长连接集合无限增长：丢弃最早一半。
        ctx.seenIds = new Set([...ctx.seenIds].slice(-2048));
      }
      if (!ctx.limiter.allow(Date.now())) {
        safeSend(ws, { id: req.id, ok: false, error: 'rate limited' });
        return;
      }

      try {
        const data = await dispatch(req, ctx, ws, manager);
        safeSend(ws, { id: req.id, ok: true, data });
      } catch (err) {
        const message = err instanceof SignalingError ? err.message : `internal: ${err.message}`;
        logger.error(`[server] ${req.method} failed:`, err.message);
        safeSend(ws, { id: req.id, ok: false, error: message });
      }
    });

    ws.on('close', async (code, reasonBuf) => {
      const reason = reasonBuf ? reasonBuf.toString() : '';
      logger.info(`[ws] close code=${code} reason=${reason || '-'} peer=${ctx.peerId} room=${ctx.roomId}`);
      if (!ctx.peerId || !ctx.roomId) {
        return;
      }
      const room = manager.rooms.get(ctx.roomId);
      if (!room) {
        return;
      }
      const peer = room.getPeer(ctx.peerId);
      // 清理挂起的订阅会话与定时器，避免 30s 强引用及到期回调打到已销毁 Peer。
      cleanupPeerCppState(peer);
      // producerClosed 广播不在此处显式发：removePeer 级联关闭 transport 时，
      // registerProducer 的 transportclose 钩子已统一广播（覆盖 DTLS 先死的竞态）。
      await room.removePeer(ctx.peerId);
      // 房间空了就关 Router 并摘除，避免空房间长期占用。
      await manager.closeRoomIfEmpty(ctx.roomId, room);
    });
  });

  // ---- Token 鉴权（auth.js）----
  // 启用条件：配了 SFU_TOKEN_SECRET，或显式 SFU_AUTH_REQUIRED=1（后者即使
  // 没配密钥也拒绝匿名 join，防生产忘配密钥裸奔）。
  const authEnabled = config.auth.tokenSecret.length > 0 || config.auth.required;

  // 推流类/订阅类方法分组（role 门判定用）：pub 角色禁订阅类，
  // sub 角色禁推流类，pubsub 全放行；未列出的方法（listPeers 等）不限。
  const PUBLISH_METHODS = new Set([
    'publish', 'closeProducer', 'resetPublish',
    'publishData', 'closeDataProducer',
  ]);
  const CONSUME_METHODS = new Set([
    'subscribe', 'subscribeAnswer', 'setStreamType', 'closeConsumer', 'resetReceive',
    'subscribeData', 'closeDataConsumer',
  ]);
  function assertRole(method, role) {
    if (role === ROLE_PUB && CONSUME_METHODS.has(method)) {
      throw new SignalingError('role pub may not consume', 403);
    }
    if (role === ROLE_SUB && PUBLISH_METHODS.has(method)) {
      throw new SignalingError('role sub may not publish', 403);
    }
  }

  // join 在连接级处理；其余进入统一 SDP 协商或公共控制方法。
  async function dispatch(req, ctx, ws, mgr) {
    const { method, data } = req;

    if (method === 'join') {
      if (!data || typeof data.roomId !== 'string' || typeof data.displayName !== 'string') {
        throw new SignalingError('join requires roomId and displayName');
      }
      if (ctx.peerId || ctx.joining) {
        throw new SignalingError('already joined');
      }
      ctx.joining = true;
      try {
        let peerName = data.displayName.slice(0, 64);
        let auth = null;
        if (authEnabled) {
          // 验签（签名 + 过期）→ 房间绑定（"*" 为通配调试 token）→ 入房
          // 身份默认改用 token 内 name（调试 token 除外，见其分支注释）。
          const result = verifyToken(data.token ?? '', config.auth.tokenSecret);
          if (!result.ok) {
            logger.info(`[auth] join rejected: ${result.reason}`);
            throw new SignalingError('unauthorized', 401);
          }
          const claims = result.claims;
          if (claims.room !== '*' && claims.room !== data.roomId) {
            throw new SignalingError('token not valid for this room', 403);
          }
          // 调试 token（claims.debug）的 name 只是占位（'xrtc'），显示名
          // 用客户端自报；真实签名 token 仍以 claims.name 为准。
          peerName = (claims.debug ? data.displayName : claims.name).slice(0, 64);
          auth = { role: claims.role, name: claims.name, room: claims.room };
        }
        const room = await mgr.getOrCreateRoom(data.roomId);
        // 若在 await 建房期间连接已关闭，切勿把已死连接加入房间形成幽灵成员。
        if (ws.readyState !== 1 || room.closed) {
          await mgr.closeRoomIfEmpty(data.roomId, room);
          throw new SignalingError('connection closed during join', 410);
        }
        const peer = room.addPeer({
          name: peerName,
          ws,
        });
        ctx.auth = auth;
        ctx.peerId = peer.id;
        ctx.roomId = room.id;
        ws.__peerId = peer.id;  // 供 keepalive 终止日志定位具体成员
        logger.info(`[join] peer=${peer.id} name=${peerName} room=${room.id} role=${ctx.auth?.role ?? 'pubsub'}`);
        return {
          peerId: peer.id,
          roomId: room.id,
          // 回显服务端认定的身份（鉴权开启时 = token claims），便于客户端自检。
          name: peerName,
          role: ctx.auth?.role ?? 'pubsub',
          producers: room.listRemoteProducers(peer.id),
          dataProducers: room.listRemoteDataProducers(peer.id),
        };
      } finally {
        ctx.joining = false;
      }
    }

    if (!ctx.peerId) {
      throw new SignalingError('not joined', 403);
    }
    if (ctx.auth) {
      assertRole(method, ctx.auth.role);
    }
    const room = mgr.rooms.get(ctx.roomId);
    const peer = room?.getPeer(ctx.peerId);
    if (!room || !peer) {
      throw new SignalingError('session gone', 410);
    }
    // SDP 媒体协商与公共控制方法共用一套协议。
    const sdpResult = await handleCppRequest({ manager: mgr, room, peer, method, data });
    if (sdpResult !== undefined) {
      return sdpResult;
    }
    return handleCommonRequest({ room, peer, method, data });
  }

  httpServer.listen(config.http.port, config.http.host, () => {
    logger.info(
      `[server] listening on http://${config.http.host}:${config.http.port} (web: ${WEB_DIR})`,
    );
    logger.info(
      `[auth] token auth ${authEnabled
        ? config.auth.tokenSecret.length > 0
          ? 'ENABLED (SFU_TOKEN_SECRET)'
          : 'REQUIRED but secret missing, all joins will be rejected'
        : 'disabled (set SFU_TOKEN_SECRET to enable)'}`,
    );
    logger.info(`[server] log file: ${logger.file ?? '(disabled)'}`);
  });

  let shuttingDown = false;
  const shutdown = () => {
    if (shuttingDown) {
      return;
    }
    shuttingDown = true;
    logger.info('[server] shutting down');
    if (adaptTimer) {
      clearInterval(adaptTimer);
    }
    const forceExit = setTimeout(() => {
      logger.error('[server] shutdown timed out, forcing exit');
      process.exit(1);
    }, 8000);
    forceExit.unref();
    (() => {
      // 必须主动断开所有 WS 连接：httpServer.close() 的回调要等全部连接
      // 释放才触发，浏览器/CPP 客户端不断开时进程会一直挂住退不出。
      for (const ws of wss.clients) {
        ws.terminate();
      }
      // mediasoup Worker.close() 是同步 void，不能 .finally()。
      httpServer.close(() => {
        worker.close();
        clearTimeout(forceExit);
        process.exit(0);
      });
    })();
  };
  process.on('SIGINT', shutdown);
  process.on('SIGTERM', shutdown);
}

main().catch((err) => {
  logger.error('[server] startup failed:', err);
  process.exit(1);
});
