import test from 'node:test';
import assert from 'node:assert/strict';

import { handleCommonRequest } from '../handler.js';

function fakeConsumer({ id = 'c1', producerId = 'p1' } = {}) {
  return {
    id,
    producerId,
    kind: 'video',
    closed: false,
    appData: { streamType: 'auto' },
    preferredCalls: [],
    async setPreferredLayers(layers) {
      this.preferredCalls.push(layers);
      this.lastPreferred = layers;
    },
    priorities: [],
    async setPriority(p) {
      this.priorities.push(p);
    },
  };
}

function fakePeer(consumers) {
  return { consumers: new Map(consumers.map((c) => [c.id, c])) };
}

async function request(peer, data) {
  return handleCommonRequest({ room: null, peer, method: 'setStreamType', data });
}

test('setStreamType: 所有端统一按 consumerId 改档', async () => {
  const c = fakeConsumer();
  const out = await request(fakePeer([c]), { consumerId: 'c1', streamType: '1' });
  assert.equal(out.spatialLayer, 1);
  assert.deepEqual(c.lastPreferred, { spatialLayer: 1 });
  assert.equal(c.appData.streamType, 1);
});

test('setStreamType: priority=2、取消聚焦回 1', async () => {
  const c = fakeConsumer();
  const peer = fakePeer([c]);
  await request(peer, { consumerId: 'c1', priority: 2 });
  await request(peer, { consumerId: 'c1', priority: 1 });
  assert.deepEqual(c.priorities, [2, 1]);
  assert.equal(c.preferredCalls.length, 0);
});

test('setStreamType: 未知 consumerId 与非法档位报错', async () => {
  const peer = fakePeer([fakeConsumer()]);
  await assert.rejects(
    () => request(peer, { consumerId: 'nope', streamType: '1' }),
    /unknown consumerId/);
  await assert.rejects(
    () => request(peer, { consumerId: 'c1', streamType: '720p' }),
    /streamType/);
});

test('setStreamType: 改档重置自适应状态', async () => {
  const c = fakeConsumer();
  c.appData.adapt = {
    current: { spatialLayer: 1, temporalLayer: undefined },
    highLossStreak: 1, lowLossStreak: 0, bweLowStreak: 2,
    cooldownUntil: 456, lastLossFraction: 0.07, lastBweKbps: 200,
  };
  await request(fakePeer([c]), { consumerId: 'c1', streamType: '0' });
  assert.equal(c.appData.adapt.current, null);
  assert.equal(c.appData.adapt.bweLowStreak, 0);
  assert.equal(c.appData.adapt.cooldownUntil, 0);
});
