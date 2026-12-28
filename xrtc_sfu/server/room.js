// 房间与 Peer 的资源索引、事件广播与关闭清理。
//
// 资源归属（mediasoup 语义）：
//   Router(1) ── Peer(N) ── WebRtcTransport(N) ── Producer / Consumer
// 关闭 transport 会级联关闭其上的 producer/consumer 并触发 transportclose。
// WS 断开时必须把该 Peer 的全部 transport 关掉，避免 RTC 端口与句柄泄漏。

import { logger } from './logger.js';
import { config } from './config.js';
import {
  initProducerDemand,
  cleanupProducerDemand,
} from './producerDemand.js';

let peerSeq = 0;

// producer 的空间层数：simulcast=encodings 数，svc=scalabilityMode 的 L 值，
// 单流=1。客户端选档 UI 据此只提供实际存在的档位。
// downlinkAdapt.js 的升档上限 caps.maxSpatial 也以此为准（导出版本）。
export function producerLayers(producer) {
  try {
    if (producer.type === 'simulcast') {
      return producer.rtpParameters.encodings?.length || 1;
    }
    if (producer.type === 'svc') {
      const m = /L(\d+)T\d+/.exec(
        producer.rtpParameters.encodings?.[0]?.scalabilityMode ?? '',
      );
      return m ? parseInt(m[1], 10) : 1;
    }
  } catch {
    // 参数缺失时按单流处理
  }
  return 1;
}

// 每档的分辨率标签：按 encoding.maxBitrate 分档（250k→180p、900k→360p、
// 2.5M→720p，与本项目 simulcast 三档约定一致）；无 encoding 信息时按
// 180p（fake 画布为 320x180）。单流 720p 摄像头因此不再被误标为 180p。
function bitrateLabel(maxBitrate) {
  if (!maxBitrate) {
    return '180p';
  }
  if (maxBitrate <= 300_000) {
    return '180p';
  }
  if (maxBitrate <= 1_200_000) {
    return '360p';
  }
  return '720p';
}

function producerLayerLabels(producer) {
  // 发布方显式上报的档位标签优先（C++ 客户端随 publish 携带）。
  const explicit = producer.appData?.videoLayers;
  if (Array.isArray(explicit) && explicit.length > 0) {
    return explicit.slice(0, producerLayers(producer));
  }
  const encodings = producer.rtpParameters?.encodings;
  if (Array.isArray(encodings) && encodings.length > 0) {
    const label = bitrateLabel(encodings[0].maxBitrate);
    return Array.from({ length: producerLayers(producer) }, () => label);
  }
  return ['180p'];
}

export class Peer {
  constructor({ id, name, ws }) {
    this.id = id;
    this.name = name;
    this.ws = ws;
    /** @type {Map<string, import('mediasoup/types/index').types.WebRtcTransport>} */
    this.transports = new Map();
    /** @type {Map<string, import('mediasoup/types/index').types.Producer>} */
    this.producers = new Map();
    /** @type {Map<string, import('mediasoup/types/index').types.Consumer>} */
    this.consumers = new Map();
    /** @type {Map<string, import('mediasoup/types/index').types.DataProducer>} */
    this.dataProducers = new Map();
    /** @type {Map<string, import('mediasoup/types/index').types.DataConsumer>} */
    this.dataConsumers = new Map();
    this.closed = false;
  }

  // 连接是否仍可写（关闭流程中避免对已断 socket 发送）。
  get alive() {
    return !this.closed && this.ws != null && this.ws.readyState === 1;
  }

  send(msg) {
    if (!this.alive) {
      return;
    }
    try {
      this.ws.send(JSON.stringify(msg));
    } catch (err) {
      // 单连接发送异常（如正在关闭瞬间）不能中断 room.broadcast 循环。
      logger.warn(`[ws] send failed peer=${this.id}: ${err.message}`);
    }
  }

  // 关闭该 Peer 的全部 mediasoup 资源。transport 关闭会级联回收 producer/consumer。
  async close() {
    if (this.closed) {
      return;
    }
    this.closed = true;

    const transportIds = [...this.transports.keys()];
    await Promise.all(
      transportIds.map(async (tid) => {
        const t = this.transports.get(tid);
        try {
          await t.close();
        } catch {
          // 重复关闭/已失效 transport 不阻断整体清理。
        }
      }),
    );
    this.transports.clear();
    this.producers.clear();
    this.consumers.clear();
    this.dataProducers.clear();
    this.dataConsumers.clear();
  }
}

export class Room {
  constructor({ id, router }) {
    this.id = id;
    this.router = router;
    /** @type {Map<string, Peer>} */
    this.peers = new Map();
    this.closed = false;

    // Router 级事件：worker 异常导致 Router 关闭时，通知全部 Peer 并清理。
    this.router.on('workerclose', () => this.handleRouterClosed());
  }

  handleRouterClosed() {
    if (this.closed) {
      return;
    }
    this.closed = true;
    for (const peer of this.peers.values()) {
      // 必须先发通知再置 closed=true，否则 peer.send() 的 alive 检查会跳过发送。
      peer.send({ event: 'routerClosed', data: { roomId: this.id } });
      peer.closed = true;
      for (const producer of peer.producers.values()) {
        cleanupProducerDemand(producer);
      }
      for (const dp of peer.dataProducers.values()) {
        if (dp.appData?.pendingTimer) {
          clearTimeout(dp.appData.pendingTimer);
          dp.appData.pendingTimer = null;
        }
      }
    }
    this.peers.clear();
  }

  hasPeer(peerId) {
    return this.peers.has(peerId);
  }

  addPeer({ name, ws }) {
    // 未显式给 id 时生成房间内唯一 id。
    let peerId = `peer-${++peerSeq}`;
    while (this.peers.has(peerId)) {
      peerId = `peer-${++peerSeq}`;
    }
    const peer = new Peer({ id: peerId, name, ws });
    this.peers.set(peerId, peer);
    return peer;
  }

  getPeer(peerId) {
    return this.peers.get(peerId);
  }

  // 移除 Peer：关闭资源后从房间摘除。producerClosed 广播由 registerProducer
  // 的 transportclose 钩子在 peer.close() 级联关闭 transport 时统一发出。
  async removePeer(peerId) {
    const peer = this.peers.get(peerId);
    if (!peer) {
      return;
    }
    await peer.close();
    this.peers.delete(peerId);
  }

  broadcast(msg, exceptPeerId = null) {
    for (const peer of this.peers.values()) {
      if (peer.id === exceptPeerId) {
        continue;
      }
      // 诊断日志：确认广播是否真正发出、对端连接状态（排查 demo 收不到通知）。
      logger.info(`[broadcast] event=${msg.event} -> peer=${peer.id} name=${peer.name} readyState=${peer.ws ? peer.ws.readyState : 'null'} alive=${peer.alive}`);
      peer.send(msg);
    }
  }

  // 房间内除指定 Peer 外当前全部 producer（供新加入者一次性拉取）。
  listRemoteProducers(exceptPeerId) {
    const out = [];
    for (const peer of this.peers.values()) {
      if (peer.id === exceptPeerId) {
        continue;
      }
      for (const producer of peer.producers.values()) {
        if (!producer.closed) {
          out.push({
            peerId: peer.id,
            name: peer.name,
            producerId: producer.id,
            kind: producer.kind,
            source: producer.appData?.source ?? 'sdp',
            layers: producerLayers(producer),
            layerLabels: producerLayerLabels(producer),
          });
        }
      }
    }
    return out;
  }

  // 房间内除指定 Peer 外当前全部已就绪 dataProducer（排除 pendingSdp）。
  listRemoteDataProducers(exceptPeerId) {
    const out = [];
    for (const peer of this.peers.values()) {
      if (peer.id === exceptPeerId) {
        continue;
      }
      for (const dp of peer.dataProducers.values()) {
        if (!dp.closed && !dp.appData?.pendingSdp) {
          out.push({
            peerId: peer.id,
            name: peer.name,
            dataProducerId: dp.id,
            label: dp.label,
            protocol: dp.protocol,
          });
        }
      }
    }
    return out;
  }

  // 成员及其在推的 producer / dataProducer（listPeers）。
  snapshot() {
    return [...this.peers.values()].map((peer) => ({
      peerId: peer.id,
      name: peer.name,
      producers: [...peer.producers.values()]
        .filter((p) => !p.closed)
        .map((p) => ({
          producerId: p.id,
          kind: p.kind,
          source: p.appData?.source ?? 'web',
          layers: producerLayers(p),
          layerLabels: producerLayerLabels(p),
        })),
      dataProducers: [...peer.dataProducers.values()]
        .filter((dp) => !dp.closed && !dp.appData?.pendingSdp)
        .map((dp) => ({
          dataProducerId: dp.id,
          label: dp.label,
          protocol: dp.protocol,
        })),
      transportCount: peer.transports.size,
    }));
  }

  // 调试/验收用：当前房间 mediasoup 资源计数。
  resourceCounts() {
    let transports = 0;
    let producers = 0;
    let consumers = 0;
    let dataProducers = 0;
    let dataConsumers = 0;
    for (const peer of this.peers.values()) {
      transports += peer.transports.size;
      producers += peer.producers.size;
      consumers += peer.consumers.size;
      dataProducers += peer.dataProducers.size;
      dataConsumers += peer.dataConsumers.size;
    }
    return {
      roomId: this.id,
      peers: this.peers.size,
      transports,
      producers,
      consumers,
      dataProducers,
      dataConsumers,
    };
  }
}

// Router 缓存：roomId -> Room，worker 单实例。
export class RoomManager {
  constructor(worker, webRtcTransportDefaults) {
    this.worker = worker;
    this.webRtcTransportDefaults = webRtcTransportDefaults;
    /** @type {Map<string, Room>} */
    this.rooms = new Map();
    /** @type {Map<string, Promise<Room>>} */
    this._creatingRooms = new Map();
  }

  async getOrCreateRoom(roomId) {
    const existing = this.rooms.get(roomId);
    if (existing && !existing.closed) {
      return existing;
    }
    // 合并同一 roomId 的并发建房请求，避免重复 createRouter 造成孤儿 Router 与成员分裂。
    const inflight = this._creatingRooms.get(roomId);
    if (inflight) {
      return inflight;
    }
    const creating = (async () => {
      const router = await this.worker.createRouter({
        mediaCodecs: this.webRtcTransportDefaults.mediaCodecs,
      });
      const room = new Room({ id: roomId, router });
      this.rooms.set(roomId, room);
      return room;
    })();
    this._creatingRooms.set(roomId, creating);
    try {
      return await creating;
    } finally {
      if (this._creatingRooms.get(roomId) === creating) {
        this._creatingRooms.delete(roomId);
      }
    }
  }

  // 安全回收空房间：同步标记 closed 后再关 Router，防止同 tick 新 join 拿到将关闭的房间。
  async closeRoomIfEmpty(roomId, expectedRoom = null) {
    const room = this.rooms.get(roomId);
    if (!room || (expectedRoom && room !== expectedRoom) || room.peers.size > 0) {
      return false;
    }
    room.closed = true;
    this.rooms.delete(roomId);
    try {
      await room.router.close();
    } catch {
      // 已关闭则忽略
    }
    return true;
  }

  // 创建 WebRtcTransport 并登记到 Peer，统一挂上索引维护事件。
  async createTransport(peer, { isConsumer }) {
    const room = this.roomOf(peer);
    const transport = await room.router.createWebRtcTransport({
      ...this.webRtcTransportDefaults.options,
      appData: { peerId: peer.id, isConsumer },
    });

    peer.transports.set(transport.id, transport);

    transport.on('dtlsstatechange', (state) => {
      // DTLS 断链即整条 transport 失效（cpp 订阅无 unsubscribe RPC，手机端
      // churn/重订时旧 transport 不会有人关），级联 close 释放其 consumer
      // 与 RTC 端口；transportclose 事件会把它从各 Peer 索引摘除。
      if (state === 'closed' && peer.transports.get(transport.id) === transport) {
        peer.transports.delete(transport.id);
        transport.close();
      }
    });
    // transport 关闭（含级联）时，从 Peer 索引摘除其 producer/consumer。
    transport.on('routerclose', () => peer.transports.delete(transport.id));

    return transport;
  }

  // 登记新 producer，可选广播 newProducer（多 m-line 批量 produce 时推迟广播，
  // 避免订阅者去订一个可能因后续失败而回滚的 producer）。
  registerProducer(peer, producer, { notify = true } = {}) {
    const room = this.roomOf(peer);
    peer.producers.set(producer.id, producer);
    initProducerDemand(peer, producer, {
      idleDelayMs: config.signaling.demandIdleDelayMs,
    });
    // transportclose 是 producer 随 transport 级联关闭的统一出口（WS 断开的
    // removePeer、浏览器刷新时 DTLS close_notify 触发的 transport 关闭都经此）。
    // 广播必须在这里做：若只在 removePeer 里广播，DTLS 级联会抢先把 producer
    // 从索引删掉，removePeer 拿到空列表 → producerClosed 永远发不出去，订阅端
    // 残留幽灵成员。Map.delete 返回值兼作去重：已被显式 closeProducer / 发布
    // 回滚路径摘除的，此处不再重复广播。
    producer.on('transportclose', () => {
      cleanupProducerDemand(producer);
      if (peer.producers.delete(producer.id)) {
        this.notifyProducerClosed(room, producer.id, peer.id, producer.kind);
      }
    });
    producer.on('routerclose', () => {
      cleanupProducerDemand(producer);
      peer.producers.delete(producer.id);
    });
    if (notify) {
      this.notifyNewProducer(room, peer, producer);
    }
  }

  // 广播 newProducer（发布者本人除外）。source 标识发布端来源（web/xrtc）。
  notifyNewProducer(room, peer, producer) {
    room.broadcast(
      {
        event: 'newProducer',
        data: {
          peerId: peer.id,
          name: peer.name,
          producerId: producer.id,
          kind: producer.kind,
          source: producer.appData?.source ?? 'sdp',
          layers: producerLayers(producer),
          layerLabels: producerLayerLabels(producer),
        },
      },
      peer.id,
    );
  }

  // producer 显式关闭或消失时，广播 producerClosed。
  notifyProducerClosed(room, producerId, peerId, kind) {
    room.broadcast({
      event: 'producerClosed',
      data: { producerId, peerId, kind },
    });
  }

  // 登记新 dataProducer；与 registerProducer 一致，用 Map.delete 去重覆盖
  // WS 断开 / DTLS 级联。pendingSdp=true 的通道在二次 publish 完成前不广播。
  registerDataProducer(peer, dataProducer, { notify = true } = {}) {
    const room = this.roomOf(peer);
    peer.dataProducers.set(dataProducer.id, dataProducer);
    dataProducer.on('transportclose', () => {
      if (dataProducer.appData?.pendingTimer) {
        clearTimeout(dataProducer.appData.pendingTimer);
        dataProducer.appData.pendingTimer = null;
      }
      if (peer.dataProducers.delete(dataProducer.id) &&
          !dataProducer.appData?.pendingSdp) {
        this.notifyDataProducerClosed(room, dataProducer.id, peer.id);
      }
    });
    dataProducer.on('routerclose', () => {
      if (dataProducer.appData?.pendingTimer) {
        clearTimeout(dataProducer.appData.pendingTimer);
        dataProducer.appData.pendingTimer = null;
      }
      peer.dataProducers.delete(dataProducer.id);
    });
    if (notify) {
      this.notifyNewDataProducer(room, peer, dataProducer);
    }
  }

  // 广播 newDataProducer（发布者本人除外）。
  notifyNewDataProducer(room, peer, dataProducer) {
    room.broadcast(
      {
        event: 'newDataProducer',
        data: {
          peerId: peer.id,
          name: peer.name,
          dataProducerId: dataProducer.id,
          label: dataProducer.label,
          protocol: dataProducer.protocol,
        },
      },
      peer.id,
    );
  }

  // dataProducer 关闭或随 transport 级联关闭时，广播 dataProducerClosed。
  notifyDataProducerClosed(room, dataProducerId, peerId) {
    room.broadcast({
      event: 'dataProducerClosed',
      data: { dataProducerId, peerId },
    });
  }

  roomOf(peer) {
    for (const room of this.rooms.values()) {
      if (room.hasPeer(peer.id)) {
        return room;
      }
    }
    throw new Error(`peer ${peer.id} is not in any room`);
  }

  allResourceCounts() {
    return [...this.rooms.values()]
      .filter((r) => !r.closed)
      .map((r) => r.resourceCounts());
  }
}
