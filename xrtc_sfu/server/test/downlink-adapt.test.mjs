// downlinkAdapt 纯决策层单测：样本提取、状态机（快降/预降/升档/迟滞/冷却/
// 失效降级）、SVC 阶梯、effectiveSpatialLayer、init/reset。运行：npm test。
import test from 'node:test';
import assert from 'node:assert/strict';

import {
  extractSample,
  extractBwe,
  createAdaptState,
  decideAdaptation,
  stepDown,
  stepUp,
  effectiveSpatialLayer,
  initAdaptState,
  resetAdaptState,
} from '../downlinkAdapt.js';

const CFG = {
  intervalMs: 2000,
  downgradeLoss: 0.05,
  upgradeLoss: 0.01,
  downgradeWindows: 2,
  upgradeWindows: 4,
  cooldownMs: 10_000,
  bweRatio: 0.8,
};
// simulcast 三档能力。
const CAPS = { maxSpatial: 2, maxTemporal: 0 };

// 便捷驱动：维护累计计数，feed(dSent, dLost, bwe, now) 喂一个窗口。
function makeFeeder(state) {
  let sent = 0;
  let lost = 0;
  return (dSent, dLost, bweKbps, now) => {
    sent += dSent;
    lost += dLost;
    return decideAdaptation(
      state, { sent, lost, rttMs: 50 }, bweKbps, CFG, CAPS, now);
  };
}

function makeState(layer = 2) {
  const state = createAdaptState();
  state.current = { spatialLayer: layer, temporalLayer: undefined };
  return state;
}

// ---------- extractSample / extractBwe ----------

test('extractSample: 多条 outbound-rtp 求和，RTT 取携带项', () => {
  const s = extractSample([
    { type: 'outbound-rtp', packetCount: 100, packetsLost: 3 },
    { type: 'outbound-rtp', packetCount: 50, packetsLost: 2, roundTripTime: 0.06 },
    { type: 'inbound-rtp', packetsReceived: 999 },
  ]);
  assert.deepEqual(s, { sent: 150, lost: 5, rttMs: 0.06 });
});

// mediasoup 3.32 实际字段是 packetCount；packetsSent 仅作兼容回退。
test('extractSample: packetCount 缺省回退 packetsSent', () => {
  const s = extractSample([
    { type: 'outbound-rtp', packetsSent: 80, packetsLost: 1 },
  ]);
  assert.deepEqual(s, { sent: 80, lost: 1, rttMs: null });
});

test('extractSample: 无 outbound-rtp / 非数组返回 null', () => {
  assert.equal(extractSample([{ type: 'inbound-rtp' }]), null);
  assert.equal(extractSample(null), null);
});

// transport.getStats() 实际是 [transport 级对象] 单元素数组。
test('extractBwe: bps→kbps；数组/单对象均可；缺失或为 0 返回 null', () => {
  assert.equal(extractBwe([{ availableOutgoingBitrate: 1_800_000 }]), 1800);
  assert.equal(extractBwe({ availableOutgoingBitrate: 1_800_000 }), 1800);
  assert.equal(extractBwe([{ availableOutgoingBitrate: 0 }]), null);
  assert.equal(extractBwe([{}]), null);
  assert.equal(extractBwe(null), null);
});

// ---------- 状态机基础 ----------

test('decideAdaptation: 首轮只建差分基数', () => {
  const state = makeState();
  const feed = makeFeeder(state);
  const r = feed(100, 10, 1800, 0);
  assert.equal(r.action, 'hold');
  assert.equal(r.reason, 'first-sample');
  assert.equal(state.lastLossFraction, null);
});

test('decideAdaptation: Δsent=0 不除零', () => {
  const state = makeState();
  const feed = makeFeeder(state);
  feed(100, 0, 1800, 0);
  const r = feed(0, 0, 1800, 2000); // 无新包
  assert.equal(r.action, 'hold');
  assert.equal(r.reason, 'no-traffic');
});

test('decideAdaptation: 样本跨度 > 2×interval 清空窗口重采', () => {
  const state = makeState();
  const feed = makeFeeder(state);
  feed(100, 0, 1800, 0);
  const r = feed(100, 10, 1800, 10_000); // 跨度 10s > 4s
  assert.equal(r.reason, 'first-sample');
  assert.equal(state.highLossStreak, 0);
});

// ---------- 快降（丢包） ----------

test('decideAdaptation: 丢包≥5% 连续 2 窗口快降 1 阶并进冷却', () => {
  const state = makeState();
  const feed = makeFeeder(state);
  feed(100, 0, 1800, 0); // 建基数
  const r1 = feed(100, 10, 1800, 2000); // 10%，high=1
  assert.equal(r1.action, 'hold');
  const r2 = feed(100, 10, 1800, 4000); // high=2 → 降
  assert.equal(r2.action, 'down');
  assert.equal(r2.reason, 'loss');
  assert.equal(r2.target.spatialLayer, 1);
  assert.equal(state.cooldownUntil, 4000 + CFG.cooldownMs);
});

test('decideAdaptation: 底层（spatial 0）不再降', () => {
  const state = makeState(0);
  const feed = makeFeeder(state);
  feed(100, 0, null, 0);
  feed(100, 50, null, 2000);
  const r2 = feed(100, 50, null, 4000); // 连续高丢包到底层
  assert.equal(r2.action, 'hold');
  assert.equal(r2.reason, 'at-floor');
  assert.equal(state.current.spatialLayer, 0);
});

// ---------- 预降（带宽，可多级） ----------

test('decideAdaptation: bwe 塌方一次多阶直降到满足舒适线的最高层', () => {
  const state = makeState();
  const feed = makeFeeder(state);
  feed(100, 0, 1800, 0);
  // bwe=400 → floor=320；层码率 250/700/1800，最高满足的是层 0。
  const r1 = feed(100, 0, 400, 2000);
  assert.equal(r1.action, 'hold'); // bweLow=1
  const r2 = feed(100, 0, 400, 4000);
  assert.equal(r2.action, 'down');
  assert.equal(r2.reason, 'bwe');
  assert.equal(r2.target.spatialLayer, 0); // 2→0 一次多阶
});

test('decideAdaptation: 带宽只够 360p 时降到层 1', () => {
  const state = makeState();
  const feed = makeFeeder(state);
  feed(100, 0, 1800, 0);
  // bwe=1000 → floor=800；满足 ≤800 的最高层是 1（700）。
  feed(100, 0, 1000, 2000);
  const r = feed(100, 0, 1000, 4000);
  assert.equal(r.action, 'down');
  assert.equal(r.target.spatialLayer, 1);
});

// ---------- 升档 ----------

test('decideAdaptation: 升档需丢包≤1% 连续 4 窗口 + BWE 门 + 过冷却', () => {
  const state = makeState(0);
  state.cooldownUntil = 0;
  const feed = makeFeeder(state);
  feed(100, 0, 1800, 0); // 基数
  for (let i = 1; i <= 3; i++) {
    const r = feed(100, 1, 1800, i * 2000); // 1% ≤ 1%
    assert.equal(r.action, 'hold');
  }
  const r4 = feed(100, 1, 1800, 8000);
  assert.equal(r4.action, 'up');
  assert.equal(r4.reason, 'recovery');
  assert.equal(r4.target.spatialLayer, 1); // 一次只升一阶
});

test('decideAdaptation: BWE 不足不升（BWE 门拦截）', () => {
  const state = makeState(0);
  const feed = makeFeeder(state);
  feed(100, 0, null, 0);
  let r;
  for (let i = 1; i <= 4; i++) {
    // floor=400 < 层 1 舒适线 700 → BWE 门拦截。
    r = feed(100, 0, 500, i * 2000);
  }
  assert.equal(r.action, 'hold');
});

test('decideAdaptation: bwe=null 退回纯丢包分支（无 BWE 门）', () => {
  const state = makeState(0);
  const feed = makeFeeder(state);
  feed(100, 0, null, 0);
  let r;
  for (let i = 1; i <= 4; i++) {
    r = feed(100, 1, null, i * 2000);
  }
  assert.equal(r.action, 'up');
  assert.equal(r.target.spatialLayer, 1);
});

test('decideAdaptation: 冷却期内不升', () => {
  const state = makeState(1);
  state.cooldownUntil = 100_000;
  const feed = makeFeeder(state);
  feed(100, 0, 1800, 0);
  let r;
  for (let i = 1; i <= 6; i++) {
    r = feed(100, 0, 1800, i * 2000); // now 远小于 cooldownUntil
  }
  assert.equal(r.action, 'hold');
  assert.equal(state.current.spatialLayer, 1);
});

test('decideAdaptation: 不超 caps（maxSpatial=1 时顶层就是 1）', () => {
  const state = makeState();
  state.current = { spatialLayer: 1, temporalLayer: undefined };
  const caps = { maxSpatial: 1, maxTemporal: 0 };
  let sent = 0;
  let lost = 0;
  // 手动喂：bwe 极高 + 4 个零丢包窗口。
  const feedOnce = (now) => {
    sent += 100;
    return decideAdaptation(
      state, { sent, lost, rttMs: 1 }, 10_000, CFG, caps, now);
  };
  feedOnce(0);
  let r;
  for (let i = 1; i <= 4; i++) {
    r = feedOnce(i * 2000);
  }
  assert.equal(r.action, 'hold');
  assert.equal(state.current.spatialLayer, 1);
});

// ---------- 迟滞 ----------

test('decideAdaptation: 丢包 3% 处于迟滞带（<5% 且 >1%）→ 计数清零，hold', () => {
  const state = makeState();
  const feed = makeFeeder(state);
  feed(100, 0, 1800, 0);
  const r = feed(100, 3, 1800, 2000);
  assert.equal(r.action, 'hold');
  assert.equal(state.highLossStreak, 0);
  assert.equal(state.lowLossStreak, 0);
});

// ---------- SVC 阶梯 ----------

test('stepDown/stepUp: simulcast（maxTemporal=0）退化为 s±1', () => {
  const caps = { maxSpatial: 2, maxTemporal: 0 };
  assert.deepEqual(stepDown({ spatialLayer: 2 }, caps), { spatialLayer: 1, temporalLayer: undefined });
  assert.deepEqual(stepDown({ spatialLayer: 0 }, caps), { spatialLayer: 0 }); // 底层原地（spread 复制）
  assert.deepEqual(stepUp({ spatialLayer: 0 }, caps), { spatialLayer: 1, temporalLayer: undefined });
  assert.deepEqual(stepUp({ spatialLayer: 2 }, caps), { spatialLayer: 2 }); // 顶端原地
});

test('stepDown/stepUp: SVC 阶梯先砍 temporal，t=0 才降 s；升档反向', () => {
  const caps = { maxSpatial: 2, maxTemporal: 2 };
  // 降：S2T2 → S2T1 → S2T0 → S1T2 …（t 先砍，无关键帧等待）
  let layer = { spatialLayer: 2, temporalLayer: 2 };
  const downSeq = [];
  for (let i = 0; i < 5; i++) {
    layer = stepDown(layer, caps);
    downSeq.push([layer.spatialLayer, layer.temporalLayer ?? 0]);
  }
  assert.deepEqual(downSeq, [[2, 1], [2, 0], [1, 2], [1, 1], [1, 0]]);
  // 升：反向（先把 t 升满再升 s）。
  let up = { spatialLayer: 0, temporalLayer: 0 };
  const upSeq = [];
  for (let i = 0; i < 3; i++) {
    up = stepUp(up, caps);
    upSeq.push([up.spatialLayer, up.temporalLayer ?? 0]);
  }
  assert.deepEqual(upSeq, [[0, 1], [0, 2], [1, 0]]);
  // 顶端/底端原地。
  assert.deepEqual(stepUp({ spatialLayer: 2, temporalLayer: 2 }, caps),
    { spatialLayer: 2, temporalLayer: 2 });
  assert.deepEqual(stepDown({ spatialLayer: 0, temporalLayer: 0 }, caps),
    { spatialLayer: 0, temporalLayer: 0 });
});

// ---------- effectiveSpatialLayer / init / reset ----------

test('effectiveSpatialLayer: 固定档为用户硬上限，auto 取自适应目标', () => {
  const caps = { maxSpatial: 2, maxTemporal: 0 };
  assert.equal(effectiveSpatialLayer(1, { spatialLayer: 2 }, caps), 1);
  assert.equal(effectiveSpatialLayer('2', { spatialLayer: 0 }, caps), 2);
  assert.equal(effectiveSpatialLayer('auto', { spatialLayer: 1 }, caps), 1);
  assert.equal(effectiveSpatialLayer('auto', { spatialLayer: 9 }, caps), 2);
});

test('initAdaptState: 惰性创建并置满层；resetAdaptState 清空窗口', () => {
  const consumer = { appData: {} };
  const state = initAdaptState(consumer, CAPS);
  assert.equal(state.current.spatialLayer, 2);
  // 手动改档后重置：current 置空，由下次轮询按 caps 重新 init。
  resetAdaptState(consumer);
  assert.equal(consumer.appData.adapt.current, null);
  assert.equal(consumer.appData.adapt.highLossStreak, 0);
  const again = initAdaptState(consumer, CAPS);
  assert.equal(again.current.spatialLayer, 2);
  // 带 caps 的 reset 直接置满层。
  resetAdaptState(consumer, CAPS);
  assert.equal(consumer.appData.adapt.current.spatialLayer, 2);
});

// ---------- BWE 僵死逃逸 ----------

// 带僵死检测配置的 CFG。
const STALE_CFG = { ...CFG, bweStaleWindows: 5, bweStaleEpsKbps: 50 };

// 僵死序列驱动：bwe 恒定 1400（< 升 720p 的门 1800/0.8=2250），丢包恒 0，
// 步进 2000ms；返回每步结果数组。
function driveStalled(state, windows) {
  const res = [];
  let sent = 0;
  let now = 0;
  for (let i = 0; i < windows; i++) {
    sent += 100;
    now += 2000;
    res.push(decideAdaptation(state, { sent, lost: 0, rttMs: 50 }, 1400, STALE_CFG, CAPS, now));
  }
  return res;
}

test('bwe 僵死达到阈值后升档门失效（丢包干净即可升）', () => {
  const state = makeState(1); // 360p，cooldownUntil 默认 0（已过冷却）
  const res = driveStalled(state, STALE_CFG.bweStaleWindows + 1);
  // 首帧只建差分基数不计数；第 5 窗 streak=4 < 5，BWE 门拦截（floor=1120 < 1800）。
  assert.equal(res[STALE_CFG.bweStaleWindows - 1].action, 'hold');
  // 第 6 窗 streak 达到 bweStaleWindows → 升档。
  assert.equal(res[STALE_CFG.bweStaleWindows].action, 'up');
  assert.equal(res[STALE_CFG.bweStaleWindows].reason, 'recovery');
  assert.equal(res[STALE_CFG.bweStaleWindows].target.spatialLayer, 2);
});

test('bwe 未达僵死阈值时升档门仍拦截', () => {
  const state = makeState(1);
  // 只喂 4 窗口（streak=4 < 5），且丢包窗口数已够（4 窗 0 丢包）。
  const res = driveStalled(state, 4);
  for (const r of res) assert.equal(r.action, 'hold');
  assert.equal(state.current.spatialLayer, 1);
});

test('bwe 有变化则僵死计数清零', () => {
  const state = makeState(1);
  // 交替小幅变化（> eps），连续喂 8 窗口，永不僵死。
  let sent = 0;
  let now = 0;
  for (let i = 0; i < 8; i++) {
    sent += 100;
    now += 2000;
    const bwe = 1400 + (i % 2 === 0 ? 0 : 100); // Δ=100 > eps=50
    const r = decideAdaptation(state, { sent, lost: 0, rttMs: 50 }, bwe, STALE_CFG, CAPS, now);
    assert.equal(r.action, 'hold');
  }
  assert.equal(state.bweUnchangedStreak, 0);
});

test('bwe 恰好 ≤ eps 计为无变化（边界）', () => {
  const state = makeState(1);
  // Δ=50 == eps → 计无变化；喂满阈值+基数帧后升档。
  let sent = 0;
  let now = 0;
  let last = null;
  for (let i = 0; i < STALE_CFG.bweStaleWindows + 1; i++) {
    sent += 100;
    now += 2000;
    const bwe = 1400 + (i % 2 === 0 ? 0 : 50);
    last = decideAdaptation(state, { sent, lost: 0, rttMs: 50 }, bwe, STALE_CFG, CAPS, now);
  }
  assert.equal(last.action, 'up');
});

test('bwe 僵死时预降分支同时失效（冻结低位不触发 bwe 预降）', () => {
  const state = makeState(1);
  // 预置僵死计数（差一即达阈值），使第 1 窗即判僵死；否则 bwe=600 的预降会
  // 先于僵死判定触发（bweLowStreak 到 2 即降），测不到豁免。
  // bwe 恒定 600 → floor=480 < 360p 舒适线 700，若无僵死豁免将预降 0。
  state.bweUnchangedStreak = STALE_CFG.bweStaleWindows - 1;
  state.prevBweKbps = 600;
  state.lastBweKbps = 600;
  const res = [];
  let sent = 0;
  let now = 0;
  for (let i = 0; i < 6; i++) {
    sent += 100;
    now += 2000;
    res.push(decideAdaptation(state, { sent, lost: 0, rttMs: 50 }, 600, STALE_CFG, CAPS, now));
  }
  // 丢包 0 ≤1% 且僵死后升档门失效 → 升 720p，全程不得出现 bwe 预降。
  assert.ok(res.some((r) => r.action === 'up'));
  assert.ok(res.every((r) => r.action !== 'down'));
  assert.equal(state.current.spatialLayer, 2);
});

test('bwe 为 null（无 TWCC）时僵死检测不生效、不抛异常', () => {
  const state = makeState(1);
  const res = [];
  let sent = 0;
  let now = 0;
  for (let i = 0; i < 8; i++) {
    sent += 100;
    now += 2000;
    res.push(decideAdaptation(state, { sent, lost: 0, rttMs: 50 }, null, STALE_CFG, CAPS, now));
  }
  assert.equal(state.bweUnchangedStreak, 0);
  // 纯丢包分支：丢包干净连续 upgradeWindows 窗后升档；此后冷却期一直 hold，
  // 因此断言“出现过升档”而非最后一窗。
  assert.ok(res.some((r) => r.action === 'up'));
  assert.equal(state.current.spatialLayer, 2);
});
