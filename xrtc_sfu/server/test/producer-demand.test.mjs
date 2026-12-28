import test from 'node:test';
import assert from 'node:assert/strict';

import {
  initProducerDemand,
  addConsumerDemand,
  removeConsumerDemand,
  cleanupProducerDemand,
  getProducerDemandSnapshot,
} from '../producerDemand.js';

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

function fakePeer(name = 'pub1') {
  const sent = [];
  return {
    name,
    sent,
    send(msg) {
      sent.push(msg);
    },
  };
}

function fakeProducer(id = 'prod-1', kind = 'video') {
  return {
    id,
    kind,
    closed: false,
    appData: {},
  };
}

test('producerDemand: 初始待机，0→1 立即激活，1→2 不重复发', () => {
  const peer = fakePeer();
  const producer = fakeProducer();
  initProducerDemand(peer, producer, { idleDelayMs: 50 });

  assert.deepEqual(getProducerDemandSnapshot(producer), { active: false, consumers: 0 });
  assert.equal(peer.sent.length, 0);

  addConsumerDemand(producer, 'c1');
  assert.deepEqual(getProducerDemandSnapshot(producer), { active: true, consumers: 1 });
  assert.equal(peer.sent.length, 1);
  assert.deepEqual(peer.sent[0], {
    event: 'producerDemand',
    data: { producerId: 'prod-1', active: true, consumers: 1 },
  });

  // 第二个订阅者加入，不重复发 active=true
  addConsumerDemand(producer, 'c2');
  assert.deepEqual(getProducerDemandSnapshot(producer), { active: true, consumers: 2 });
  assert.equal(peer.sent.length, 1);

  // 移除其中一个，仍有订阅者，不停推
  removeConsumerDemand(producer, 'c1');
  assert.deepEqual(getProducerDemandSnapshot(producer), { active: true, consumers: 1 });
  assert.equal(peer.sent.length, 1);

  cleanupProducerDemand(producer);
});

test('producerDemand: 最后一个退订经防抖延迟后发 active=false', async () => {
  const peer = fakePeer();
  const producer = fakeProducer();
  initProducerDemand(peer, producer, { idleDelayMs: 60 });

  addConsumerDemand(producer, 'c1');
  removeConsumerDemand(producer, 'c1');
  // 延迟未到前仍保持 active=true
  assert.equal(peer.sent.length, 1);
  assert.equal(getProducerDemandSnapshot(producer).active, true);

  await sleep(100);
  assert.equal(peer.sent.length, 2);
  assert.deepEqual(peer.sent[1], {
    event: 'producerDemand',
    data: { producerId: 'prod-1', active: false, consumers: 0 },
  });
  assert.deepEqual(getProducerDemandSnapshot(producer), { active: false, consumers: 0 });
});

test('producerDemand: 防抖窗口内重新订阅取消停推，不误发 false', async () => {
  const peer = fakePeer();
  const producer = fakeProducer();
  initProducerDemand(peer, producer, { idleDelayMs: 80 });

  addConsumerDemand(producer, 'c1');
  removeConsumerDemand(producer, 'c1');
  await sleep(25);
  addConsumerDemand(producer, 'c2');
  await sleep(90);

  assert.equal(peer.sent.length, 1);
  assert.deepEqual(getProducerDemandSnapshot(producer), { active: true, consumers: 1 });
  cleanupProducerDemand(producer);
});

test('producerDemand: idleDelayMs=0 立即发 active=false', () => {
  const peer = fakePeer();
  const producer = fakeProducer();
  initProducerDemand(peer, producer, { idleDelayMs: 0 });

  addConsumerDemand(producer, 'c1');
  removeConsumerDemand(producer, 'c1');
  assert.equal(peer.sent.length, 2);
  assert.deepEqual(peer.sent[1], {
    event: 'producerDemand',
    data: { producerId: 'prod-1', active: false, consumers: 0 },
  });
});

test('producerDemand: producer 关闭清理挂起定时器，不再推送通知', async () => {
  const peer = fakePeer();
  const producer = fakeProducer();
  initProducerDemand(peer, producer, { idleDelayMs: 50 });

  addConsumerDemand(producer, 'c1');
  removeConsumerDemand(producer, 'c1');
  producer.closed = true;
  cleanupProducerDemand(producer);

  await sleep(80);
  assert.equal(peer.sent.length, 1);
});
