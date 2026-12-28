// 下行弱网自动升降档（downlink-weak-network-auto-layer 计划）：
// 周期性轮询 auto 档 video consumer，按混合策略（丢包快降 + BWE 预降，
// 双信号许可慢升）调 setPreferredLayers 压/抬转发层上限。
//
// 分层：
//   纯决策层（extractSample/extractBwe/createAdaptState/decideAdaptation/
//   stepDown/stepUp/effectiveSpatialLayer）无 IO，可直接单测；
//   轮询壳（initAdaptState/resetAdaptState/runDownlinkAdaptation）是薄 IO，
//   不含定时器，测试直接驱动函数、手动推进 now。
//
// SVC 预留：决策目标与阶梯均按 {spatialLayer, temporalLayer} 二元组设计，
// caps = {maxSpatial, maxTemporal}；首版（纯 simulcast）temporal 恒 0/undefined，
// SVC（VP8 L1T3）落地时只改阶梯与 caps 来源，状态机与决策框架不改。

import { logger } from './logger.js';
import { MAX_SPATIAL_LAYER, LAYER_BITRATES_KBPS } from './streamType.js';
import { producerLayers } from './room.js';

// ---------- 样本提取 ----------

// consumer.getStats()（outbound-rtp 数组）→ {sent, lost, rttMs}。
// 数组中可能有多条流（simulcast 每 spatial 一条 + RTX），sent/lost 全部求和；
// RTT 取任意一条携带 roundTripTime 的条目。无 outbound-rtp 返回 null。
// 注意 mediasoup 3.32 发送方向计数字段是 packetCount（不是 packetsSent）。
export function extractSample(statsArray) {
  if (!Array.isArray(statsArray)) {
    return null;
  }
  let sent = 0;
  let lost = 0;
  let rttMs = null;
  for (const s of statsArray) {
    if (s?.type !== 'outbound-rtp') {
      continue;
    }
    sent += s.packetCount ?? s.packetsSent ?? 0;
    lost += s.packetsLost ?? 0;
    if (rttMs == null && typeof s.roundTripTime === 'number') {
      rttMs = s.roundTripTime;
    }
  }
  if (sent === 0 && lost === 0) {
    return null;
  }
  return { sent, lost, rttMs };
}

// transport.getStats()（[transport 级对象] 单元素数组）→ 下行可用带宽 kbps。
// availableOutgoingBitrate 仅在协商了 transport-cc（发送端 BWE）时存在；
// 缺失或为 0（如 XRTC_DISABLE_TWCC=1 或未开 enableBwe）返回 null，
// 决策自动退回纯丢包分支。
export function extractBwe(transportStats) {
  const arr = Array.isArray(transportStats) ? transportStats : [transportStats];
  const entry = arr.find((s) => typeof s?.availableOutgoingBitrate === 'number');
  const bps = entry?.availableOutgoingBitrate;
  return typeof bps === 'number' && bps > 0 ? bps / 1000 : null;
}

// ---------- 状态机 ----------

export function createAdaptState() {
  return {
    current: null,        // {spatialLayer, temporalLayer}；null = 待 init
    prevSent: null,       // 上次样本 packetsSent（差分基数）
    prevLost: null,
    prevSampleAt: null,
    highLossStreak: 0,    // 丢包 ≥ downgradeLoss 连续窗口数
    lowLossStreak: 0,     // 丢包 ≤ upgradeLoss 连续窗口数
    bweLowStreak: 0,      // bwe×bweRatio 低于当前层舒适线连续窗口数
    cooldownUntil: 0,
    lastLossFraction: null,
    lastBweKbps: null,
    prevBweKbps: null,        // 上次轮询 bwe（僵死检测差分基数）
    bweUnchangedStreak: 0,    // |Δbwe| ≤ bweStaleEpsKbps 的连续窗口数
  };
}

// 决策：输入上一状态与本轮样本，输出动作与目标层。
// 返回 { state, action: 'down'|'up'|'hold', target, reason }。
// bweKbps 允许 null（无 TWCC 时退回纯丢包策略）。
export function decideAdaptation(prev, sample, bweKbps, cfg, caps, now) {
  const state = prev; // 原地更新（状态即 appData.adapt 引用的对象）
  state.lastBweKbps = bweKbps;

  // BWE 僵死检测：连续 bweStaleWindows 个窗口 |Δbwe| ≤ bweStaleEpsKbps 判为僵死。
  // 背景：mediasoup 3.32 的 GoogCC 在丢包事件后可能把 availableOutgoingBitrate
  // 冻结在低位数分钟（hold/平均丢包抑制机制），此时 BWE 门会无限期挡住升档；
  // 僵死后升档门失效，改信丢包信号（快降分支不受影响，误判立刻能打回来）。
  if (bweKbps != null && state.prevBweKbps != null) {
    state.bweUnchangedStreak = Math.abs(bweKbps - state.prevBweKbps) <= cfg.bweStaleEpsKbps
      ? state.bweUnchangedStreak + 1 : 0;
  } else {
    state.bweUnchangedStreak = 0;
  }
  const bweStalled = bweKbps != null && state.bweUnchangedStreak >= cfg.bweStaleWindows;
  state.prevBweKbps = bweKbps;

  const hold = (reason) => ({ state, action: 'hold', target: state.current, reason });
  const current = state.current;
  if (!current) {
    return hold('uninitialized');
  }

  // 样本时间跨度超过 2×intervalMs（暂停/空闲后）清空窗口重采，避免陈旧
  // 差分造成虚假丢包率。
  if (state.prevSampleAt != null && now - state.prevSampleAt > 2 * cfg.intervalMs) {
    state.prevSent = null;
    state.prevLost = null;
    state.highLossStreak = 0;
    state.lowLossStreak = 0;
    state.bweLowStreak = 0;
  }
  state.prevSampleAt = now;

  let lossFraction = null;
  if (state.prevSent != null) {
    const dSent = sample.sent - state.prevSent;
    const dLost = sample.lost - state.prevLost;
    state.prevSent = sample.sent;
    state.prevLost = sample.lost;
    if (dSent <= 0) {
      // Δsent=0：无新流量（全丢或暂停边缘），不除零、不判丢包率。
      return hold('no-traffic');
    }
    lossFraction = Math.max(0, dLost) / dSent;
    state.lastLossFraction = lossFraction;
  } else {
    // 首轮只建立差分基数。
    state.prevSent = sample.sent;
    state.prevLost = sample.lost;
    return hold('first-sample');
  }

  // 丢包窗口计数（迟滞：≥5% 计 high，≤1% 计 low，中间区清零两侧）。
  state.highLossStreak = lossFraction >= cfg.downgradeLoss
    ? state.highLossStreak + 1 : 0;
  state.lowLossStreak = lossFraction <= cfg.upgradeLoss
    ? state.lowLossStreak + 1 : 0;

  // BWE 预降计数：bwe×ratio 低于当前层舒适线。bwe 无效时不计数（纯丢包）。
  const bweFloor = bweKbps != null ? bweKbps * cfg.bweRatio : null;
  const layerBitrate = LAYER_BITRATES_KBPS[current.spatialLayer] ?? 0;
  state.bweLowStreak = (bweFloor != null && bweFloor < layerBitrate)
    ? state.bweLowStreak + 1 : 0;

  // 快降（丢包）：连续 downgradeWindows 个窗口 ≥5% → 降 1 阶。
  if (state.highLossStreak >= cfg.downgradeWindows) {
    state.highLossStreak = 0;
    state.lowLossStreak = 0;
    state.bweLowStreak = 0;
    state.cooldownUntil = now + cfg.cooldownMs;
    const target = stepDown(current, caps);
    if (target.spatialLayer !== current.spatialLayer ||
        (target.temporalLayer ?? 0) !== (current.temporalLayer ?? 0)) {
      state.current = target;
      return { state, action: 'down', target: state.current, reason: 'loss' };
    }
    return hold('at-floor');
  }

  // 预降（带宽）：bwe×ratio 连续 2 窗口低于当前层舒适线 → 降到「最高满足
  // LAYER_BITRATES[层] ≤ bweFloor 的层」，带宽塌方时一次多阶，避免逐级蜗牛降。
  // BWE 僵死时不作数（冻结在低位的估计不可信，避免与升档逃逸打架）。
  if (state.bweLowStreak >= cfg.downgradeWindows && bweFloor != null && !bweStalled) {
    let targetS = 0;
    for (let l = 0; l < LAYER_BITRATES_KBPS.length; l++) {
      if (LAYER_BITRATES_KBPS[l] <= bweFloor) {
        targetS = l;
      }
    }
    targetS = Math.min(targetS, caps.maxSpatial);
    if (targetS < current.spatialLayer) {
      state.highLossStreak = 0;
      state.lowLossStreak = 0;
      state.bweLowStreak = 0;
      state.cooldownUntil = now + cfg.cooldownMs;
      state.current = { spatialLayer: targetS, temporalLayer: undefined };
      return { state, action: 'down', target: state.current, reason: 'bwe' };
    }
    state.bweLowStreak = 0;
  }

  // 升档（双信号许可，一次一阶）：丢包 ≤1% 连续 upgradeWindows 窗口 +
  // 过冷却 + BWE 门（bwe 无效时退回只看丢包窗口；BWE 僵死时门失效）。
  if (state.lowLossStreak >= cfg.upgradeWindows && now >= state.cooldownUntil) {
    const next = stepUp(current, caps);
    if (next.spatialLayer !== current.spatialLayer ||
        (next.temporalLayer ?? 0) !== (current.temporalLayer ?? 0)) {
      const nextBitrate = LAYER_BITRATES_KBPS[next.spatialLayer] ?? 0;
      if (bweFloor == null || bweFloor >= nextBitrate || bweStalled) {
        state.lowLossStreak = 0;
        state.current = next;
        return { state, action: 'up', target: state.current, reason: 'recovery' };
      }
    }
  }

  return hold(state.lowLossStreak > 0 ? 'stable' : 'watch');
}

// ---------- SVC 阶梯（首版只走 spatial 轴） ----------

// 阶梯从高到低：S{max}T{maxT} → … → S{max}T0 → S{max-1}T{maxT} → … → S0T0。
// ladderIndex 顶端 = 0，底层 = 最大索引；降档索引 +1，升档索引 -1。
// 降档先砍 temporal（无关键帧等待、画面尺寸不变），t 砍到 0 才降 s；
// 升档反向。simulcast（maxTemporal=0）自然退化为 s±1。
function ladderIndex(layer, caps) {
  const s = layer.spatialLayer;
  const t = layer.temporalLayer ?? 0;
  return (caps.maxSpatial - s) * (caps.maxTemporal + 1) +
    (caps.maxTemporal - t);
}

function ladderAt(index, caps) {
  const perS = caps.maxTemporal + 1;
  const s = caps.maxSpatial - Math.floor(index / perS);
  const t = caps.maxTemporal - (index % perS);
  return { spatialLayer: s, temporalLayer: t === 0 ? undefined : t };
}

export function stepDown(layer, caps) {
  const idx = ladderIndex(layer, caps);
  const last = (caps.maxSpatial + 1) * (caps.maxTemporal + 1) - 1;
  return idx >= last ? { ...layer } : ladderAt(idx + 1, caps);
}

export function stepUp(layer, caps) {
  const idx = ladderIndex(layer, caps);
  return idx <= 0 ? { ...layer } : ladderAt(idx - 1, caps);
}

// 合成最终 setPreferredLayers 的 spatialLayer：固定档（0/1/2）为用户硬上限，
// 自适应不触碰；auto 档取自适应目标（封顶 caps.maxSpatial）。
export function effectiveSpatialLayer(streamType, adaptiveLayer, caps) {
  if (streamType !== 'auto') {
    return Math.min(Number(streamType), MAX_SPATIAL_LAYER);
  }
  return Math.min(adaptiveLayer?.spatialLayer ?? caps.maxSpatial, caps.maxSpatial);
}

// ---------- 轮询壳（薄 IO，不含定时器） ----------

// 惰性初始化：首遇 auto consumer（或 reset 后）把 current 置为阶梯顶端。
export function initAdaptState(consumer, caps) {
  let state = consumer.appData.adapt;
  if (!state) {
    state = createAdaptState();
    consumer.appData.adapt = state;
  }
  if (!state.current) {
    state.current = ladderAt(0, caps);
  }
  return state;
}

// 手动改档后调用：清空样本窗口与连击计数，让决策从满层重新开始。
// caps 可省略（handler 里不易拿到 producer 层数时），此时 current=null，
// 由下一轮轮询的 initAdaptState 按 caps 补齐。
export function resetAdaptState(consumer, caps = null) {
  const state = createAdaptState();
  if (caps) {
    state.current = ladderAt(0, caps);
  }
  consumer.appData.adapt = state;
  return state;
}

// 在房间内（含其他 Peer）按 producerId 反查 producer（仿 cppHandler 模式）。
function findProducer(room, producerId) {
  for (const p of room.peers.values()) {
    const producer = p.producers.get(producerId);
    if (producer && !producer.closed) {
      return producer;
    }
  }
  return null;
}

// 输出 /debug/adapt 用的单 consumer 快照。
function adaptSnapshot(consumer) {
  const state = consumer.appData?.adapt ?? createAdaptState();
  return {
    consumerId: consumer.id,
    producerId: consumer.producerId,
    streamType: consumer.appData?.streamType ?? 'auto',
    currentLayer: state.current,
    lastLossFraction: state.lastLossFraction,
    lastBweKbps: state.lastBweKbps,
    cooldownUntil: state.cooldownUntil,
    paused: consumer.paused ?? false,
    producerPaused: consumer.producerPaused ?? false,
  };
}

// 供 index.js 的 /debug/adapt：manager 全量 consumer 的自适应状态。
export function collectAdaptSnapshots(manager) {
  const out = [];
  for (const room of manager.rooms.values()) {
    for (const peer of room.peers.values()) {
      for (const consumer of peer.consumers.values()) {
        if (consumer.appData?.adapt) {
          out.push({ peer: peer.name, ...adaptSnapshot(consumer) });
        }
      }
    }
  }
  return out;
}

// 一轮自适应：遍历全部房间的全部 consumer，单 consumer 失败不中断本轮。
// 跳过条件（任一）：closed / 非 video / paused 或 producerPaused（清空样本
// 窗口）/ streamType 非 auto / producer 反查失败 / 无 transportId。
export async function runDownlinkAdaptation(manager, cfg, now = Date.now()) {
  // 同 Peer 的多路 video consumer 共享同一接收 transport，单轮内缓存 BWE 避免重复 IPC。
  const bweCache = new Map();
  for (const room of manager.rooms.values()) {
    for (const peer of room.peers.values()) {
      for (const consumer of peer.consumers.values()) {
        try {
          await adaptOne(room, peer, consumer, cfg, now, bweCache);
        } catch (err) {
          logger.error(
            `[downlink-adapt] consumer=${consumer.id} failed:`, err.message);
        }
      }
    }
  }
}

async function adaptOne(room, peer, consumer, cfg, now, bweCache) {
  if (consumer.closed || consumer.kind !== 'video') {
    return;
  }
  // 暂停即清空样本窗口：resume 后首样本重建差分基数，陈旧差分不污染丢包率。
  if (consumer.paused || consumer.producerPaused) {
    if (consumer.appData?.adapt) {
      consumer.appData.adapt.prevSent = null;
      consumer.appData.adapt.prevLost = null;
      consumer.appData.adapt.prevSampleAt = null;
      consumer.appData.adapt.highLossStreak = 0;
      consumer.appData.adapt.lowLossStreak = 0;
      consumer.appData.adapt.bweLowStreak = 0;
    }
    return;
  }
  // 只有 auto 档参与自适应；固定档（0/1/2）保持用户所选上限。
  if (consumer.appData?.streamType !== 'auto') {
    return;
  }
  const producer = findProducer(room, consumer.producerId);
  if (!producer) {
    return;
  }
  // 升档上限：不超出发布方实际层数（两层 simulcast/单流天然安全）。
  const caps = {
    maxSpatial: Math.min(MAX_SPATIAL_LAYER, producerLayers(producer) - 1),
    maxTemporal: 0, // SVC 预留：首版恒 0，未来从 scalabilityMode T 值解析
  };
  const state = initAdaptState(consumer, caps);

  const statsArray = await consumer.getStats();
  const sample = extractSample(statsArray);
  if (!sample) {
    return;
  }
  let bweKbps = null;
  const transportId = consumer.appData?.transportId;
  const transport = peer.transports.get(transportId);
  if (transport && !transport.closed) {
    if (bweCache && bweCache.has(transportId)) {
      bweKbps = bweCache.get(transportId);
    } else {
      bweKbps = extractBwe(await transport.getStats());
      bweCache?.set(transportId, bweKbps);
    }
  }

  const { action, target, reason } =
    decideAdaptation(state, sample, bweKbps, cfg, caps, now);
  if (action === 'hold') {
    return;
  }
  const spatialLayer =
    effectiveSpatialLayer(consumer.appData.streamType, target, caps);
  await consumer.setPreferredLayers({ spatialLayer });
  logger.info(
    `[downlink-adapt] ${action} peer=${peer.name} producer=${consumer.producerId} ` +
    `layer=${spatialLayer} ` +
    `loss=${state.lastLossFraction == null ? 'n/a' : `${(state.lastLossFraction * 100).toFixed(1)}%`} ` +
    `bwe=${bweKbps == null ? 'n/a' : `${bweKbps.toFixed(0)}kbps`} reason=${reason}`);
}
