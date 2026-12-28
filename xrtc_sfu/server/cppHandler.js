// 所有客户端共用的 SDP Offer/Answer 信令处理。
// SDP↔ORTC 转换在服务端 cppBridge 完成。
import { SignalingError } from './handler.js';
import { logger } from './logger.js';
import {
  addConsumerDemand,
  removeConsumerDemand,
  cleanupProducerDemand,
} from './producerDemand.js';
import {
  parseStreamType,
  resolvePreferredLayers,
} from './streamType.js';
import {
  parseOffer,
  buildRecvOnlyAnswer,
  buildClientRtpCapabilities,
  buildReceiveOffer,
  assertConsumerRtpParameters,
  parseAnswerDtls,
} from './cppBridge.js';

function requireData(data, keys) {
  if (!data || typeof data !== 'object') {
    throw new SignalingError('data must be an object');
  }
  for (const key of keys) {
    if (!(key in data)) {
      throw new SignalingError(`missing field: ${key}`);
    }
  }
}

// mediasoup 的 close() 是同步 void（重复关闭抛 ClosedError），不能 .catch()。
function safeClose(entity) {
  try {
    entity.close();
  } catch {
    // 已关闭则忽略
  }
}

// 下行选档参数（simulcast-design.md §4.2）：存 consumer.appData，随
// consumer 生命周期自动清理。streamType 缺省 auto。
function extractPrefs(data) {
  return {
    streamType: parseStreamType(data.streamType),
  };
}

// layerschange → 转发给订阅端（xrtc 经 WS 事件），UI 显示当前档位/被动降档。
// 注意：服务端 mediasoup 事件载荷是 { spatialLayer, temporalLayer }
// （mediasoup-client 浏览器侧才是 { spatial, temporal }）。
function forwardLayersChange(peer, consumer, producerId) {
  consumer.on('layerschange', (layers) => {
    logger.info(
      `[server] layerschange peer=${peer.name} producer=${producerId} ` +
      `layers=${JSON.stringify(layers)}`);
    peer.send({
      event: 'layersChange',
      data: {
        producerId,
        consumerId: consumer.id,
        spatialLayer: layers?.spatialLayer ?? null,
        temporalLayer: layers?.temporalLayer ?? null,
      },
    });
  });
}

const MAX_SCTP_STREAMS = 300;
const PUBLISH_DATA_SDP_TIMEOUT_MS = 30000;
const publishStates = new WeakMap();

function getPublishState(peer) {
  let state = publishStates.get(peer);
  if (!state) {
    state = {
      transport: null,
      connected: false,
      publishing: false,
      producers: new Map(),
      dataProducers: new Map(),
      hasDataChannelSdp: false,
      nextDataStreamId: 0,
    };
    publishStates.set(peer, state);
  }
  return state;
}

async function closeProducerEntity(manager, room, peer, producer) {
  cleanupProducerDemand(producer);
  peer.producers.delete(producer.id);
  await producer.close();
  manager.notifyProducerClosed(room, producer.id, peer.id, producer.kind);
}

function closeDataProducerEntity(manager, room, peer, dataProducer) {
  if (dataProducer.appData?.pendingTimer) {
    clearTimeout(dataProducer.appData.pendingTimer);
    dataProducer.appData.pendingTimer = null;
  }
  const wasPending = Boolean(dataProducer.appData?.pendingSdp);
  const existed = peer.dataProducers.delete(dataProducer.id);
  safeClose(dataProducer);
  if (existed && !wasPending) {
    manager.notifyDataProducerClosed(room, dataProducer.id, peer.id);
  }
}

function resetPublishState(peer, state) {
  for (const dp of state.dataProducers.values()) {
    if (dp.appData?.pendingTimer) {
      clearTimeout(dp.appData.pendingTimer);
      dp.appData.pendingTimer = null;
    }
  }
  if (state.transport) {
    peer.transports.delete(state.transport.id);
    safeClose(state.transport);
  }
  state.transport = null;
  state.connected = false;
  state.producers.clear();
  state.dataProducers.clear();
  state.hasDataChannelSdp = false;
  state.nextDataStreamId = 0;
}

// 一次 publish：一个 WebRtcTransport 承载音视频两个 producer（§9 D2）。
// 严格顺序：建 transport → connect（用 offer 的 fingerprint，role=client）
//          → 逐 m-line produce → 生成 recvonly answer。任一步失败整体回滚。
export async function handleCppPublish({ manager, room, peer, data }) {
  requireData(data, ['sdpOffer']);
  const offerInfo = parseOffer(data.sdpOffer);
  const videoLayers = Array.isArray(data.videoLayers)
    ? data.videoLayers.filter((l) => typeof l === 'string')
    : null;
  const state = getPublishState(peer);
  if (state.publishing) {
    throw new SignalingError('publish already in progress', 409);
  }
  state.publishing = true;
  if (state.transport?.closed) {
    resetPublishState(peer, state);
  }
  let createdTransport = false;
  const createdProducers = [];
  try {
    if (!state.transport) {
      state.transport = await manager.createTransport(peer, { isConsumer: false });
      createdTransport = true;
      if (peer.closed) {
        throw new SignalingError('peer closed during publish', 410);
      }
    }
    const transport = state.transport;
    if (!state.connected) {
      await transport.connect({
        dtlsParameters: {
          role: 'client',
          fingerprints: [{
            algorithm: offerInfo.dtlsFingerprint.algorithm,
            value: offerInfo.dtlsFingerprint.value,
          }],
        },
      });
      state.connected = true;
      if (peer.closed) {
        throw new SignalingError('peer closed during publish', 410);
      }
    }

    const offeredMids = new Set(offerInfo.producers.map((item) => item.mid));
    for (const [mid, producer] of [...state.producers]) {
      if (!offeredMids.has(mid)) {
        await closeProducerEntity(manager, room, peer, producer);
        state.producers.delete(mid);
      }
    }

    for (const item of offerInfo.producers) {
      const previous = state.producers.get(item.mid);
      const previousSsrc = previous?.rtpParameters.encodings?.[0]?.ssrc;
      const nextSsrc = item.rtpParameters.encodings?.[0]?.ssrc;
      if (previous && previous.kind === item.kind && previousSsrc === nextSsrc) {
        previous.appData.videoLayers = videoLayers;
        continue;
      }
      if (previous) {
        await closeProducerEntity(manager, room, peer, previous);
      }
      const producer = await transport.produce({
        kind: item.kind,
        rtpParameters: item.rtpParameters,
        appData: {
          name: peer.name,
          source: 'sdp',
          transportId: transport.id,
          mid: item.mid,
          videoLayers,
        },
      });
      if (peer.closed) {
        safeClose(producer);
        throw new SignalingError('peer closed during publish', 410);
      }
      manager.registerProducer(peer, producer, { notify: false });
      state.producers.set(item.mid, producer);
      createdProducers.push(producer);
    }

    const sdpAnswer = buildRecvOnlyAnswer({
      offerSdp: data.sdpOffer,
      transport,
    });
    if (offerInfo.dataChannel) {
      state.hasDataChannelSdp = true;
      for (const dp of state.dataProducers.values()) {
        if (dp.appData?.pendingSdp) {
          if (dp.appData.pendingTimer) {
            clearTimeout(dp.appData.pendingTimer);
            dp.appData.pendingTimer = null;
          }
          dp.appData.pendingSdp = false;
          manager.notifyNewDataProducer(room, peer, dp);
        }
      }
    }
    for (const producer of createdProducers) {
      manager.notifyNewProducer(room, peer, producer);
    }
    return {
      sdpAnswer,
      producers: [...state.producers.values()].map((producer) => ({
        id: producer.id,
        kind: producer.kind,
        mid: producer.appData.mid,
      })),
      transportId: transport.id,
    };
  } catch (err) {
    for (const producer of createdProducers) {
      cleanupProducerDemand(producer);
      const mid = producer.appData.mid;
      if (state.producers.get(mid) === producer) {
        state.producers.delete(mid);
      }
      peer.producers.delete(producer.id);
      safeClose(producer);
    }
    if (offerInfo.dataChannel) {
      // 二次 publish 失败：回滚尚未广播的 pendingSdp dataProducer，避免孤儿与幽灵通知。
      for (const [id, dp] of [...state.dataProducers]) {
        if (dp.appData?.pendingSdp) {
          if (dp.appData.pendingTimer) {
            clearTimeout(dp.appData.pendingTimer);
            dp.appData.pendingTimer = null;
          }
          state.dataProducers.delete(id);
          peer.dataProducers.delete(id);
          safeClose(dp);
        }
      }
    }
    // 首次 publish 新建了 transport 但最终无任何 producer，回收空 transport 避免端口泄漏。
    if (createdTransport && state.producers.size === 0) {
      resetPublishState(peer, state);
    }
    throw err instanceof SignalingError
      ? err
      : new SignalingError(`publish failed: ${err.message}`);
  } finally {
    state.publishing = false;
  }
}

// 发布数据通道（DC_FORWARD §3.1 / §5.4）：
// 前置条件：已有活跃 av publish transport；服务端按偶数递增分配 streamId；
// 若发送端尚未协商 m=application，标记 pendingSdp 并推迟广播至二次 publish 完成。
export async function handleCppPublishData({ manager, room, peer, data }) {
  requireData(data, ['label']);
  if (typeof data.label !== 'string' || data.label.length > 256) {
    throw new SignalingError('label must be a string (<= 256 chars)');
  }
  const protocol = typeof data.protocol === 'string' ? data.protocol.slice(0, 256) : '';
  const ordered = data.ordered === undefined ? true : Boolean(data.ordered);
  const hasRetransmits = data.maxRetransmits !== undefined && data.maxRetransmits !== null;
  const hasLifeTime = data.maxPacketLifeTime !== undefined && data.maxPacketLifeTime !== null;
  if (hasRetransmits && hasLifeTime) {
    throw new SignalingError('maxRetransmits and maxPacketLifeTime are mutually exclusive');
  }

  const state = getPublishState(peer);
  if (!state.transport || state.transport.closed || state.producers.size === 0) {
    throw new SignalingError('publishData requires active av publish transport', 400);
  }
  const sctpParams = state.transport.sctpParameters;
  if (!sctpParams) {
    throw new SignalingError('publish transport SCTP not enabled', 500);
  }
  if (state.nextDataStreamId >= MAX_SCTP_STREAMS) {
    throw new SignalingError('data producer stream limit reached', 507);
  }

  const streamId = state.nextDataStreamId;
  state.nextDataStreamId += 2;
  const sctpStreamParameters = { streamId, ordered };
  if (!ordered) {
    if (hasRetransmits) {
      sctpStreamParameters.maxRetransmits = Number(data.maxRetransmits);
    }
    if (hasLifeTime) {
      sctpStreamParameters.maxPacketLifeTime = Number(data.maxPacketLifeTime);
    }
  }

  const needSdp = !state.hasDataChannelSdp;
  let dataProducer;
  try {
    dataProducer = await state.transport.produceData({
      sctpStreamParameters,
      label: data.label,
      protocol,
      appData: {
        peerId: peer.id,
        pendingSdp: needSdp,
        pendingTimer: null,
      },
    });
  } catch (err) {
    state.nextDataStreamId -= 2;
    throw err instanceof SignalingError
      ? err
      : new SignalingError(`produceData failed: ${err.message}`);
  }

  state.dataProducers.set(dataProducer.id, dataProducer);
  manager.registerDataProducer(peer, dataProducer, { notify: !needSdp });
  dataProducer.on('transportclose', () => {
    if (dataProducer.appData?.pendingTimer) {
      clearTimeout(dataProducer.appData.pendingTimer);
      dataProducer.appData.pendingTimer = null;
    }
    state.dataProducers.delete(dataProducer.id);
  });

  if (needSdp) {
    const timer = setTimeout(() => {
      if (dataProducer.appData?.pendingSdp && !dataProducer.closed) {
        logger.info(`[server] publishData pendingSdp timeout, closing ${dataProducer.id}`);
        state.dataProducers.delete(dataProducer.id);
        peer.dataProducers.delete(dataProducer.id);
        safeClose(dataProducer);
      }
    }, PUBLISH_DATA_SDP_TIMEOUT_MS);
    timer.unref?.();
    dataProducer.appData.pendingTimer = timer;
  }

  return {
    dataProducerId: dataProducer.id,
    streamId,
    sctpPort: sctpParams.port,
    maxMessageSize: sctpParams.maxMessageSize,
  };
}

// 关闭本端发布的某个 dataProducer（不触发 SDP 交换）。
export async function handleCppCloseDataProducer({ manager, room, peer, data }) {
  requireData(data, ['dataProducerId']);
  const dp = peer.dataProducers.get(data.dataProducerId);
  if (!dp) {
    throw new SignalingError('unknown dataProducerId or not owned', 404);
  }
  const state = getPublishState(peer);
  state.dataProducers.delete(dp.id);
  closeDataProducerEntity(manager, room, peer, dp);
  return {};
}

// C++ 端关闭自己的某个 producer（§5：close/unpublish）。
export async function handleCppCloseProducer({ manager, room, peer, data }) {
  requireData(data, ['producerId']);
  const producer = peer.producers.get(data.producerId);
  if (!producer) {
    throw new SignalingError('unknown producerId or not owned', 404);
  }
  const state = getPublishState(peer);
  await closeProducerEntity(manager, room, peer, producer);
  if (producer.appData.mid !== undefined) {
    state.producers.delete(producer.appData.mid);
  }
  if (state.producers.size === 0) {
    resetPublishState(peer, state);
    return { resetPublish: true };
  }
  return {};
}

export async function handleCppResetPublish({ manager, room, peer }) {
  const state = getPublishState(peer);
  for (const dp of [...state.dataProducers.values()]) {
    closeDataProducerEntity(manager, room, peer, dp);
  }
  for (const producer of state.producers.values()) {
    await closeProducerEntity(manager, room, peer, producer);
  }
  resetPublishState(peer, state);
  return {};
}

const pendingSubscriptions = new Map();
const receiveStates = new WeakMap();
let subSeq = 0;

function getReceiveState(peer) {
  let state = receiveStates.get(peer);
  if (!state) {
    state = {
      transport: null,
      connected: false,
      negotiating: false,
      slots: [],
      nextMid: 0,
      dataChannel: null,
      dataConsumers: new Map(),
      pending: null,
      dirty: false,
      offerVersion: 0,
    };
    receiveStates.set(peer, state);
  }
  return state;
}

function deactivateConsumer(peer, consumer) {
  peer.consumers.delete(consumer.id);
  removeConsumerDemand(consumer.appData?.producer, consumer.id);
  if (consumer.appData?.slot) {
    consumer.appData.slot.active = false;
    consumer.appData.slot.stopped = true;
  }
}

function closeSlot(peer, slot) {
  slot.active = false;
  slot.stopped = true;
  peer.consumers.delete(slot.consumer.id);
  removeConsumerDemand(slot.consumer.appData?.producer, slot.consumer.id);
  safeClose(slot.consumer);
}

function recycleReceiveIfEmpty(peer, state) {
  if (state.slots.some((slot) => slot.active) || state.dataConsumers.size > 0) {
    return false;
  }
  if (state.pending) {
    clearTimeout(state.pending.expiry);
    for (const [sessionId, session] of pendingSubscriptions) {
      if (session === state.pending) {
        pendingSubscriptions.delete(sessionId);
        break;
      }
    }
    state.pending = null;
  }
  if (state.transport) {
    peer.transports.delete(state.transport.id);
    safeClose(state.transport);
  }
  state.transport = null;
  state.connected = false;
  state.slots = [];
  state.nextMid = 0;
  state.dataChannel = null;
  state.dataConsumers.clear();
  state.offerVersion = 0;
  return true;
}

function createRenegotiation(peer, state, { addedDataChannel = false } = {}) {
  if (state.pending || !state.transport) {
    return null;
  }
  const sessionId = `sub-${++subSeq}`;
  const sdpOffer = buildReceiveOffer({
    slots: state.slots,
    dataChannel: state.dataChannel,
    transport: state.transport,
    version: state.offerVersion + 1,
  });
  state.offerVersion += 1;
  const session = {
    state, peer, slot: null, consumer: null, transport: state.transport,
    kind: null, peerId: peer.id, expiry: null, addedDataChannel,
  };
  session.expiry = setTimeout(() => {
    if (pendingSubscriptions.delete(sessionId)) {
      if (state.pending === session) {
        state.pending = null;
      }
      if (!peer.closed) {
        flushReceiveRenegotiation(peer, state);
      }
    }
  }, 30000);
  session.expiry.unref?.();
  state.pending = session;
  pendingSubscriptions.set(sessionId, session);
  return { sessionId, sdpOffer };
}

function flushReceiveRenegotiation(peer, state) {
  if (!state.dirty || state.pending) {
    return;
  }
  state.dirty = false;
  if (recycleReceiveIfEmpty(peer, state)) {
    peer.send({ event: 'renegotiate', data: { resetReceive: true } });
    return;
  }
  const negotiation = createRenegotiation(peer, state);
  if (negotiation) {
    peer.send({ event: 'renegotiate', data: negotiation });
  }
}

export async function handleCppSubscribe({ manager, room, peer, data }) {
  requireData(data, ['producerId']);
  const state = getReceiveState(peer);
  if (state.pending || state.negotiating) {
    throw new SignalingError('another subscription is being negotiated', 409);
  }
  for (const existing of peer.consumers.values()) {
    if (existing.producerId === data.producerId) {
      throw new SignalingError('producer already subscribed', 409);
    }
  }
  const producer = findProducer(room, data.producerId);
  if (!producer) {
    throw new SignalingError('unknown producerId in room', 404);
  }
  const clientCaps = buildClientRtpCapabilities(room.router.rtpCapabilities);
  if (!room.router.canConsume({ producerId: producer.id, rtpCapabilities: clientCaps })) {
    throw new SignalingError('producer not consumable with client capabilities', 406);
  }

  // 在首个 await 之前同步占锁，防止并发 subscribe 绕过 pending 检查并重复创建 transport。
  state.negotiating = true;
  let createdTransport = false;
  try {
    if (!state.transport || state.transport.closed) {
      state.transport = await manager.createTransport(peer, { isConsumer: true });
      createdTransport = true;
      state.connected = false;
      state.slots = [];
      state.nextMid = 0;
      state.dataChannel = null;
      state.dataConsumers.clear();
      state.offerVersion = 0;
      if (peer.closed) {
        recycleReceiveIfEmpty(peer, state);
        throw new SignalingError('peer closed during subscribe', 410);
      }
    }
    const transport = state.transport;
    const prefs = extractPrefs(data);
    let consumer;
    try {
      consumer = await transport.consume({
        producerId: producer.id,
        rtpCapabilities: clientCaps,
        paused: true,
        appData: {
          peerId: peer.id,
          source: 'sdp-subscribe',
          transportId: transport.id,
          producer,
          ...prefs,
        },
      });
      if (peer.closed) {
        safeClose(consumer);
        throw new SignalingError('peer closed during subscribe', 410);
      }
      assertConsumerRtpParameters(consumer.kind, consumer.rtpParameters);
      if (consumer.kind === 'video') {
        forwardLayersChange(peer, consumer, producer.id);
        await consumer.setPreferredLayers(resolvePreferredLayers(prefs));
      }
    } catch (err) {
      if (consumer) safeClose(consumer);
      if (createdTransport) {
        recycleReceiveIfEmpty(peer, state);
      }
      throw err instanceof SignalingError
        ? err
        : new SignalingError(`consume failed: ${err.message}`);
    }

    let slot = state.slots.find((item) => !item.active && item.kind === consumer.kind);
    if (slot) {
      slot.consumer = consumer;
      slot.rtpParameters = consumer.rtpParameters;
      slot.active = true;
      slot.stopped = false;
    } else {
      slot = {
        mid: String(state.nextMid++),
        kind: consumer.kind,
        consumer,
        rtpParameters: consumer.rtpParameters,
        active: true,
        stopped: false,
      };
      state.slots.push(slot);
    }
    consumer.appData.slot = slot;
    peer.consumers.set(consumer.id, consumer);
    // 订阅建立即通知发布端启动推流（0 → 1），与客户端处理 Offer/Answer 并行，缩短首帧耗时。
    addConsumerDemand(producer, consumer.id);
    consumer.on('transportclose', () => deactivateConsumer(peer, consumer));
    consumer.on('routerclose', () => deactivateConsumer(peer, consumer));
    consumer.on('producerclose', () => {
      deactivateConsumer(peer, consumer);
      const payload = { producerId: producer.id };
      if (recycleReceiveIfEmpty(peer, state)) {
        payload.resetReceive = true;
      } else {
        const negotiation = createRenegotiation(peer, state);
        if (negotiation) Object.assign(payload, negotiation);
        else state.dirty = true;
      }
      peer.send({ event: 'producerClosed', data: payload });
    });

    const sessionId = `sub-${++subSeq}`;
    let sdpOffer;
    try {
      sdpOffer = buildReceiveOffer({
        slots: state.slots,
        dataChannel: state.dataChannel,
        transport,
        version: state.offerVersion + 1,
      });
    } catch (err) {
      closeSlot(peer, slot);
      if (createdTransport) {
        recycleReceiveIfEmpty(peer, state);
      }
      throw new SignalingError(`subscribe offer failed: ${err.message}`);
    }
    state.offerVersion += 1;
    const session = {
      state, peer, slot, consumer, transport,
      kind: consumer.kind, peerId: peer.id, expiry: null,
    };
    session.expiry = setTimeout(() => {
      if (!pendingSubscriptions.delete(sessionId)) {
        return;
      }
      if (state.pending === session) {
        state.pending = null;
      }
      closeSlot(peer, slot);
      if (!peer.closed) {
        if (recycleReceiveIfEmpty(peer, state)) {
          peer.send({ event: 'renegotiate', data: { resetReceive: true } });
        } else {
          flushReceiveRenegotiation(peer, state);
        }
      }
    }, 30000);
    session.expiry.unref?.();
    state.pending = session;
    pendingSubscriptions.set(sessionId, session);

    return {
      sessionId,
      mid: slot.mid,
      sdpOffer,
      kind: consumer.kind,
      producerId: producer.id,
    };
  } finally {
    state.negotiating = false;
  }
}

export async function handleCppSubscribeAnswer({ peer, data }) {
  requireData(data, ['sessionId', 'sdpAnswer']);
  const session = pendingSubscriptions.get(data.sessionId);
  if (!session || session.peerId !== peer.id) {
    throw new SignalingError('unknown or stale subscription session', 404);
  }
  pendingSubscriptions.delete(data.sessionId);
  clearTimeout(session.expiry);
  const { state, transport, consumer, kind, slot } = session;
  state.pending = null;
  if (!transport || transport.closed) {
    throw new SignalingError('receive transport already closed', 404);
  }
  if (!slot) {
    try {
      const { dtlsParameters, setup } = parseAnswerDtls(data.sdpAnswer);
      if (setup !== 'active') {
        throw new SignalingError('client answer setup must be active');
      }
      // 纯 DC 首次协商走本分支（无 av slot），必须在此完成 transport.connect。
      if (!state.connected) {
        await transport.connect({ dtlsParameters });
        state.connected = true;
      }
    } catch (err) {
      throw err instanceof SignalingError
        ? err
        : new SignalingError(`renegotiation answer failed: ${err.message}`);
    }
    flushReceiveRenegotiation(peer, state);
    return {};
  }
  try {
    const { dtlsParameters, setup } = parseAnswerDtls(data.sdpAnswer);
    if (setup !== 'active') {
      throw new SignalingError(
        `client answer setup must be active, got ${setup ?? 'missing'}`);
    }
    if (!state.connected) {
      await transport.connect({ dtlsParameters });
      state.connected = true;
    }
    await consumer.resume();
    if (kind === 'video') {
      await consumer.requestKeyFrame().catch(() => {});
      const recheck = setTimeout(async () => {
        if (consumer.closed) return;
        try {
          const stats = await consumer.getStats();
          let bytesSent = 0;
          for (const s of stats) bytesSent += s.bytesSent ?? 0;
          if (bytesSent === 0) await consumer.requestKeyFrame();
        } catch {
          // 已关闭则忽略。
        }
      }, 3000);
      recheck.unref?.();
    }
  } catch (err) {
    closeSlot(peer, slot);
    throw err instanceof SignalingError
      ? err
      : new SignalingError(`subscribe answer failed: ${err.message}`);
  }
  flushReceiveRenegotiation(peer, state);
  return { consumerId: consumer.id, kind };
}

export async function handleCppResetReceive({ peer }) {
  const state = getReceiveState(peer);
  if (state.pending) {
    clearTimeout(state.pending.expiry);
    for (const [sessionId, session] of pendingSubscriptions) {
      if (session === state.pending) {
        pendingSubscriptions.delete(sessionId);
        break;
      }
    }
    state.pending = null;
  }
  for (const consumer of peer.consumers.values()) {
    removeConsumerDemand(consumer.appData?.producer, consumer.id);
    safeClose(consumer);
  }
  peer.consumers.clear();
  for (const dc of peer.dataConsumers.values()) {
    safeClose(dc);
  }
  peer.dataConsumers.clear();
  if (state.transport) {
    peer.transports.delete(state.transport.id);
    safeClose(state.transport);
  }
  state.transport = null;
  state.connected = false;
  state.slots = [];
  state.nextMid = 0;
  state.dataChannel = null;
  state.dataConsumers.clear();
  state.offerVersion = 0;
  state.dirty = false;
  return {};
}

// 订阅数据通道（DC_FORWARD §3.1 / §5.3）：
//   - 共享接收 transport 尚无 m=application：补齐 dataChannel 并返回 {sessionId, sdpOffer}
//     （遇 pending 返 409，客户端排队重试）；
//   - 已有 m=application：纯 RPC，无 SDP 交换，不受 409 约束。
export async function handleCppSubscribeData({ manager, room, peer, data }) {
  requireData(data, ['dataProducerId']);
  const found = findDataProducer(room, data.dataProducerId);
  if (!found) {
    throw new SignalingError('unknown dataProducerId in room', 404);
  }
  const { peer: ownerPeer, dataProducer } = found;
  for (const existing of peer.dataConsumers.values()) {
    if (existing.dataProducerId === dataProducer.id) {
      throw new SignalingError('dataProducer already subscribed', 409);
    }
  }
  const state = getReceiveState(peer);
  const needSdp = !state.dataChannel;
  if (needSdp && (state.pending || state.negotiating)) {
    throw new SignalingError('another subscription is being negotiated', 409);
  }
  if (state.dataConsumers.size >= MAX_SCTP_STREAMS) {
    throw new SignalingError('data consumer stream limit reached', 507);
  }

  if (needSdp) {
    state.negotiating = true;
  }
  let createdTransport = false;
  try {
    if (!state.transport || state.transport.closed) {
      state.transport = await manager.createTransport(peer, { isConsumer: true });
      createdTransport = true;
      state.connected = false;
      state.slots = [];
      state.nextMid = 0;
      state.dataChannel = null;
      state.dataConsumers.clear();
      state.offerVersion = 0;
      if (peer.closed) {
        recycleReceiveIfEmpty(peer, state);
        throw new SignalingError('peer closed during subscribeData', 410);
      }
    }
    const transport = state.transport;

    let dataConsumer;
    try {
      const consumeOpts = {
        dataProducerId: dataProducer.id,
        appData: {
          peerId: peer.id,
          dataProducerId: dataProducer.id,
          ownerPeerId: ownerPeer.id,
        },
      };
      if (data.ordered !== undefined) {
        consumeOpts.ordered = Boolean(data.ordered);
      }
      if (data.maxPacketLifeTime !== undefined && data.maxPacketLifeTime !== null) {
        consumeOpts.maxPacketLifeTime = Number(data.maxPacketLifeTime);
      }
      if (data.maxRetransmits !== undefined && data.maxRetransmits !== null) {
        consumeOpts.maxRetransmits = Number(data.maxRetransmits);
      }
      dataConsumer = await transport.consumeData(consumeOpts);
      if (peer.closed) {
        safeClose(dataConsumer);
        throw new SignalingError('peer closed during subscribeData', 410);
      }
    } catch (err) {
      if (createdTransport) {
        recycleReceiveIfEmpty(peer, state);
      }
      const code = /streamId|available/i.test(err.message ?? '') ? 507 : 400;
      throw err instanceof SignalingError
        ? err
        : new SignalingError(`consumeData failed: ${err.message}`, code);
    }

    peer.dataConsumers.set(dataConsumer.id, dataConsumer);
    state.dataConsumers.set(dataConsumer.id, dataConsumer);

    const cleanupDc = (notifyPeer) => {
      const existed = peer.dataConsumers.delete(dataConsumer.id);
      state.dataConsumers.delete(dataConsumer.id);
      if (notifyPeer && existed) {
        const payload = {
          dataProducerId: dataProducer.id,
          peerId: ownerPeer.id,
        };
        if (recycleReceiveIfEmpty(peer, state)) {
          payload.resetReceive = true;
        }
        peer.send({ event: 'dataProducerClosed', data: payload });
      }
    };
    dataConsumer.on('transportclose', () => cleanupDc(false));
    dataConsumer.on('routerclose', () => cleanupDc(false));
    dataConsumer.on('dataproducerclose', () => cleanupDc(true));

    let negotiation = null;
    if (!state.dataChannel) {
      state.dataChannel = { mid: String(state.nextMid++) };
      try {
        negotiation = createRenegotiation(peer, state, { addedDataChannel: true });
      } catch (err) {
        state.dataChannel = null;
        peer.dataConsumers.delete(dataConsumer.id);
        state.dataConsumers.delete(dataConsumer.id);
        safeClose(dataConsumer);
        if (createdTransport) {
          recycleReceiveIfEmpty(peer, state);
        }
        throw err instanceof SignalingError
          ? err
          : new SignalingError(`subscribeData offer failed: ${err.message}`);
      }
    }

    const sp = dataConsumer.sctpStreamParameters ?? {};
    const result = {
      dataConsumerId: dataConsumer.id,
      streamId: sp.streamId,
      label: dataConsumer.label,
      protocol: dataConsumer.protocol,
      ordered: sp.ordered ?? true,
      ...(sp.maxPacketLifeTime !== undefined ? { maxPacketLifeTime: sp.maxPacketLifeTime } : {}),
      ...(sp.maxRetransmits !== undefined ? { maxRetransmits: sp.maxRetransmits } : {}),
    };
    if (negotiation) {
      result.sessionId = negotiation.sessionId;
      result.sdpOffer = negotiation.sdpOffer;
    }
    return result;
  } finally {
    if (needSdp) {
      state.negotiating = false;
    }
  }
}

// 关闭单个 dataConsumer（不触发 SDP 交换；接收侧清空时回收 transport 返回 resetReceive）。
export async function handleCppCloseDataConsumer({ peer, data }) {
  requireData(data, ['dataConsumerId']);
  const dc = peer.dataConsumers.get(data.dataConsumerId);
  if (!dc) {
    throw new SignalingError('unknown dataConsumerId', 404);
  }
  const state = getReceiveState(peer);
  peer.dataConsumers.delete(dc.id);
  state.dataConsumers.delete(dc.id);
  safeClose(dc);
  if (recycleReceiveIfEmpty(peer, state)) {
    return { resetReceive: true };
  }
  return {};
}

export async function handleCppCloseConsumer({ peer, data }) {
  requireData(data, ['consumerId']);
  const consumer = peer.consumers.get(data.consumerId);
  if (!consumer) {
    throw new SignalingError('unknown consumerId', 404);
  }
  const state = getReceiveState(peer);
  deactivateConsumer(peer, consumer);
  safeClose(consumer);
  if (recycleReceiveIfEmpty(peer, state)) {
    return { resetReceive: true };
  }
  const negotiation = createRenegotiation(peer, state);
  if (!negotiation) {
    state.dirty = true;
    return { pending: true };
  }
  return negotiation;
}

// 在房间内（含其他 Peer）查找 producer。
function findProducer(room, producerId) {
  for (const p of room.peers.values()) {
    const producer = p.producers.get(producerId);
    if (producer && !producer.closed) {
      return producer;
    }
  }
  return null;
}

// 在房间内（含其他 Peer）查找已就绪的 dataProducer（排除 pendingSdp）。
function findDataProducer(room, dataProducerId) {
  for (const p of room.peers.values()) {
    const dp = p.dataProducers.get(dataProducerId);
    if (dp && !dp.closed && !dp.appData?.pendingSdp) {
      return { peer: p, dataProducer: dp };
    }
  }
  return null;
}

// Peer 断线销毁时清理本模块持有的挂起协商会话与定时器，避免 30s 强引用与幽灵回调。
export function cleanupPeerCppState(peer) {
  if (!peer) {
    return;
  }
  const pubState = publishStates.get(peer);
  if (pubState) {
    for (const dp of pubState.dataProducers.values()) {
      if (dp.appData?.pendingTimer) {
        clearTimeout(dp.appData.pendingTimer);
        dp.appData.pendingTimer = null;
      }
    }
  }
  const recvState = receiveStates.get(peer);
  if (recvState) {
    if (recvState.pending) {
      clearTimeout(recvState.pending.expiry);
      for (const [sessionId, session] of pendingSubscriptions) {
        if (session === recvState.pending || session.peerId === peer.id) {
          pendingSubscriptions.delete(sessionId);
        }
      }
      recvState.pending = null;
    }
    recvState.dirty = false;
  }
}

// 分发 SDP 媒体协商与数据通道方法；其他方法交给公共处理器。
export async function handleCppRequest(ctx) {
  const { method } = ctx;
  switch (method) {
    case 'publish':
      return handleCppPublish(ctx);
    case 'publishData':
      return handleCppPublishData(ctx);
    case 'resetPublish':
      return handleCppResetPublish(ctx);
    case 'closeProducer':
      return handleCppCloseProducer(ctx);
    case 'closeDataProducer':
      return handleCppCloseDataProducer(ctx);
    case 'subscribe':
      return handleCppSubscribe(ctx);
    case 'subscribeData':
      return handleCppSubscribeData(ctx);
    case 'subscribeAnswer':
      return handleCppSubscribeAnswer(ctx);
    case 'closeConsumer':
      return handleCppCloseConsumer(ctx);
    case 'closeDataConsumer':
      return handleCppCloseDataConsumer(ctx);
    case 'resetReceive':
      return handleCppResetReceive(ctx);
    default:
      return undefined;
  }
}
