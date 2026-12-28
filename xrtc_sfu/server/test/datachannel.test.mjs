// DC_FORWARD P0-srv 单测：覆盖 SDP 桥、streamId 分配、pendingSdp 延迟广播与回滚、
// 首次 subscribeData 重协商与后续纯 RPC、av/DC mid 不冲突、纯 DC 订阅 DTLS connect、
// closeDataConsumer/closeDataProducer、resetPublish/resetReceive 与资源计数。
import test from 'node:test';
import assert from 'node:assert/strict';
import { EventEmitter } from 'node:events';
import { readFileSync } from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { parse as parseSdp } from 'sdp-transform';

import { buildReceiveOffer } from '../cppBridge.js';
import { Room, RoomManager } from '../room.js';
import { handleCppRequest } from '../cppHandler.js';
import { handleCommonRequest } from '../handler.js';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const offerSdp = readFileSync(
  path.join(__dirname, '..', 'test-fixtures', 'xrtc-offer.sdp'),
  'utf8',
);
const parsedOffer = parseSdp(offerSdp);
const offerVideo = parsedOffer.media.find((m) => m.type === 'video');
const offerWithDc = offerSdp +
  'm=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n' +
  'c=IN IP4 0.0.0.0\r\n' +
  `a=ice-ufrag:${offerVideo.iceUfrag}\r\n` +
  `a=ice-pwd:${offerVideo.icePwd}\r\n` +
  `a=fingerprint:sha-256 ${offerVideo.fingerprint.hash}\r\n` +
  'a=setup:actpass\r\n' +
  'a=mid:2\r\n' +
  'a=sctp-port:5000\r\n' +
  'a=max-message-size:262144\r\n';

const clientAnswerSdp = [
  'v=0', 'o=- 1 2 IN IP4 0.0.0.0', 's=-', 't=0 0',
  'm=application 9 UDP/DTLS/SCTP webrtc-datachannel', 'c=IN IP4 0.0.0.0',
  'a=ice-ufrag:XU', 'a=ice-pwd:XPWD0123456789012345678901',
  'a=fingerprint:sha-256 DE:AD:BE:EF', 'a=setup:active', 'a=mid:0',
  'a=sctp-port:5000',
].join('\r\n') + '\r\n';

const routerCaps = {
  codecs: [
    { kind: 'audio', mimeType: 'audio/opus', clockRate: 48000, channels: 2,
      preferredPayloadType: 111, rtcpFeedback: [{ type: 'transport-cc' }] },
    { kind: 'video', mimeType: 'video/H264', clockRate: 90000, preferredPayloadType: 125,
      parameters: { 'profile-level-id': '42e01f', 'packetization-mode': 1 },
      rtcpFeedback: [{ type: 'nack' }, { type: 'nack', parameter: 'pli' }, { type: 'transport-cc' }] },
    { kind: 'video', mimeType: 'video/rtx', clockRate: 90000, preferredPayloadType: 126,
      parameters: { apt: 125 }, rtcpFeedback: [] },
  ],
  headerExtensions: [
    { kind: 'video', uri: 'http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time', preferredId: 4 },
    { kind: 'video', uri: 'http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01', preferredId: 5 },
    { kind: 'video', uri: 'http://www.webrtc.org/experiments/rtp-hdrext/abs-capture-time', preferredId: 9 },
    { kind: 'audio', uri: 'http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01', preferredId: 5 },
  ],
};

function makeFakeWs() {
  const sent = [];
  return {
    readyState: 1,
    sent,
    send(raw) { sent.push(JSON.parse(raw)); },
  };
}

function makeFakeEnv({ failSctpOnNextAnswer = false } = {}) {
  let seq = 0;
  const transports = [];
  const dataProducersById = new Map();

  class FakeEntity extends EventEmitter {
    constructor(props) {
      super();
      Object.assign(this, props);
      this.closed = false;
    }
    close() {
      if (this.closed) return;
      this.closed = true;
    }
  }

  class FakeTransport extends EventEmitter {
    constructor({ id, isConsumer }) {
      super();
      this.id = id;
      this.isConsumer = isConsumer;
      this.closed = false;
      this.connectCalls = [];
      this.iceParameters = { usernameFragment: 'UF', password: 'PWDPWDPWD0123456789012345', iceLite: true };
      this.iceCandidates = [{ foundation: 'f1', priority: 1000, address: '127.0.0.1', port: 40001, type: 'host', protocol: 'udp' }];
      this.dtlsParameters = { fingerprints: [{ algorithm: 'sha-256', value: 'AA:BB:CC' }] };
      this.sctpParameters = { port: 5000, OS: 300, MIS: 300, maxMessageSize: 262144 };
      this._entities = [];
      this._nextConsumerStreamId = 0;
    }
    async connect(params) {
      this.connectCalls.push(params);
    }
    async produce({ kind, rtpParameters, appData }) {
      const p = new FakeEntity({
        id: `p-${++seq}`, kind, type: 'simple', rtpParameters, appData,
      });
      this._entities.push(p);
      return p;
    }
    async produceData({ sctpStreamParameters, label, protocol, appData }) {
      const dp = new FakeEntity({
        id: `dp-${++seq}`, sctpStreamParameters, label, protocol, appData,
      });
      dataProducersById.set(dp.id, dp);
      this._entities.push(dp);
      return dp;
    }
    async consume({ producerId, appData }) {
      const kind = appData.producer.kind;
      const rtpParameters = kind === 'video'
        ? {
            codecs: [
              { mimeType: 'video/H264', payloadType: 125, clockRate: 90000,
                parameters: { 'packetization-mode': 1, 'profile-level-id': '42e01f' },
                rtcpFeedback: [{ type: 'nack' }, { type: 'nack', parameter: 'pli' }, { type: 'transport-cc' }] },
              { mimeType: 'video/rtx', payloadType: 126, clockRate: 90000,
                parameters: { apt: 125 }, rtcpFeedback: [] },
            ],
            headerExtensions: [
              { uri: 'http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time', id: 4 },
              { uri: 'http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01', id: 5 },
              { uri: 'http://www.webrtc.org/experiments/rtp-hdrext/abs-capture-time', id: 9 },
            ],
            encodings: [{ ssrc: 5000 + seq, rtx: { ssrc: 6000 + seq } }],
            rtcp: { cname: 'ms' },
          }
        : {
            codecs: [
              { mimeType: 'audio/opus', payloadType: 111, clockRate: 48000, channels: 2,
                parameters: {}, rtcpFeedback: [{ type: 'transport-cc' }] },
            ],
            headerExtensions: [
              { uri: 'http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01', id: 5 },
            ],
            encodings: [{ ssrc: 7000 + seq }],
            rtcp: { cname: 'ms' },
          };
      const c = new FakeEntity({
        id: `c-${++seq}`, producerId, kind, rtpParameters, appData, paused: true,
        async setPreferredLayers() {},
        async resume() { this.paused = false; },
        async requestKeyFrame() {},
      });
      this._entities.push(c);
      return c;
    }
    async consumeData({ dataProducerId, ordered, maxPacketLifeTime, maxRetransmits, appData }) {
      const dp = dataProducersById.get(dataProducerId);
      const streamId = this._nextConsumerStreamId++;
      const sp = {
        streamId,
        ordered: ordered ?? dp.sctpStreamParameters.ordered ?? true,
        ...(maxPacketLifeTime !== undefined ? { maxPacketLifeTime } : {}),
        ...(maxRetransmits !== undefined ? { maxRetransmits } : {}),
      };
      const dc = new FakeEntity({
        id: `dc-${++seq}`,
        dataProducerId,
        label: dp.label,
        protocol: dp.protocol,
        sctpStreamParameters: sp,
        appData,
      });
      this._entities.push(dc);
      return dc;
    }
    close() {
      if (this.closed) return;
      this.closed = true;
      for (const e of this._entities) {
        if (!e.closed) {
          e.closed = true;
          e.emit('transportclose');
        }
      }
    }
  }

  const fakeRouter = new EventEmitter();
  fakeRouter.rtpCapabilities = routerCaps;
  fakeRouter.canConsume = () => true;
  fakeRouter.createWebRtcTransport = async ({ appData }) => {
    const t = new FakeTransport({ id: `t-${++seq}`, isConsumer: appData.isConsumer });
    if (failSctpOnNextAnswer) {
      t.sctpParameters = undefined;
    }
    transports.push(t);
    return t;
  };
  fakeRouter.close = async () => {};

  const worker = { createRouter: async () => fakeRouter };
  const manager = new RoomManager(worker, { mediaCodecs: [], options: {} });
  const room = new Room({ id: 'r1', router: fakeRouter });
  manager.rooms.set('r1', room);

  return { manager, room, transports, dataProducersById };
}

test('buildReceiveOffer: 纯 DC、AV+DC、纯 DC 后追加 AV 保持 mid 序与 BUNDLE-tag 稳定', () => {
  const transport = {
    iceParameters: { usernameFragment: 'U', password: 'P'.repeat(24), iceLite: true },
    iceCandidates: [{ foundation: 'f', priority: 1, address: '127.0.0.1', port: 40000, type: 'host', protocol: 'udp' }],
    dtlsParameters: { fingerprints: [{ algorithm: 'sha-256', value: 'AA:BB' }] },
    sctpParameters: { port: 5000, OS: 300, MIS: 300, maxMessageSize: 262144 },
  };
  assert.throws(() => buildReceiveOffer({ slots: [], dataChannel: null, transport }), /no media slots/);

  // 1) 纯 DC 首次协商：application 占 mid 0，BUNDLE-tag = 0。
  const dcOnly = parseSdp(buildReceiveOffer({
    slots: [], dataChannel: { mid: '0' }, transport, version: 1,
  }));
  assert.equal(dcOnly.media.length, 1);
  assert.equal(dcOnly.media[0].type, 'application');
  assert.equal(String(dcOnly.media[0].mid), '0');
  assert.equal(dcOnly.media[0].direction, 'sendrecv');
  assert.equal(dcOnly.media[0].setup, 'actpass');
  assert.equal(Number(dcOnly.media[0].sctpPort), 5000);
  assert.equal(String(dcOnly.groups[0].mids), '0');

  // 2) 纯 DC 后追加 audio（mid 1）：application 保持在 index 0，BUNDLE-tag 仍为 0！
  const audioSlot = {
    mid: '1', kind: 'audio', active: true,
    rtpParameters: {
      codecs: [{ mimeType: 'audio/opus', payloadType: 111, clockRate: 48000, channels: 2, parameters: {}, rtcpFeedback: [{ type: 'transport-cc' }] }],
      headerExtensions: [{ uri: 'http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01', id: 5 }],
      encodings: [{ ssrc: 12345 }],
      rtcp: { cname: 'ms' },
    },
  };
  const dcThenAv = parseSdp(buildReceiveOffer({
    slots: [audioSlot], dataChannel: { mid: '0' }, transport, version: 2,
  }));
  assert.deepEqual(dcThenAv.media.map((m) => [m.type, String(m.mid)]), [
    ['application', '0'],
    ['audio', '1'],
  ]);
  assert.equal(dcThenAv.groups[0].mids, '0 1');
});

test('publishData: 前置校验、偶数 streamId 分配、pendingSdp 延迟广播与二次 publish 失败回滚', async () => {
  const { manager, room } = makeFakeEnv();
  const wsPub = makeFakeWs();
  const wsSub = makeFakeWs();
  const pubPeer = room.addPeer({ name: 'pub', ws: wsPub });
  const subPeer = room.addPeer({ name: 'sub', ws: wsSub });

  // 未发布 av 前拒绝 publishData。
  await assert.rejects(
    () => handleCppRequest({ manager, room, peer: pubPeer, method: 'publishData', data: { label: 'chat' } }),
    /active av publish transport/,
  );

  // 先发布 av。
  await handleCppRequest({ manager, room, peer: pubPeer, method: 'publish', data: { sdpOffer: offerSdp } });
  wsSub.sent.length = 0;

  // 首条 publishData：分配 streamId=0，pendingSdp=true，暂不广播，getProducers/listPeers 也不暴露。
  const dp1 = await handleCppRequest({
    manager, room, peer: pubPeer, method: 'publishData',
    data: { label: 'chat', protocol: 'v1' },
  });
  assert.equal(dp1.streamId, 0);
  assert.equal(dp1.sctpPort, 5000);
  assert.equal(dp1.maxMessageSize, 262144);
  assert.equal(wsSub.sent.filter((m) => m.event === 'newDataProducer').length, 0);
  const gpBefore = await handleCommonRequest({ room, peer: subPeer, method: 'getProducers', data: {} });
  assert.equal(gpBefore.dataProducers.length, 0);

  // 模拟二次 publish 失败（缺少 sctpParameters 触发 buildRecvOnlyAnswer 抛错）→ 回滚 dp1。
  const pubTransport = [...pubPeer.transports.values()][0];
  const savedSctp = pubTransport.sctpParameters;
  pubTransport.sctpParameters = undefined;
  await assert.rejects(
    () => handleCppRequest({ manager, room, peer: pubPeer, method: 'publish', data: { sdpOffer: offerWithDc } }),
    /sctpParameters/,
  );
  assert.equal(pubPeer.dataProducers.size, 0, 'failed second publish must roll back pendingSdp dataProducer');
  assert.equal(wsSub.sent.filter((m) => m.event === 'newDataProducer').length, 0);
  pubTransport.sctpParameters = savedSctp;

  // 重新 publishData → streamId=2（单调递增）；二次 publish 成功 → 广播 newDataProducer。
  const dp2 = await handleCppRequest({
    manager, room, peer: pubPeer, method: 'publishData',
    data: { label: 'chat2', protocol: 'json' },
  });
  assert.equal(dp2.streamId, 2);
  const ans = await handleCppRequest({
    manager, room, peer: pubPeer, method: 'publish', data: { sdpOffer: offerWithDc },
  });
  assert.ok(ans.sdpAnswer.includes('m=application 9 UDP/DTLS/SCTP webrtc-datachannel'));
  const notices = wsSub.sent.filter((m) => m.event === 'newDataProducer');
  assert.equal(notices.length, 1);
  assert.equal(notices[0].data.dataProducerId, dp2.dataProducerId);
  assert.equal(notices[0].data.label, 'chat2');
  assert.equal(notices[0].data.protocol, 'json');

  // 已有 application SDP 后再次 publishData：直接广播，无需二次 publish。
  const dp3 = await handleCppRequest({
    manager, room, peer: pubPeer, method: 'publishData',
    data: { label: 'control', ordered: false },
  });
  assert.equal(dp3.streamId, 4);
  const notices2 = wsSub.sent.filter((m) => m.event === 'newDataProducer');
  assert.equal(notices2.length, 2);
  assert.equal(notices2[1].data.dataProducerId, dp3.dataProducerId);

  // closeDataProducer：无 SDP，广播 dataProducerClosed。
  wsSub.sent.length = 0;
  const closeRes = await handleCppRequest({
    manager, room, peer: pubPeer, method: 'closeDataProducer',
    data: { dataProducerId: dp2.dataProducerId },
  });
  assert.deepEqual(closeRes, {});
  assert.equal(wsSub.sent.filter((m) => m.event === 'dataProducerClosed').length, 1);

  // resetPublish 清理剩余 dataProducer。
  await handleCppRequest({ manager, room, peer: pubPeer, method: 'resetPublish', data: {} });
  assert.equal(pubPeer.dataProducers.size, 0);
});

test('subscribeData: 纯 DC 首次协商完成 DTLS connect、后续纯 RPC 无 SDP 且不冲突 AV mid', async () => {
  const { manager, room } = makeFakeEnv();
  const wsPub = makeFakeWs();
  const wsSub = makeFakeWs();
  const pubPeer = room.addPeer({ name: 'pub', ws: wsPub });
  const subPeer = room.addPeer({ name: 'sub', ws: wsSub });

  const pubRes = await handleCppRequest({ manager, room, peer: pubPeer, method: 'publish', data: { sdpOffer: offerSdp } });
  const dp1 = await handleCppRequest({ manager, room, peer: pubPeer, method: 'publishData', data: { label: 'c1' } });
  await handleCppRequest({ manager, room, peer: pubPeer, method: 'publish', data: { sdpOffer: offerWithDc } });
  const dp2 = await handleCppRequest({ manager, room, peer: pubPeer, method: 'publishData', data: { label: 'c2', ordered: false } });

  // 1) 订阅端先纯 DC 订阅 dp1 → 返回 sessionId + sdpOffer（application mid=0）。
  const sub1 = await handleCppRequest({
    manager, room, peer: subPeer, method: 'subscribeData',
    data: { dataProducerId: dp1.dataProducerId },
  });
  assert.equal(sub1.label, 'c1');
  assert.equal(sub1.streamId, 0);
  assert.ok(sub1.sessionId && sub1.sdpOffer);
  const parsedOffer1 = parseSdp(sub1.sdpOffer);
  assert.equal(parsedOffer1.media.length, 1);
  assert.equal(parsedOffer1.media[0].type, 'application');
  assert.equal(String(parsedOffer1.media[0].mid), '0');

  // 2) 在 pending 期间订阅 dp2：因 dataChannel 已计划加入，纯 RPC、不受 409 约束、无 SDP！
  const sub2 = await handleCppRequest({
    manager, room, peer: subPeer, method: 'subscribeData',
    data: { dataProducerId: dp2.dataProducerId },
  });
  assert.equal(sub2.label, 'c2');
  assert.equal(sub2.streamId, 1);
  assert.equal(sub2.ordered, false);
  assert.equal(sub2.sessionId, undefined);
  assert.equal(sub2.sdpOffer, undefined);

  // 3) 提交纯 DC subscribeAnswer → 必须完成 transport.connect({ dtlsParameters })！
  const recvTransport = [...subPeer.transports.values()][0];
  assert.equal(recvTransport.connectCalls.length, 0);
  await handleCppRequest({
    manager, room, peer: subPeer, method: 'subscribeAnswer',
    data: { sessionId: sub1.sessionId, sdpAnswer: clientAnswerSdp },
  });
  assert.equal(recvTransport.connectCalls.length, 1, 'pure DC subscribeAnswer must call transport.connect');
  assert.equal(recvTransport.connectCalls[0].dtlsParameters.role, 'client');

  // 4) 再订阅 AV（audio）→ 分配 mid='1'（不与 DC 的 mid='0' 冲突！），且 Offer 中 DC 仍在 index 0。
  const audioProd = pubRes.producers.find((p) => p.kind === 'audio');
  const subAv = await handleCppRequest({
    manager, room, peer: subPeer, method: 'subscribe',
    data: { producerId: audioProd.id },
  });
  assert.equal(subAv.mid, '1');
  const parsedOffer2 = parseSdp(subAv.sdpOffer);
  assert.deepEqual(parsedOffer2.media.map((m) => [m.type, String(m.mid)]), [
    ['application', '0'],
    ['audio', '1'],
  ]);
  await handleCppRequest({
    manager, room, peer: subPeer, method: 'subscribeAnswer',
    data: { sessionId: subAv.sessionId, sdpAnswer: clientAnswerSdp },
  });

  // 5) closeDataConsumer：仍有其他通道与 AV，返回 {} 无 SDP。
  const close1 = await handleCppRequest({
    manager, room, peer: subPeer, method: 'closeDataConsumer',
    data: { dataConsumerId: sub1.dataConsumerId },
  });
  assert.deepEqual(close1, {});

  // 6) 资源计数包含 dataProducers / dataConsumers。
  const counts = room.resourceCounts();
  assert.equal(counts.dataProducers, 2);
  assert.equal(counts.dataConsumers, 1);

  // 7) resetReceive 回收全部资源；退房后无泄漏。
  await handleCppRequest({ manager, room, peer: subPeer, method: 'resetReceive', data: {} });
  assert.equal(subPeer.dataConsumers.size, 0);
  assert.equal(subPeer.transports.size, 0);

  await room.removePeer(pubPeer.id);
  await room.removePeer(subPeer.id);
  const after = room.resourceCounts();
  assert.equal(after.transports, 0);
  assert.equal(after.dataProducers, 0);
  assert.equal(after.dataConsumers, 0);
});

test('closeDataConsumer: 接收侧清空时回收 transport 并返回 resetReceive', async () => {
  const { manager, room } = makeFakeEnv();
  const pubPeer = room.addPeer({ name: 'pub', ws: makeFakeWs() });
  const subPeer = room.addPeer({ name: 'sub', ws: makeFakeWs() });

  await handleCppRequest({ manager, room, peer: pubPeer, method: 'publish', data: { sdpOffer: offerSdp } });
  const dp = await handleCppRequest({ manager, room, peer: pubPeer, method: 'publishData', data: { label: 'only' } });
  await handleCppRequest({ manager, room, peer: pubPeer, method: 'publish', data: { sdpOffer: offerWithDc } });

  const sub = await handleCppRequest({
    manager, room, peer: subPeer, method: 'subscribeData',
    data: { dataProducerId: dp.dataProducerId },
  });
  await handleCppRequest({
    manager, room, peer: subPeer, method: 'subscribeAnswer',
    data: { sessionId: sub.sessionId, sdpAnswer: clientAnswerSdp },
  });
  assert.equal(subPeer.transports.size, 1);

  const res = await handleCppRequest({
    manager, room, peer: subPeer, method: 'closeDataConsumer',
    data: { dataConsumerId: sub.dataConsumerId },
  });
  assert.deepEqual(res, { resetReceive: true });
  assert.equal(subPeer.transports.size, 0);
});

test('publishData: 达到 150 条流上限返回 507', async () => {
  const { manager, room } = makeFakeEnv();
  const pubPeer = room.addPeer({ name: 'pub', ws: makeFakeWs() });
  await handleCppRequest({ manager, room, peer: pubPeer, method: 'publish', data: { sdpOffer: offerSdp } });
  await handleCppRequest({ manager, room, peer: pubPeer, method: 'publish', data: { sdpOffer: offerWithDc } });

  for (let i = 0; i < 150; i++) {
    const r = await handleCppRequest({
      manager, room, peer: pubPeer, method: 'publishData',
      data: { label: `dc-${i}` },
    });
    assert.equal(r.streamId, i * 2);
  }
  await assert.rejects(
    () => handleCppRequest({ manager, room, peer: pubPeer, method: 'publishData', data: { label: 'overflow' } }),
    (err) => err.code === 507,
  );
});
