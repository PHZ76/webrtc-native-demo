// runDownlinkAdaptation 轮询壳单测：fake consumer/transport/producer/manager，
// 多次 await runDownlinkAdaptation 手动推进 now，验证弱网降档序列、BWE 塌方
// 多阶直降、恢复升档，以及 paused/audio/固定档/closed 跳过与单点故障隔离。
// 运行：npm test。
import test from 'node:test';
import assert from 'node:assert/strict';

import {
  runDownlinkAdaptation,
  collectAdaptSnapshots,
} from '../downlinkAdapt.js';
import { logger } from '../logger.js';

const CFG = {
  intervalMs: 2000,
  downgradeLoss: 0.05,
  upgradeLoss: 0.01,
  downgradeWindows: 2,
  upgradeWindows: 4,
  cooldownMs: 10_000,
  bweRatio: 0.8,
};

// fake video consumer：getStats 由 statsFn 脚本产出累计 {sent, lost}。
function fakeConsumer({
  id = 'c1',
  producerId = 'p1',
  kind = 'video',
  streamType = 'auto',
  statsFn = () => ({ sent: 0, lost: 0 }),
  transportId = 't1',
} = {}) {
  return {
    id,
    producerId,
    kind,
    closed: false,
    paused: false,
    producerPaused: false,
    appData: { streamType, transportId },
    preferredCalls: [],
    async getStats() {
      const { sent, lost } = statsFn();
      // 与 mediasoup 3.32 实际形态一致：发送计数字段是 packetCount。
      return [{ type: 'outbound-rtp', packetCount: sent, packetsLost: lost }];
    },
    async setPreferredLayers(layers) {
      this.preferredCalls.push(layers);
      this.lastPreferred = layers;
    },
  };
}

function fakeTransport({ id = 't1', bweBps = 1_800_000 } = {}) {
  return {
    id,
    closed: false,
    async getStats() {
      // 与 mediasoup 3.32 实际形态一致：[transport 级对象] 单元素数组。
      return [{ availableOutgoingBitrate: bweBps }];
    },
  };
}

// 三档 simulcast producer → caps.maxSpatial=2。
function fakeProducer({ id = 'p1', encodings = 3 } = {}) {
  return {
    id,
    closed: false,
    kind: 'video',
    type: 'simulcast',
    rtpParameters: { encodings: Array.from({ length: encodings }, () => ({})) },
    appData: {},
  };
}

// 简单累加脚本：每轮 dSent/dLost 按序列推进，序列用尽后重复末项。
function lossScript(windows) {
  let sent = 0;
  let lost = 0;
  let i = 0;
  return () => {
    const w = windows[Math.min(i, windows.length - 1)];
    sent += w.dSent;
    lost += w.dLost;
    i++;
    return { sent, lost };
  };
}

function makeManager({ consumers = [], producers = null, transports = null } = {}) {
  const producerMap = producers ?? [fakeProducer()];
  const transportMap = transports ?? [fakeTransport()];
  const peer = {
    name: 'tester',
    producers: new Map(producerMap.map((p) => [p.id, p])),
    consumers: new Map(consumers.map((c) => [c.id, c])),
    transports: new Map(transportMap.map((t) => [t.id, t])),
  };
  const room = { peers: new Map([['peer-1', peer]]) };
  return { rooms: new Map([['room-1', room]]), peer };
}

const T0 = 1_000_000;
async function poll(manager, rounds, startNow = T0) {
  for (let i = 0; i < rounds; i++) {
    await runDownlinkAdaptation(manager, CFG, startNow + i * CFG.intervalMs);
  }
}

test('轮询: 丢包快降序列 2→1→0，恢复后一次一阶升回', async () => {
  const statsFn = lossScript([
    { dSent: 100, dLost: 0 },   // 轮 1：建差分基数
    { dSent: 100, dLost: 10 },  // 轮 2：10% high=1
    { dSent: 100, dLost: 10 },  // 轮 3：high=2 → 降 2→1
    { dSent: 100, dLost: 10 },  // 轮 4：high=1
    { dSent: 100, dLost: 10 },  // 轮 5：high=2 → 降 1→0
    { dSent: 100, dLost: 0 },   // 轮 6-10：0% 恢复（冷却 10s 内不升）
    { dSent: 100, dLost: 0 },
    { dSent: 100, dLost: 0 },
    { dSent: 100, dLost: 0 },
    { dSent: 100, dLost: 0 },
    { dSent: 100, dLost: 0 },
    { dSent: 100, dLost: 0 },   // 轮 12：low=4 且过冷却（now 偏移 22s>10s）→ 升 0→1
  ]);
  const c = fakeConsumer({ statsFn });
  // BWE 充裕（floor=2400 ≥ 顶层 1800），否则升回 720p 会被 BWE 门拦截。
  const manager = makeManager({
    consumers: [c],
    transports: [fakeTransport({ bweBps: 3_000_000 })],
  });
  await poll(manager, 5);
  assert.deepEqual(c.preferredCalls, [{ spatialLayer: 1 }, { spatialLayer: 0 }]);
  await poll(manager, 7, T0 + 5 * CFG.intervalMs);
  assert.deepEqual(c.preferredCalls[2], { spatialLayer: 1 });
  // 一次一阶：升档后 low 计数清零，每 4 个零丢包窗口才再升一阶。
  await poll(manager, 3, T0 + 12 * CFG.intervalMs);
  assert.deepEqual(c.preferredCalls[3], { spatialLayer: 2 });
  // 已到顶，后续窗口不再动作。
  await poll(manager, 1, T0 + 15 * CFG.intervalMs);
  assert.equal(c.preferredCalls.length, 4);
});

test('轮询: bwe 塌方多阶直降（2→0，reason 为带宽预降）', async () => {
  const statsFn = lossScript(Array.from({ length: 4 }, () => ({ dSent: 100, dLost: 0 })));
  const c = fakeConsumer({ statsFn });
  const transport = fakeTransport({ bweBps: 400_000 }); // floor=320 → 层 0
  const manager = makeManager({ consumers: [c], transports: [transport] });
  await poll(manager, 3);
  // 轮 1 建基数；轮 2 bweLow=1；轮 3 bweLow=2 → 2→0 一次多阶。
  assert.deepEqual(c.preferredCalls, [{ spatialLayer: 0 }]);
  assert.equal(c.appData.adapt.current.spatialLayer, 0);
  assert.equal(c.appData.adapt.lastBweKbps, 400);
});

test('轮询: bwe=null（无 TWCC）退回纯丢包分支仍可工作', async () => {
  const statsFn = lossScript([
    { dSent: 100, dLost: 0 },
    { dSent: 100, dLost: 10 },
    { dSent: 100, dLost: 10 },
  ]);
  const c = fakeConsumer({ statsFn });
  const transport = fakeTransport({ bweBps: 0 }); // → extractBwe null
  const manager = makeManager({ consumers: [c], transports: [transport] });
  await poll(manager, 3);
  assert.deepEqual(c.preferredCalls, [{ spatialLayer: 1 }]);
  assert.equal(c.appData.adapt.lastBweKbps, null);
});

test('轮询: paused / audio / 固定档 / closed 均跳过', async () => {
  const statsFn = lossScript(Array.from({ length: 6 }, () => ({ dSent: 100, dLost: 10 })));
  const paused = fakeConsumer({ id: 'paused', statsFn });
  paused.paused = true;
  const pausedByProducer = fakeConsumer({ id: 'pp', statsFn });
  pausedByProducer.producerPaused = true;
  const audio = fakeConsumer({ id: 'audio', kind: 'audio', statsFn });
  const fixed = fakeConsumer({ id: 'fixed', streamType: 1, statsFn });
  const closed = fakeConsumer({ id: 'closed', statsFn });
  closed.closed = true;
  const manager = makeManager({
    consumers: [paused, pausedByProducer, audio, fixed, closed],
  });
  await poll(manager, 6);
  for (const c of [paused, pausedByProducer, audio, fixed, closed]) {
    assert.equal(c.preferredCalls.length, 0, `${c.id} 不应被改档`);
  }
  // paused 的被清空样本窗口（resume 后重新建基数）。
  assert.equal(paused.appData.adapt, undefined); // 跳过在 init 之前，未建状态
});

test('轮询: 单 consumer 异常不影响其他 consumer', async () => {
  const good = fakeConsumer({
    id: 'good',
    statsFn: lossScript([
      { dSent: 100, dLost: 0 },
      { dSent: 100, dLost: 10 },
      { dSent: 100, dLost: 10 },
    ]),
  });
  const bad = fakeConsumer({
    id: 'bad',
    statsFn: () => { throw new Error('stats boom'); },
  });
  const manager = makeManager({ consumers: [good, bad] });
  const errors = [];
  const origError = logger.error;
  logger.error = (...args) => errors.push(args);
  try {
    await poll(manager, 3);
  } finally {
    logger.error = origError;
  }
  assert.deepEqual(good.preferredCalls, [{ spatialLayer: 1 }]);
  assert.ok(errors.some((args) => String(args[0]).includes('downlink-adapt')));
});

test('轮询: 单流 producer（maxSpatial=0）永不动作', async () => {
  const statsFn = lossScript(Array.from({ length: 4 }, () => ({ dSent: 100, dLost: 10 })));
  const c = fakeConsumer({ statsFn });
  const manager = makeManager({
    consumers: [c],
    producers: [fakeProducer({ encodings: 1 })],
  });
  await poll(manager, 4);
  assert.equal(c.preferredCalls.length, 0);
  assert.equal(c.appData.adapt.current.spatialLayer, 0);
});

test('collectAdaptSnapshots: 输出 currentLayer/丢包/bwe/冷却', async () => {
  const c = fakeConsumer({
    statsFn: lossScript([
      { dSent: 100, dLost: 0 },
      { dSent: 100, dLost: 10 },
      { dSent: 100, dLost: 10 },
    ]),
  });
  const manager = makeManager({ consumers: [c] });
  await poll(manager, 3);
  const [snap] = collectAdaptSnapshots(manager);
  assert.equal(snap.peer, 'tester');
  assert.equal(snap.consumerId, 'c1');
  assert.equal(snap.streamType, 'auto');
  assert.equal(typeof snap.lastLossFraction, 'number');
  assert.ok(snap.cooldownUntil > 0);
});
