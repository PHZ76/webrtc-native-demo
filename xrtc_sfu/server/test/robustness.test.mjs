import test from 'node:test';
import assert from 'node:assert/strict';

import { RoomManager } from '../room.js';
import { verifyToken, signToken } from '../auth.js';
import {
  handleCppPublish,
  handleCppSubscribe,
  handleCppSubscribeAnswer,
  cleanupPeerCppState,
} from '../cppHandler.js';

function makeMockWs({ throwOnSend = false } = {}) {
  const sent = [];
  return {
    readyState: 1,
    sent,
    send(payload) {
      if (throwOnSend) {
        throw new Error('simulated socket error');
      }
      sent.push(JSON.parse(payload));
    },
  };
}

function makeMockRouter(onCreateTransport = null) {
  const listeners = new Map();
  let transportSeq = 0;
  return {
    closed: false,
    rtpCapabilities: {
      codecs: [
        {
          kind: 'audio',
          mimeType: 'audio/opus',
          preferredPayloadType: 111,
          clockRate: 48000,
          channels: 2,
          rtcpFeedback: [{ type: 'transport-cc' }],
        },
      ],
      headerExtensions: [
        {
          kind: 'audio',
          uri: 'http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01',
          preferredId: 3,
        },
      ],
    },
    on(ev, fn) {
      if (!listeners.has(ev)) listeners.set(ev, []);
      listeners.get(ev).push(fn);
    },
    emit(ev, ...args) {
      for (const fn of listeners.get(ev) ?? []) fn(...args);
    },
    canConsume() {
      return true;
    },
    async createWebRtcTransport(opts) {
      if (onCreateTransport) {
        return onCreateTransport(++transportSeq, opts);
      }
      const id = `t-${++transportSeq}`;
      const tListeners = new Map();
      let consumerSeq = 0;
      const transport = {
        id,
        closed: false,
        iceParameters: { usernameFragment: 'ufrag', password: 'pwd' },
        iceCandidates: [{
          foundation: 'f1', protocol: 'udp', priority: 1,
          address: '127.0.0.1', port: 40000 + transportSeq, type: 'host',
        }],
        dtlsParameters: {
          fingerprints: [{ algorithm: 'sha-256', value: 'AA:BB' }],
        },
        sctpParameters: { port: 5000, maxMessageSize: 262144 },
        on(ev, fn) {
          if (!tListeners.has(ev)) tListeners.set(ev, []);
          tListeners.get(ev).push(fn);
        },
        async connect() {},
        async produce() {
          throw new Error('simulated produce failure');
        },
        async consume({ producerId, appData }) {
          await new Promise((r) => setTimeout(r, 20));
          const cid = `c-${++consumerSeq}`;
          return {
            id: cid,
            producerId,
            kind: 'audio',
            closed: false,
            paused: true,
            appData,
            rtpParameters: {
              codecs: [{
                mimeType: 'audio/opus',
                payloadType: 111,
                clockRate: 48000,
                channels: 2,
                rtcpFeedback: [{ type: 'transport-cc' }],
              }],
              headerExtensions: [{
                uri: 'http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01',
                id: 3,
              }],
              encodings: [{ ssrc: 10001 }],
              rtcp: { cname: 'ms' },
            },
            on() {},
            close() { this.closed = true; },
          };
        },
        close() {
          this.closed = true;
        },
      };
      return transport;
    },
    close() {
      this.closed = true;
    },
  };
}

const SAMPLE_AUDIO_OFFER = [
  'v=0',
  'o=- 0 1 IN IP4 0.0.0.0',
  's=-',
  't=0 0',
  'a=group:BUNDLE 0',
  'm=audio 9 UDP/TLS/RTP/SAVPF 111',
  'c=IN IP4 0.0.0.0',
  'a=ice-ufrag:u1',
  'a=ice-pwd:p1234567890123456789012',
  'a=fingerprint:sha-256 00:11:22:33',
  'a=setup:actpass',
  'a=mid:0',
  'a=sendonly',
  'a=rtcp-mux',
  'a=rtpmap:111 opus/48000/2',
  'a=rtcp-fb:111 transport-cc',
  'a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01',
  'a=ssrc:12345 cname:test-cname',
  '',
].join('\r\n');

test('RoomManager.getOrCreateRoom: 并发建房合并为单次 createRouter 且返回同实例', async () => {
  let routerCreates = 0;
  const worker = {
    async createRouter() {
      routerCreates += 1;
      await new Promise((r) => setTimeout(r, 20));
      return makeMockRouter();
    },
  };
  const manager = new RoomManager(worker, { mediaCodecs: [], options: {} });
  const [r1, r2, r3] = await Promise.all([
    manager.getOrCreateRoom('race-room'),
    manager.getOrCreateRoom('race-room'),
    manager.getOrCreateRoom('race-room'),
  ]);
  assert.equal(routerCreates, 1);
  assert.equal(r1, r2);
  assert.equal(r2, r3);
});

test('Room.handleRouterClosed: 先发 routerClosed 通知再标记 peer.closed', async () => {
  const router = makeMockRouter();
  const worker = { async createRouter() { return router; } };
  const manager = new RoomManager(worker, { mediaCodecs: [], options: {} });
  const room = await manager.getOrCreateRoom('r-close');
  const ws = makeMockWs();
  const peer = room.addPeer({ name: 'alice', ws });

  router.emit('workerclose');

  assert.equal(peer.closed, true);
  assert.equal(ws.sent.length, 1);
  assert.equal(ws.sent[0].event, 'routerClosed');
  assert.equal(ws.sent[0].data.roomId, 'r-close');
});

test('Peer.send: 坏连接发送抛错不中断广播给其余健康成员', async () => {
  const router = makeMockRouter();
  const worker = { async createRouter() { return router; } };
  const manager = new RoomManager(worker, { mediaCodecs: [], options: {} });
  const room = await manager.getOrCreateRoom('r-bcast');
  const badWs = makeMockWs({ throwOnSend: true });
  const goodWs = makeMockWs();
  room.addPeer({ name: 'bad', ws: badWs });
  room.addPeer({ name: 'good', ws: goodWs });

  room.broadcast({ event: 'ping', data: { n: 1 } });

  assert.equal(goodWs.sent.length, 1);
  assert.equal(goodWs.sent[0].event, 'ping');
});

test('verifyToken: 空密钥直接拒绝（不以空串计算 HMAC）', () => {
  const token = signToken(
    { room: 'r', name: 'n', role: 'pubsub', exp: Math.floor(Date.now() / 1000) + 60 },
    '',
  );
  const res = verifyToken(token, '');
  assert.equal(res.ok, false);
  assert.equal(res.reason, 'missing secret');
});

test('handleCppPublish: 首次 publish 失败自动回收新建的空 transport', async () => {
  const router = makeMockRouter();
  const worker = { async createRouter() { return router; } };
  const manager = new RoomManager(worker, { mediaCodecs: [], options: {} });
  const room = await manager.getOrCreateRoom('r-pub');
  const peer = room.addPeer({ name: 'pub', ws: makeMockWs() });

  await assert.rejects(
    () => handleCppPublish({ manager, room, peer, data: { sdpOffer: SAMPLE_AUDIO_OFFER } }),
    /publish failed/,
  );
  assert.equal(peer.transports.size, 0);
});

test('handleCppSubscribe: 并发重入返回 409，cleanupPeerCppState 立即清理挂起会话', async () => {
  const router = makeMockRouter();
  const worker = { async createRouter() { return router; } };
  const manager = new RoomManager(worker, { mediaCodecs: [], options: {} });
  const room = await manager.getOrCreateRoom('r-sub');
  const pubPeer = room.addPeer({ name: 'pub', ws: makeMockWs() });
  const subPeer = room.addPeer({ name: 'sub', ws: makeMockWs() });
  const fakeProducer = {
    id: 'prod-a',
    kind: 'audio',
    closed: false,
    appData: {},
    on() {},
  };
  manager.registerProducer(pubPeer, fakeProducer, { notify: false });

  // 并发两次 subscribe：第一个占锁成功，第二个立即 409 而不是重复建 transport。
  const p1 = handleCppSubscribe({
    manager, room, peer: subPeer, data: { producerId: 'prod-a' },
  });
  const p2 = handleCppSubscribe({
    manager, room, peer: subPeer, data: { producerId: 'prod-a' },
  });
  const [r1, r2] = await Promise.allSettled([p1, p2]);
  assert.equal(r1.status, 'fulfilled');
  assert.equal(r2.status, 'rejected');
  assert.equal(r2.reason.code, 409);
  assert.equal(subPeer.transports.size, 1);

  // 模拟断线清理：挂起会话立即失效。
  cleanupPeerCppState(subPeer);
  await assert.rejects(
    () => handleCppSubscribeAnswer({
      peer: subPeer,
      data: { sessionId: r1.value.sessionId, sdpAnswer: SAMPLE_AUDIO_OFFER },
    }),
    /unknown or stale subscription session/,
  );
});
