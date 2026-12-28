// 订阅侧桥单测（P2，方案 §9.2）：xrtc 能力合成（Router 透传）、sendonly offer
// 形态（PT/扩展 id 与 mediasoup 实际发包一致）、answer DTLS 解析。运行：npm test。
import test from 'node:test';
import assert from 'node:assert/strict';
import { parse as parseSdp } from 'sdp-transform';

import {
  buildClientRtpCapabilities,
  buildSendOnlyOffer,
  buildReceiveOffer,
  assertConsumerRtpParameters,
  parseAnswerDtls,
} from '../cppBridge.js';

// 模拟 mediasoup Router 能力：主 codec PT 已固定为 111/125，RTX 由 mediasoup
// 自动派生（这里给 126，apt 指回 125）。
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
    { kind: 'video', uri: 'urn:3gpp:video-orientation', preferredId: 8 },
    { kind: 'audio', uri: 'http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01', preferredId: 5 },
  ],
};

// 模拟 mediasoup video consumer.rtpParameters：Router 已固定主 PT=125，
// RTX 由 mediasoup 自动派生（这里用 126，apt 必须指回 125）。
const videoConsumerParams = {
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
    { uri: 'urn:3gpp:video-orientation', id: 8 },
  ],
  encodings: [{ ssrc: 5550001, rtx: { ssrc: 5550002 } }],
  rtcp: { cname: 'mediasoup-cname' },
};

const audioConsumerParams = {
  codecs: [
    { mimeType: 'audio/opus', payloadType: 111, clockRate: 48000, channels: 2,
      parameters: {}, rtcpFeedback: [{ type: 'transport-cc' }] },
  ],
  headerExtensions: [
    { uri: 'http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01', id: 5 },
    { uri: 'http://www.webrtc.org/experiments/rtp-hdrext/abs-capture-time', id: 9 },
  ],
  encodings: [{ ssrc: 5550003 }],
  rtcp: { cname: 'mediasoup-cname' },
};

const fakeTransport = {
  iceParameters: { usernameFragment: 'SUF', password: 'PWDPWDPWD0123456789012345', iceLite: true },
  iceCandidates: [{ foundation: 'udpcandidate', priority: 1076302079,
    address: '192.168.1.112', port: 40777, type: 'host', protocol: 'udp' }],
  dtlsParameters: {
    fingerprints: [
      { algorithm: 'sha-1', value: '11:22' },
      { algorithm: 'sha-256', value: 'CA:FE:BA:BE' },
    ],
  },
};

test('buildClientRtpCapabilities: 透传 Router codec/PT，只裁剪为 xrtc 扩展', () => {
  const caps = buildClientRtpCapabilities(routerCaps);
  const byMt = Object.fromEntries(caps.codecs.map((c) => [c.mimeType, c.preferredPayloadType]));
  // 与 Router 能力完全一致（含自动派生的 RTX PT），不做改写。
  assert.equal(byMt['audio/opus'], 111);
  assert.equal(byMt['video/H264'], 125);
  assert.equal(byMt['video/rtx'], 126);
  assert.deepEqual(caps.codecs.map((c) => c.mimeType),
    routerCaps.codecs.map((c) => c.mimeType));
  // video-orientation 等 xrtc 不解析的扩展被剔除。
  assert.ok(!caps.headerExtensions.some((e) => e.uri.includes('video-orientation')));
  const extUris = caps.headerExtensions.map((e) => e.uri);
  assert.ok(extUris.includes('http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time'));
});

test('buildSendOnlyOffer(video): 透传 consumer PT=125/126，含 ice-lite/actpass/sendonly/FID', () => {
  const offer = buildSendOnlyOffer({
    kind: 'video',
    consumerRtpParameters: videoConsumerParams,
    transport: fakeTransport,
    mid: 0,
  });
  assert.ok(!offer.includes('a=true'), 'no boolean artifact');
  assert.ok(offer.includes('a=ice-lite'));
  assert.ok(offer.includes('a=setup:actpass'));
  assert.ok(offer.includes('a=sendonly'));
  assert.ok(offer.includes('a=rtpmap:125 H264/90000'));
  assert.ok(offer.includes('a=rtpmap:126 rtx/90000'));
  assert.ok(offer.includes('a=fmtp:126 apt=125'));
  assert.ok(offer.includes('a=ssrc-group:FID 5550001 5550002'));
  assert.ok(offer.includes('a=ice-ufrag:SUF'));
  assert.ok(offer.includes('a=fingerprint:sha-256 CA:FE:BA:BE'));
  assert.ok(offer.includes('a=candidate:udpcandidate 1 udp 1076302079 192.168.1.112 40777 typ host'));

  const parsed = parseSdp(offer);
  assert.equal(parsed.media.length, 1);
  const m = parsed.media[0];
  assert.equal(m.direction, 'sendonly');
  // a=ice-lite 放 session 级：libwebrtc 应答方不解析 media 级 ice-lite，
  // 会退化为 controlled 角色被 mediasoup 拒答（实机抓包确认）。
  assert.equal(parsed.icelite, 'ice-lite');
  assert.deepEqual(m.rtp.map((c) => c.payload), [125, 126]);
  // 扩展 id 透传 mediasoup 协商值（4/5/9），仅剔除 video-orientation。
  assert.deepEqual(m.ext.map((e) => e.value).sort((a, b) => a - b), [4, 5, 9]);
  assert.ok(!m.ext.some((e) => e.uri.includes('video-orientation')));
});

test('buildSendOnlyOffer(audio): 单 PT=111，无 RTX/FID，无 abs-capture-time，扩展 id 透传', () => {
  const offer = buildSendOnlyOffer({
    kind: 'audio',
    consumerRtpParameters: audioConsumerParams,
    transport: fakeTransport,
    mid: 0,
  });
  assert.ok(offer.includes('a=rtpmap:111 opus/48000/2'));
  assert.ok(!offer.includes('rtx'), 'audio offer has no rtx');
  assert.ok(!offer.includes('ssrc-group'));
  const parsed = parseSdp(offer);
  const m = parsed.media[0];
  assert.deepEqual(m.rtp.map((c) => c.payload), [111]);
  // 音频只保留 TWCC（透传 mediasoup id=5），abs-capture-time 被剔除。
  assert.deepEqual(m.ext.map((e) => e.value), [5]);
});

test('parseAnswerDtls: 从 xrtc answer 取指纹，对端角色为 client', () => {
  // 模拟 xrtc answer（setup:active，媒体级 fingerprint/ice）。
  const answer = [
    'v=0', 'o=- 1 2 IN IP4 0.0.0.0', 's=-', 't=0 0',
    'm=video 9 UDP/TLS/RTP/SAVPF 125 126', 'c=IN IP4 0.0.0.0',
    'a=ice-ufrag:XU', 'a=ice-pwd:XPWD0123456789012345678901',
    'a=fingerprint:sha-256 DE:AD:BE:EF', 'a=setup:active', 'a=mid:0', 'a=recvonly',
  ].join('\r\n') + '\r\n';
  const parsed = parseAnswerDtls(answer);
  // mediasoup 的 role 描述对端：xrtc 是 setup:active（DTLS client），故传 client。
  assert.equal(parsed.dtlsParameters.role, 'client');
  assert.equal(parsed.dtlsParameters.fingerprints[0].value, 'DE:AD:BE:EF');
  assert.equal(parsed.setup, 'active');
});

test('parseAnswerDtls: 缺指纹时报错', () => {
  const bad = 'v=0\r\no=- 1 2 IN IP4 0.0.0.0\r\ns=-\r\nt=0 0\r\nm=video 9 UDP/TLS/RTP/SAVPF 125\r\na=ice-ufrag:u\r\na=ice-pwd:p\r\n';
  assert.throws(() => parseAnswerDtls(bad), /fingerprint/);
});

// §9.2 断言式校验：mediasoup 派生参数偏离能力集时必须抛错，不静默降级。
test('assertConsumerRtpParameters: 合法 video/audio 通过', () => {
  assert.doesNotThrow(() => assertConsumerRtpParameters('video', videoConsumerParams));
  assert.doesNotThrow(() => assertConsumerRtpParameters('audio', audioConsumerParams));
});

test('assertConsumerRtpParameters: 视频缺 RTX codec 或 apt 不符即失败', () => {
  const noRtx = {
    ...videoConsumerParams,
    codecs: videoConsumerParams.codecs.filter((c) => c.mimeType !== 'video/rtx'),
  };
  assert.throws(() => assertConsumerRtpParameters('video', noRtx), /RTX/);

  const badApt = {
    ...videoConsumerParams,
    codecs: videoConsumerParams.codecs.map((c) =>
      c.mimeType === 'video/rtx' ? { ...c, parameters: { apt: 999 } } : c),
  };
  assert.throws(() => assertConsumerRtpParameters('video', badApt), /apt/);
});

test('assertConsumerRtpParameters: 视频缺 nack/TWCC 反馈即失败', () => {
  const noNack = {
    ...videoConsumerParams,
    codecs: videoConsumerParams.codecs.map((c) =>
      c.mimeType === 'video/H264'
        ? { ...c, rtcpFeedback: [{ type: 'transport-cc' }] }
        : c),
  };
  assert.throws(() => assertConsumerRtpParameters('video', noNack), /nack/);

  const noTwcc = {
    ...videoConsumerParams,
    codecs: videoConsumerParams.codecs.map((c) =>
      c.mimeType === 'video/H264'
        ? { ...c, rtcpFeedback: [{ type: 'nack' }, { type: 'nack', parameter: 'pli' }] }
        : c),
  };
  assert.throws(() => assertConsumerRtpParameters('video', noTwcc), /transport-cc/);
});

test('assertConsumerRtpParameters: 缺 TWCC 扩展 id / ssrc / FID rtx.ssrc 即失败', () => {
  const noTwccExt = {
    ...videoConsumerParams,
    headerExtensions: videoConsumerParams.headerExtensions.filter(
      (e) => !e.uri.includes('transport-wide-cc')),
  };
  assert.throws(() => assertConsumerRtpParameters('video', noTwccExt), /header extension/);

  const noSsrc = { ...audioConsumerParams, encodings: [{}] };
  assert.throws(() => assertConsumerRtpParameters('audio', noSsrc), /ssrc/);

  const noRtxSsrc = {
    ...videoConsumerParams,
    encodings: [{ ssrc: 5550001 }],
  };
  assert.throws(() => assertConsumerRtpParameters('video', noRtxSsrc), /rtx\.ssrc/);
});


test('buildReceiveOffer: 多 consumer 共享 transport，mid 稳定并保留 inactive 槽位', () => {
  const slots = [
    { mid: '0', kind: 'video', rtpParameters: videoConsumerParams, active: true },
    { mid: '1', kind: 'audio', rtpParameters: audioConsumerParams, active: true },
  ];
  const first = parseSdp(buildReceiveOffer({ slots, transport: fakeTransport, version: 1 }));
  assert.equal(first.media.length, 2);
  assert.deepEqual(first.media.map((m) => String(m.mid)), ['0', '1']);
  assert.deepEqual(first.media.map((m) => m.direction), ['sendonly', 'sendonly']);
  assert.equal(first.groups[0].mids, '0 1');

  slots[0].active = false;
  slots.push({ mid: '2', kind: 'video', rtpParameters: videoConsumerParams, active: true });
  const second = parseSdp(buildReceiveOffer({ slots, transport: fakeTransport, version: 2 }));
  assert.equal(Number(second.origin.sessionVersion), 2);
  assert.deepEqual(second.media.map((m) => String(m.mid)), ['0', '1', '2']);
  assert.equal(second.media[0].direction, 'inactive');
  assert.equal(second.media[0].ssrcs, undefined);
  assert.equal(second.media[1].direction, 'sendonly');
  assert.equal(second.media[2].direction, 'sendonly');
  // inactive 槽位必须保留在 BUNDLE 组内：移出会触发 Chrome 重置 ICE/DTLS 传输。
  assert.equal(second.groups[0].mids, '0 1 2');
});
