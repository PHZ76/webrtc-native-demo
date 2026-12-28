// cppBridge 单测（node:test）：基于 xrtc 真实 offer 黄金样例，校验 §9.1 强制映射
// 与 recvonly answer。运行：node --test test/
import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { parse as parseSdp } from 'sdp-transform';

import { parseOffer, buildRecvOnlyAnswer } from '../cppBridge.js';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const offerSdp = readFileSync(
  path.join(__dirname, '..', 'test-fixtures', 'xrtc-offer.sdp'),
  'utf8',
);
const parsedOffer = parseSdp(offerSdp);
const offerVideo = parsedOffer.media.find((m) => m.type === 'video');
const offerAudio = parsedOffer.media.find((m) => m.type === 'audio');

// 与 mediasoup WebRtcTransport 同形状的假对象（ORTC 字段名），供 answer 生成。
const fakeTransport = {
  iceParameters: {
    usernameFragment: 'BRUF',
    password: 'BRPWD01234567890123456789012',
    iceLite: true,
  },
  iceCandidates: [
    {
      foundation: 'f1',
      priority: 12345,
      address: '192.168.1.112',
      port: 40123,
      type: 'host',
      protocol: 'udp',
    },
  ],
  dtlsParameters: {
    role: 'auto',
    fingerprints: [
      { algorithm: 'sha-1', value: '11:22:33' },
      { algorithm: 'sha-256', value: 'AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99' },
    ],
  },
};

test('parseOffer: 提取 ICE/DTLS 传输参数', () => {
  const o = parseOffer(offerSdp);
  assert.equal(o.iceParameters.ufrag, offerVideo.iceUfrag);
  assert.equal(o.iceParameters.pwd, offerVideo.icePwd);
  assert.equal(o.iceParameters.iceLite, true);
  assert.equal(o.dtlsFingerprint.algorithm, 'sha-256');
  assert.equal(o.dtlsFingerprint.value, offerVideo.fingerprint.hash);
});

test('parseOffer: 产出 video+audio 两个 producer', () => {
  const o = parseOffer(offerSdp);
  const kinds = o.producers.map((p) => p.kind).sort();
  assert.deepEqual(kinds, ['audio', 'video']);
});

test('parseOffer: 视频 H264+RTX 强制映射（PT/fmtp/rtcpFeedback/ext/ssrc/cname）', () => {
  const { rtpParameters } = parseOffer(offerSdp).producers.find((p) => p.kind === 'video');

  const h264 = rtpParameters.codecs.find((c) => c.mimeType === 'video/H264');
  assert.ok(h264, 'H264 codec present');
  assert.equal(h264.payloadType, 125);
  assert.equal(h264.clockRate, 90000);
  assert.equal(h264.parameters['packetization-mode'], 1);
  assert.equal(h264.parameters['profile-level-id'], '42e01f');
  assert.equal(h264.parameters['level-asymmetry-allowed'], 1);

  const rtx = rtpParameters.codecs.find((c) => c.mimeType === 'video/rtx');
  assert.ok(rtx, 'RTX codec present');
  assert.equal(rtx.payloadType, 126);
  assert.equal(rtx.parameters.apt, 125);

  // goog-remb 必须被剔除；nack / nack pli / transport-cc 保留。
  const fbTypes = h264.rtcpFeedback.map((f) => `${f.type}${f.parameter ? ':' + f.parameter : ''}`);
  assert.ok(fbTypes.includes('nack'));
  assert.ok(fbTypes.includes('nack:pli'));
  assert.ok(fbTypes.includes('transport-cc'));
  assert.ok(!fbTypes.some((t) => t.includes('remb')));

  // 头扩展 id 沿用 offer 原文 2/3/4，不改写为 Router 首选 id。
  const extById = Object.fromEntries(rtpParameters.headerExtensions.map((e) => [e.id, e.uri]));
  assert.equal(extById[2], 'http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time');
  assert.equal(extById[3], 'http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01');
  assert.equal(extById[4], 'http://www.webrtc.org/experiments/rtp-hdrext/abs-capture-time');

  // SSRC 用 offer 原值；RTX ssrc 来自 FID 组。
  const fid = offerVideo.ssrcGroups.find((g) => g.semantics === 'FID');
  const [mainSsrc, rtxSsrc] = fid.ssrcs.split(/\s+/).map(Number);
  assert.equal(rtpParameters.encodings[0].ssrc, mainSsrc);
  assert.equal(rtpParameters.encodings[0].rtx.ssrc, rtxSsrc);
  assert.equal(rtpParameters.rtcp.cname, 'xrtc');
});

test('parseOffer: 音频 Opus 映射（PT111/双声道/仅 TWCC 扩展）', () => {
  const { rtpParameters } = parseOffer(offerSdp).producers.find((p) => p.kind === 'audio');
  const opus = rtpParameters.codecs.find((c) => c.mimeType === 'audio/opus');
  assert.ok(opus);
  assert.equal(opus.payloadType, 111);
  assert.equal(opus.clockRate, 48000);
  assert.equal(opus.channels, 2);
  const extIds = rtpParameters.headerExtensions.map((e) => e.id);
  assert.deepEqual(extIds, [3]); // 音频只有 transport-cc
  const audioSsrc = Number(offerAudio.ssrcs.find((s) => s.attribute === 'cname').id);
  assert.equal(rtpParameters.encodings[0].ssrc, audioSsrc);
  assert.equal(rtpParameters.rtcp.cname, 'xrtc');
});

test('parseOffer: 缺 cname 的 m-line 被拒绝（不伪造）', () => {
  const bad = offerSdp.replace(/a=ssrc:\d+ cname:xrtc\r?\n/g, '');
  assert.throws(() => parseOffer(bad), /cname/);
});

// 基于黄金样例构造 simulcast 三档 offer：视频 m-line 追加 rid/simulcast/
// ssrc-group:SIM 与每层 FID + ssrc 行。
function makeSimulcastOffer() {
  const layers = [
    { ssrc: 100000001, rtx: 100000002 },
    { ssrc: 200000001, rtx: 200000002 },
    { ssrc: 300000001, rtx: 300000002 },
  ];
  let extra = 'a=rid:0 send\r\na=rid:1 send\r\na=rid:2 send\r\n';
  extra += 'a=simulcast:send 0;1;2\r\n';
  extra += `a=ssrc-group:SIM ${layers.map((l) => l.ssrc).join(' ')}\r\n`;
  for (const l of layers) {
    extra += `a=ssrc-group:FID ${l.ssrc} ${l.rtx}\r\n`;
  }
  for (const l of layers) {
    extra += `a=ssrc:${l.ssrc} cname:xrtc\r\n`;
    extra += `a=ssrc:${l.rtx} cname:xrtc\r\n`;
  }
  // 插入到视频 m-line 原有 FID 组之前（ssrc 行集中区开头）。
  return offerSdp.replace('a=ssrc-group:FID 1699070729 2634513758\r\n', extra);
}

test('parseOffer: simulcast 视频展开为 3 个 encodings（rid/ssrc/rtx 按 SIM 顺序）', () => {
  const { rtpParameters } = parseOffer(makeSimulcastOffer()).producers
    .find((p) => p.kind === 'video');
  assert.equal(rtpParameters.encodings.length, 3);
  assert.deepEqual(
    rtpParameters.encodings.map((e) => [e.rid, e.ssrc, e.rtx.ssrc]),
    [
      ['0', 100000001, 100000002],
      ['1', 200000001, 200000002],
      ['2', 300000001, 300000002],
    ],
  );
});

test('parseOffer: simulcast 某层缺 FID rtx 被拒绝', () => {
  const broken = makeSimulcastOffer().replace(
    'a=ssrc-group:FID 300000001 300000002\r\n', '');
  assert.throws(() => parseOffer(broken), /rtx/);
});

test('buildRecvOnlyAnswer: ice-lite/passive/recvonly/候选/PT 与扩展 id 保留', () => {
  const answer = buildRecvOnlyAnswer({ offerSdp, transport: fakeTransport });
  // 不得出现 sdp-transform 布尔误用导致的 a=true。
  assert.ok(!answer.includes('a=true'), 'no a=true artifact');
  assert.ok(answer.includes('a=ice-lite'));
  assert.ok(answer.includes('a=setup:passive'));
  assert.ok(answer.includes('a=recvonly'));
  assert.ok(answer.includes(`a=ice-ufrag:${fakeTransport.iceParameters.usernameFragment}`));
  assert.ok(answer.includes(`a=ice-pwd:${fakeTransport.iceParameters.password}`));
  // 必须优先选用 sha-256 指纹（与 xrtc 算法一致）。
  assert.ok(answer.includes('a=fingerprint:sha-256 '));
  assert.ok(answer.includes(fakeTransport.dtlsParameters.fingerprints[1].value));
  assert.ok(answer.includes('a=candidate:f1 1 udp 12345 192.168.1.112 40123 typ host'));
  assert.ok(answer.includes('a=end-of-candidates'));

  const a = parseSdp(answer);
  assert.equal(a.media.length, 2);
  // a=ice-lite 放 session 级（原因见 buildSendOnlyOffer 测试注释）。
  assert.equal(a.icelite, 'ice-lite');
  for (const m of a.media) {
    assert.equal(m.direction, 'recvonly');
    assert.equal(m.setup, 'passive');
  }
  const v = a.media.find((m) => m.type === 'video');
  assert.deepEqual(v.rtp.map((c) => c.payload), [125, 126]);
  assert.deepEqual(v.ext.map((e) => e.value), [2, 3, 4]);
  const au = a.media.find((m) => m.type === 'audio');
  assert.deepEqual(au.rtp.map((c) => c.payload), [111]);
  // 候选内联、不 trickle：不写 a=ice-options:trickle。
  assert.ok(!answer.includes('a=ice-options'));
});

test('buildRecvOnlyAnswer: CVO（video-orientation）不回显，其余扩展保留', () => {
  // libwebrtc（Android）offer 会带 urn:3gpp:video-orientation；answer 回显后
  // 发端不再本地旋转只带元数据，而 mediasoup producer 白名单不含 CVO 不会
  // 转发，订阅端看到旋转 90° 的画面。不协商 CVO 让发端编码前软旋转。
  const withCvo = offerSdp.replace(
    'm=audio',
    'a=extmap:13 urn:3gpp:video-orientation\r\nm=audio',
  );
  assert.notEqual(withCvo, offerSdp, 'fixture 应能插入 video 段 extmap');
  const answer = buildRecvOnlyAnswer({ offerSdp: withCvo, transport: fakeTransport });
  assert.ok(!answer.includes('urn:3gpp:video-orientation'));
  const a = parseSdp(answer);
  const v = a.media.find((m) => m.type === 'video');
  assert.deepEqual(v.ext.map((e) => e.value), [2, 3, 4]);
});

test('buildRecvOnlyAnswer: application m-line 启用 SCTP 时接受，未启用时报错，其他未知类型 port 0 拒绝', () => {
  const withData = offerSdp +
    'm=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n' +
    'c=IN IP4 0.0.0.0\r\n' +
    'a=ice-ufrag:' + offerVideo.iceUfrag + '\r\n' +
    'a=ice-pwd:' + offerVideo.icePwd + '\r\n' +
    'a=fingerprint:sha-256 ' + offerVideo.fingerprint.hash + '\r\n' +
    'a=setup:actpass\r\n' +
    'a=mid:2\r\n' +
    'a=sctp-port:5000\r\n' +
    'a=max-message-size:262144\r\n';

  // parseOffer 正确提取 dataChannel 信息。
  const parsed = parseOffer(withData);
  assert.deepEqual(parsed.dataChannel, {
    mid: '2',
    sctpPort: 5000,
    maxMessageSize: 262144,
  });

  // transport 未开 SCTP 时显式报错而非静默拒绝。
  assert.throws(
    () => buildRecvOnlyAnswer({ offerSdp: withData, transport: fakeTransport }),
    /sctpParameters/,
  );

  // transport 开启 SCTP 时接受 application，mid 进 BUNDLE。
  const sctpTransport = {
    ...fakeTransport,
    sctpParameters: { port: 5000, OS: 300, MIS: 300, maxMessageSize: 262144 },
  };
  const answer = buildRecvOnlyAnswer({ offerSdp: withData, transport: sctpTransport });
  const a = parseSdp(answer);
  assert.equal(a.media.length, 3);
  assert.deepEqual(a.media.map((m) => m.type), ['video', 'audio', 'application']);
  assert.equal(Number(a.media[2].port), 9);
  assert.equal(String(a.media[2].mid), '2');
  assert.equal(a.media[2].setup, 'passive');
  assert.equal(Number(a.media[2].sctpPort), 5000);
  assert.equal(Number(a.media[2].maxMessageSize), 262144);
  const bundleMids = a.groups.find((g) => g.type === 'BUNDLE').mids.split(' ');
  assert.deepEqual(bundleMids, ['0', '1', '2']);

  // 非 video/audio/application 类型以 port 0 回写拒绝且不进 BUNDLE。
  const withText = offerSdp +
    'm=text 9 UDP/TLS/RTP/SAVPF 98\r\n' +
    'c=IN IP4 0.0.0.0\r\n' +
    'a=mid:2\r\n';
  const textAns = parseSdp(buildRecvOnlyAnswer({ offerSdp: withText, transport: sctpTransport }));
  assert.equal(textAns.media.length, 3);
  assert.equal(Number(textAns.media[2].port), 0);
  assert.equal(textAns.groups.find((g) => g.type === 'BUNDLE').mids, '0 1');
});


test('浏览器 offer: 选择 Opus/H264 并在 answer 过滤其他 codec', () => {
  const browserOffer = [
    'v=0', 'o=- 1 2 IN IP4 127.0.0.1', 's=-', 't=0 0',
    'a=group:BUNDLE 0 1',
    'm=video 9 UDP/TLS/RTP/SAVPF 96 97 125 126',
    'c=IN IP4 0.0.0.0', 'a=mid:0', 'a=sendrecv',
    'a=ice-ufrag:browser', 'a=ice-pwd:browser-password-1234567890',
    'a=fingerprint:sha-256 AA:BB', 'a=setup:actpass', 'a=rtcp-mux',
    'a=rtpmap:96 VP8/90000', 'a=rtpmap:97 rtx/90000', 'a=fmtp:97 apt=96',
    'a=rtpmap:125 H264/90000',
    'a=fmtp:125 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f',
    'a=rtpmap:126 rtx/90000', 'a=fmtp:126 apt=125',
    'a=rtcp-fb:125 nack', 'a=rtcp-fb:125 nack pli', 'a=rtcp-fb:125 transport-cc',
    'a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01',
    'a=ssrc-group:FID 1000 1001',
    'a=ssrc:1000 cname:browser', 'a=ssrc:1001 cname:browser',
    'm=audio 9 UDP/TLS/RTP/SAVPF 111 0',
    'c=IN IP4 0.0.0.0', 'a=mid:1', 'a=sendrecv',
    'a=ice-ufrag:browser', 'a=ice-pwd:browser-password-1234567890',
    'a=fingerprint:sha-256 AA:BB', 'a=setup:actpass', 'a=rtcp-mux',
    'a=rtpmap:111 opus/48000/2', 'a=fmtp:111 useinbandfec=1',
    'a=rtcp-fb:111 transport-cc', 'a=rtpmap:0 PCMU/8000',
    'a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01',
    'a=ssrc:2000 cname:browser',
  ].join('\r\n') + '\r\n';
  const parsed = parseOffer(browserOffer);
  const video = parsed.producers.find((p) => p.kind === 'video').rtpParameters;
  const audio = parsed.producers.find((p) => p.kind === 'audio').rtpParameters;
  assert.deepEqual(video.codecs.map((c) => c.payloadType), [125, 126]);
  assert.deepEqual(audio.codecs.map((c) => c.payloadType), [111]);

  const answer = parseSdp(buildRecvOnlyAnswer({ offerSdp: browserOffer, transport: fakeTransport }));
  const answerVideo = answer.media.find((m) => m.type === 'video');
  const answerAudio = answer.media.find((m) => m.type === 'audio');
  assert.deepEqual(answerVideo.rtp.map((c) => c.payload), [125, 126]);
  assert.deepEqual(answerAudio.rtp.map((c) => c.payload), [111]);
});
