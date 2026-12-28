// 按需推流（方案 2）状态管理：跟踪每个 producer 的活跃订阅者集合，
// 在 0 → 1 时立即通知发布端开启发流，在 1 → 0 经过防抖窗口后通知发布端待机。
//
// 协议通知：
//   { event: 'producerDemand', data: { producerId, active, consumers } }
//
// 状态保存在 producer.appData.demand 上，随 producer 销毁同步清理定时器。
import { logger } from './logger.js';

function getState(producer) {
  return producer?.appData?.demand ?? null;
}

function sendDemand(state, active) {
  const { ownerPeer, producer, consumers } = state;
  if (!ownerPeer || producer.closed) {
    return;
  }
  state.active = active;
  logger.info(
    `[demand] peer=${ownerPeer.name} producer=${producer.id} kind=${producer.kind} ` +
    `active=${active} consumers=${consumers.size}`,
  );
  ownerPeer.send({
    event: 'producerDemand',
    data: {
      producerId: producer.id,
      active,
      consumers: consumers.size,
    },
  });
}

// 为新创建的 producer 初始化按需推流状态（默认无订阅者，active=false）。
export function initProducerDemand(ownerPeer, producer, { idleDelayMs = 5000 } = {}) {
  const state = {
    ownerPeer,
    producer,
    consumers: new Set(),
    active: false,
    idleDelayMs: Math.max(0, Number(idleDelayMs) || 0),
    idleTimer: null,
  };
  producer.appData.demand = state;
  return state;
}

// 登记一个 consumer 订阅了该 producer：取消待机定时器，0 → 1 时立即激活。
export function addConsumerDemand(producer, consumerId) {
  const state = getState(producer);
  if (!state || producer.closed) {
    return;
  }
  state.consumers.add(consumerId);
  if (state.idleTimer) {
    clearTimeout(state.idleTimer);
    state.idleTimer = null;
  }
  if (!state.active) {
    sendDemand(state, true);
  }
}

// 移除一个已关闭的 consumer：若订阅数归零则按防抖延迟通知停推。
export function removeConsumerDemand(producer, consumerId) {
  const state = getState(producer);
  if (!state || !state.consumers.delete(consumerId)) {
    return;
  }
  if (state.consumers.size > 0 || !state.active || producer.closed) {
    return;
  }
  if (state.idleDelayMs === 0) {
    sendDemand(state, false);
    return;
  }
  if (state.idleTimer) {
    clearTimeout(state.idleTimer);
  }
  state.idleTimer = setTimeout(() => {
    state.idleTimer = null;
    if (!producer.closed && state.consumers.size === 0 && state.active) {
      sendDemand(state, false);
    }
  }, state.idleDelayMs);
  state.idleTimer.unref?.();
}

// producer 关闭时清理挂起的防抖定时器与引用。
export function cleanupProducerDemand(producer) {
  const state = getState(producer);
  if (!state) {
    return;
  }
  if (state.idleTimer) {
    clearTimeout(state.idleTimer);
    state.idleTimer = null;
  }
  state.consumers.clear();
  state.active = false;
}

export function getProducerDemandSnapshot(producer) {
  const state = getState(producer);
  if (!state) {
    return { active: false, consumers: 0 };
  }
  return {
    active: state.active,
    consumers: state.consumers.size,
  };
}
