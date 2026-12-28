// SDP↔ORTC 桥（方案 §9）。P1 实现 publish 方向：
//   xrtc sendonly/sendrecv offer --(mapOfferToRtpParameters)--> mediasoup produce
//   mediasoup WebRtcTransport 参数 --(buildRecvOnlyAnswer)--> xrtc answer
//
// 硬约束（DEMO_MEDIASOUP_PLAN.md §9.1）：
//   - 头扩展 id 沿用 offer 原文，禁止改成 Router 首选 id；
//   - 视频必须带 RTX（apt + rtx.ssrc），否则重传包被 SFU 丢弃；
//   - SSRC 用 offer 原值，不让 mediasoup 另分配；
//   - 没有 cname 的 m-line 直接拒绝，不伪造。
import { parse as parseSdp, write as writeSdp } from 'sdp-transform';

// xrtc offer 中 ext URI 到 mediasoup RtpHeaderExtension 的标准化 URI。
// sdp-transform 已给出完整 URI，这里做白名单映射（未列出的扩展不进 rtpParameters）。
const EXT_URI_MAP = new Map([
  ['http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time',
    'http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time'],
  ['http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01',
    'http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01'],
  ['http://www.webrtc.org/experiments/rtp-hdrext/abs-capture-time',
    'http://www.webrtc.org/experiments/rtp-hdrext/abs-capture-time'],
]);

// CVO（视频旋转）头扩展：publish answer 中必须过滤（原因见 buildRecvOnlyAnswer）。
const CVO_URI = 'urn:3gpp:video-orientation';

function fail(msg) {
  const err = new Error(msg);
  err.code = 400;
  return err;
}

function firstSsrcAttr(ssrcs, ssrcId, attribute) {
  const hit = ssrcs.find((s) => Number(s.id) === ssrcId && s.attribute === attribute);
  return hit?.value;
}

// 把一条 m-line 的 a=rtcp-fb 转成 mediasoup rtcpFeedback（去掉 goog-remb，
// mediasoup 不消费 REMB；保留 nack / nack pli / transport-cc）。
function mapRtcpFeedback(media, mainPt) {
  const out = [];
  for (const fb of media.rtcpFb ?? []) {
    if (Number(fb.payload) !== mainPt) {
      continue;
    }
    if (fb.type === 'goog-remb') {
      continue;
    }
    const entry = { type: fb.type };
    if (fb.subtype) {
      entry.parameter = fb.subtype;
    }
    // 去重（nack 与 nack pli 是两条，不会互相重复）。
    if (!out.some((e) => e.type === entry.type && e.parameter === entry.parameter)) {
      out.push(entry);
    }
  }
  return out;
}

// 把 fmtp config 字符串（"k=v;k=v"）解析为对象，值尽量按数字还原。
function parseFmtpConfig(config) {
  const params = {};
  for (const part of (config ?? '').split(';')) {
    const kv = part.trim();
    if (!kv) {
      continue;
    }
    const eq = kv.indexOf('=');
    if (eq < 0) {
      params[kv] = '';
      continue;
    }
    const key = kv.slice(0, eq).trim();
    const raw = kv.slice(eq + 1).trim();
    params[key] = /^-?\d+$/.test(raw) ? Number(raw) : raw;
  }
  return params;
}

function selectPrimaryCodec(media) {
  const rtp = media.rtp ?? [];
  if (media.type === 'audio') {
    return rtp.find((c) => c.codec.toLowerCase() === 'opus');
  }
  return rtp.find((c) => {
    if (c.codec.toLowerCase() !== 'h264') {
      return false;
    }
    const fmtp = (media.fmtp ?? []).find((f) => f.payload === c.payload);
    const params = parseFmtpConfig(fmtp?.config);
    return Number(params['packetization-mode']) === 1 &&
      String(params['profile-level-id']).toLowerCase() === '42e01f';
  });
}

function selectRtxCodec(media, primaryPayloadType) {
  return (media.rtp ?? []).find((c) => {
    if (c.codec.toLowerCase() !== 'rtx') {
      return false;
    }
    const fmtp = (media.fmtp ?? []).find((f) => f.payload === c.payload);
    return Number(parseFmtpConfig(fmtp?.config).apt) === primaryPayloadType;
  });
}

// 解析一条 offer m-line，产出 mediasoup transport.produce 的 rtpParameters。
export function mapMediaToRtpParameters(media) {
  if (media.type !== 'video' && media.type !== 'audio') {
    throw fail(`unsupported m-line type: ${media.type}`);
  }
  if (Number(media.port) === 0) {
    throw fail('rejected m-line (port 0) cannot produce');
  }
  const rtp = media.rtp ?? [];
  if (rtp.length === 0) {
    throw fail(`m-line ${media.type} has no codec`);
  }

  // 所有端统一协商 Opus 与 H264 constrained-baseline，忽略 offer 中的其他 codec。
  const mainRtp = selectPrimaryCodec(media);
  if (!mainRtp) {
    throw fail(`m-line ${media.type} has no supported Opus/H264 codec`);
  }
  const rtxRtp = selectRtxCodec(media, mainRtp.payload);

  // SSRC：主 SSRC（取 ssrcs 中带 cname 的第一个），RTX SSRC 来自 FID 组。
  const cnameEntry = (media.ssrcs ?? []).find((s) => s.attribute === 'cname');
  if (!cnameEntry) {
    // §9.1：没有 cname 拒绝该 m-line，不伪造。
    throw fail(`m-line ${media.type} missing a=ssrc cname`);
  }
  const ssrc = Number(cnameEntry.id);
  const cname = cnameEntry.value;

  let rtxSsrc = 0;
  const fid = (media.ssrcGroups ?? []).find((g) => g.semantics === 'FID');
  if (fid) {
    const ids = fid.ssrcs.split(/\s+/).map(Number);
    if (ids[0] === ssrc && ids[1]) {
      rtxSsrc = ids[1];
    }
  }

  // codecs：主 codec +（视频）RTX codec。
  const codecs = [];
  const mainFmtp = (media.fmtp ?? []).find((f) => f.payload === mainRtp.payload);
  const mainCodec = {
    mimeType: `${media.type}/${mainRtp.codec}`,
    payloadType: mainRtp.payload,
    clockRate: mainRtp.rate,
  };
  if (media.type === 'audio' && mainRtp.encoding) {
    mainCodec.channels = mainRtp.encoding;
  }
  const parameters = parseFmtpConfig(mainFmtp?.config);
  if (Object.keys(parameters).length) {
    mainCodec.parameters = parameters;
  }
  mainCodec.rtcpFeedback = mapRtcpFeedback(media, mainRtp.payload);
  codecs.push(mainCodec);

  if (media.type === 'video') {
    if (!rtxRtp) {
      throw fail('video m-line missing RTX codec/PT');
    }
    if (!rtxSsrc) {
      throw fail('video m-line missing FID rtx ssrc');
    }
    const rtxFmtp = (media.fmtp ?? []).find((f) => f.payload === rtxRtp.payload);
    const aptParams = parseFmtpConfig(rtxFmtp?.config);
    if (Number(aptParams.apt) !== mainRtp.payload) {
      throw fail('RTX apt does not point at primary payload type');
    }
    codecs.push({
      mimeType: 'video/rtx',
      payloadType: rtxRtp.payload,
      clockRate: rtxRtp.rate,
      parameters: { apt: mainRtp.payload },
      rtcpFeedback: [],
    });
  }

  // headerExtensions：沿用 offer 的 id（§9.1 强制），按 URI 白名单过滤。
  const headerExtensions = [];
  for (const ext of media.ext ?? []) {
    const uri = EXT_URI_MAP.get(ext.uri);
    if (!uri) {
      continue;
    }
    if (headerExtensions.some((e) => e.id === ext.value || e.uri === uri)) {
      continue;
    }
    headerExtensions.push({ uri, id: ext.value, encrypt: false });
  }

  // encodings：默认单流（主 ssrc；视频带 rtx.ssrc）。视频存在
  // ssrc-group:SIM 时按 SIM 声明顺序展开为 simulcast 多层（下标 =
  // spatial layer，低→高），每层独立 rtx；rid 取自 a=rid send（缺省按下标）。
  let encodings;
  const simGroup = (media.ssrcGroups ?? []).find((g) => g.semantics === 'SIM');
  if (media.type === 'video' && simGroup) {
    const simSsrcs = simGroup.ssrcs.split(/\s+/).map(Number).filter((n) => n > 0);
    if (simSsrcs.length < 2) {
      throw fail('ssrc-group:SIM with fewer than 2 ssrcs');
    }
    const ridList = (media.rids ?? [])
      .filter((r) => r.direction === 'send')
      .map((r) => String(r.id));
    const fidGroups = (media.ssrcGroups ?? []).filter((g) => g.semantics === 'FID');
    encodings = simSsrcs.map((mediaSsrc, idx) => {
      const enc = { ssrc: mediaSsrc, rid: ridList[idx] ?? String(idx) };
      const fid = fidGroups.find(
        (g) => Number(g.ssrcs.split(/\s+/)[0]) === mediaSsrc);
      const rtx = fid ? Number(fid.ssrcs.split(/\s+/)[1]) : 0;
      if (rtx) {
        enc.rtx = { ssrc: rtx };
      }
      return enc;
    });
    // 与单流路径一致：视频每层都必须有 RTX 流（NACK 重传依赖）。
    if (encodings.some((e) => !e.rtx?.ssrc)) {
      throw fail('simulcast layer missing FID rtx ssrc');
    }
  } else {
    const encoding = { ssrc };
    if (media.type === 'video') {
      encoding.rtx = { ssrc: rtxSsrc };
    }
    encodings = [encoding];
  }

  return {
    kind: media.type,
    mid: String(media.mid ?? ''),
    rtpParameters: {
      codecs,
      headerExtensions,
      encodings,
      rtcp: { cname },
    },
  };
}

// 解析整份 offer，返回桥需要的传输参数与逐 m-line 的 rtpParameters。
export function parseOffer(offerSdp) {
  let sdp;
  try {
    sdp = parseSdp(offerSdp);
  } catch (err) {
    throw fail(`invalid SDP: ${err.message}`);
  }
  const media = sdp.media ?? [];
  if (media.length === 0) {
    throw fail('offer has no m-line');
  }
  // ICE/DTLS 在 xrtc offer 里是媒体级（各 m-line 一致），取首个有效媒体行。
  // Android 兼容：现代 libwebrtc（io.github.webrtc-sdk）的 a=ice-ufrag/ice-pwd/
  // a=fingerprint 可能只写在会话级（sdp-transform 解析到 sdp.iceUfrag 等），
  // 不会自动合并进 media，这里按「媒体级 ?? 会话级」回退。
  const first = media[0];
  const iceUfrag = first.iceUfrag ?? sdp.iceUfrag;
  const icePwd = first.icePwd ?? sdp.icePwd;
  const fingerprint = first.fingerprint ?? sdp.fingerprint;
  if (!iceUfrag || !icePwd) {
    throw fail('offer missing ICE ufrag/pwd');
  }
  if (!fingerprint?.type || !fingerprint?.hash) {
    throw fail('offer missing DTLS fingerprint');
  }

  const producers = [];
  let dataChannel = null;
  for (const m of media) {
    if (m.type === 'application') {
      if (Number(m.port) !== 0 && m.direction !== 'inactive') {
        dataChannel = {
          mid: String(m.mid ?? ''),
          sctpPort: Number(m.sctpPort ?? 5000),
          maxMessageSize: Number(m.maxMessageSize ?? 262144),
        };
      }
      continue;
    }
    if (m.type !== 'video' && m.type !== 'audio') {
      continue;
    }
    if (Number(m.port) === 0 || m.direction === 'inactive') {
      continue; // 重复发布时已移除或停用的 m-line
    }
    producers.push(mapMediaToRtpParameters(m));
  }
  if (producers.length === 0) {
    throw fail('offer has no usable audio/video m-line');
  }

  return {
    iceParameters: {
      ufrag: iceUfrag,
      pwd: icePwd,
      iceLite: true,
    },
    dtlsFingerprint: {
      algorithm: fingerprint.type,
      value: fingerprint.hash,
    },
    producers,
    dataChannel,
  };
}

// 由 mediasoup transport 与 offer 结构生成 recvonly answer（§9：setup:passive、
// 带 a=ice-lite、方向 recvonly；ICE 候选直接内联，不 trickle）。
// 注意 a=ice-lite 必须放 session 级：libwebrtc 应答方不解析 media 级
// ice-lite，会按 offer/answer 默认规则退化为 controlled 角色，发
// ICE-CONTROLLED 的连通性检查被 mediasoup（ice-lite）拒答。
export function buildRecvOnlyAnswer({ offerSdp, transport }) {
  const parsed = parseSdp(offerSdp);
  const answer = {
    version: 0,
    origin: parsed.origin ?? {
      username: '-', sessionId: '0', sessionVersion: 1,
      netType: 'IN', ipVer: 4, address: '0.0.0.0',
    },
    name: parsed.name ?? '-',
    timing: { start: 0, stop: 0 },
    icelite: 'ice-lite',
    groups: [{
      type: 'BUNDLE',
      mids: parsed.media.filter((m) => Number(m.port) !== 0)
        .map((m) => String(m.mid)).join(' '),
    }],
    msidSemantic: { semantic: 'WMS', token: '' },
    media: [],
  };

  // mediasoup 的 iceParameters 用 ORTC 标准字段 usernameFragment/password；
  // sdp-transform 写 SDP 需要 iceUfrag/icePwd，这里做兼容映射。
  const tIce = transport.iceParameters;
  const iceUfrag = tIce.usernameFragment ?? tIce.ufrag;
  const icePwd = tIce.password ?? tIce.pwd;
  if (!iceUfrag || !icePwd) {
    throw fail('transport iceParameters missing usernameFragment/password');
  }
  // 优先 sha-256（与 xrtc 指纹算法一致），否则取首个。
  const tDtls = transport.dtlsParameters;
  const fp =
    tDtls.fingerprints?.find((f) => f.algorithm === 'sha-256') ??
    tDtls.fingerprints?.[0];
  if (!fp) {
    throw fail('transport dtlsParameters missing fingerprint');
  }
  // mediasoup 候选用 address（sdp-transform 用 ip），做字段映射。
  const candidates = transport.iceCandidates.map((c) => ({
    foundation: c.foundation,
    component: 1, // RTP（rtcp-mux）
    transport: (c.protocol ?? 'udp').toLowerCase(),
    priority: c.priority,
    ip: c.address ?? c.ip,
    port: c.port,
    type: c.type,
  }));

  for (const offerMedia of parsed.media) {
    if (offerMedia.type === 'application') {
      if (Number(offerMedia.port) === 0) {
        answer.media.push({
          type: offerMedia.type,
          port: 0,
          protocol: offerMedia.protocol,
          payloads: offerMedia.payloads,
          mid: String(offerMedia.mid),
        });
        continue;
      }
      // DC_FORWARD §4.2：接受 application m-line，transport 未开 SCTP 时显式报错。
      if (!transport.sctpParameters) {
        throw fail('transport missing sctpParameters for application m-line');
      }
      answer.media.push({
        type: 'application',
        port: 9,
        protocol: offerMedia.protocol || 'UDP/DTLS/SCTP',
        payloads: offerMedia.payloads || 'webrtc-datachannel',
        connection: { version: 4, ip: '0.0.0.0' },
        iceUfrag,
        icePwd,
        fingerprint: { type: fp.algorithm, hash: fp.value },
        setup: 'passive',
        mid: String(offerMedia.mid),
        sctpPort: transport.sctpParameters.port,
        maxMessageSize: transport.sctpParameters.maxMessageSize,
        candidates,
        endOfCandidates: 'end-of-candidates',
      });
      continue;
    }
    if (offerMedia.type !== 'video' && offerMedia.type !== 'audio') {
      // RFC 3264：answer 的 m-line 必须与 offer 一一对应。不支持的类型
      // 以 port 0 整条回写拒绝，同时保证 BUNDLE 组不含被拒 mid。
      answer.media.push({
        type: offerMedia.type,
        port: 0,
        protocol: offerMedia.protocol,
        payloads: offerMedia.payloads,
        mid: String(offerMedia.mid),
      });
      continue;
    }
    // 回显 offer 的 codec/pt/fmtp/ext，保证 PT 与扩展 id 一致；方向改 recvonly。
    // 例外：不回显 urn:3gpp:video-orientation（CVO）。协商上 CVO 后 libwebrtc
    // 发端不再本地旋转、只在 RTP 头带旋转元数据，而 producer 参数白名单
    // （EXT_URI_MAP）不含 CVO，mediasoup 不会向订阅端转发该扩展——web/cpp
    // 订阅端就会看到旋转 90° 的画面。不协商 CVO，发端会在编码前软旋转，
    // 所有订阅端直接收到正向帧。
    // 注意 sdp-transform 的无 format 属性（icelite/rtcpMux/endOfCandidates/
    // direction）必须传完整字符串，传布尔会被写成 "a=true"。
    if (Number(offerMedia.port) === 0) {
      answer.media.push({
        type: offerMedia.type,
        port: 0,
        protocol: offerMedia.protocol,
        payloads: offerMedia.payloads,
        mid: String(offerMedia.mid),
      });
      continue;
    }
    const primary = selectPrimaryCodec(offerMedia);
    if (!primary) {
      throw fail(`m-line ${offerMedia.type} has no supported Opus/H264 codec`);
    }
    const rtx = offerMedia.type === 'video'
      ? selectRtxCodec(offerMedia, primary.payload)
      : null;
    const allowedPayloads = new Set([
      primary.payload,
      ...(rtx ? [rtx.payload] : []),
    ]);
    const m = {
      type: offerMedia.type,
      port: 9,
      protocol: offerMedia.protocol,
      payloads: (offerMedia.rtp ?? [])
        .filter((c) => allowedPayloads.has(c.payload))
        .map((c) => c.payload)
        .join(' '),
      connection: { version: 4, ip: '0.0.0.0' },
      rtcp: { port: 9, netType: 'IN', ipVer: 4, address: '0.0.0.0' },
      iceUfrag,
      icePwd,
      fingerprint: { type: fp.algorithm, hash: fp.value },
      setup: 'passive',
      mid: String(offerMedia.mid),
      direction: offerMedia.direction === 'inactive' ? 'inactive' : 'recvonly',
      rtcpMux: 'rtcp-mux',
      rtp: (offerMedia.rtp ?? []).filter((c) => allowedPayloads.has(c.payload)),
      fmtp: (offerMedia.fmtp ?? []).filter((f) => allowedPayloads.has(f.payload)),
      rtcpFb: (offerMedia.rtcpFb ?? []).filter((f) => allowedPayloads.has(f.payload)),
      ext: (offerMedia.ext ?? []).filter((e) => e.uri !== CVO_URI),
      candidates,
      endOfCandidates: 'end-of-candidates',
    };
    answer.media.push(m);
  }

  answer.groups = [{
    type: 'BUNDLE',
    mids: answer.media
      .filter((m) => Number(m.port) !== 0)
      .map((m) => String(m.mid))
      .join(' '),
  }];

  return writeSdp(answer);
}

// ============================================================================
// 订阅方向（P2，方案 §9.2）：mediasoup consumer --(sendonly offer)--> xrtc answerer
// ============================================================================

// §9.2：为纯 SDP 的 xrtc 合成 rtpCapabilities（不传浏览器 ORTC 能力）。
// 直接基于 Router 自身能力裁剪：codec/PT 与 Router 完全一致（含 mediasoup 自动
// 派生的 RTX PT），保证 canConsume 必过且与后续 consumer.rtpParameters 不漂移；
// 扩展只保留 xrtc 会解析的三个 URI。
export function buildClientRtpCapabilities(routerRtpCapabilities) {
  const keepExtUris = new Set([
    'http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time',
    'http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01',
    'http://www.webrtc.org/experiments/rtp-hdrext/abs-capture-time',
  ]);
  return {
    codecs: routerRtpCapabilities.codecs.map((c) => ({ ...c })),
    headerExtensions: routerRtpCapabilities.headerExtensions
      .filter((e) => keepExtUris.has(e.uri))
      .map((e) => ({ kind: e.kind, uri: e.uri, preferredId: e.preferredId, encrypt: false })),
  };
}

// 直接透传 consumer 的 codec（PT 必须与 mediasoup 实际发包 PT 一致）。
// 主 codec PT 已在 Router mediaCodecs 固定为 111/125；RTX 由 mediasoup 自动派生，
// 其 PT/apt 以 consumer.rtpParameters 为准，xrtc 从 SDP 动态学习，不做任何改写。
function remapConsumerCodecs(consumerRtpParameters) {
  return consumerRtpParameters.codecs.map((codec) => ({ ...codec }));
}

// consumer 扩展只保留 xrtc 会解析的三个 URI；id 透传 mediasoup 实际协商值
// （实际 RTP 包的扩展头 id 以此为准，改写会导致 TWCC 等解析错位）。
// 注意：extmap 不写方向属性（对齐 mediasoup-client 生成的远端 SDP）。
// 写方向有两个坑：xrtc 的 extmap 解析只认 tokens[1] 为 URI，带方向会匹配
// 失败导致 TWCC 等扩展静默协商不上；libwebrtc 又可能按 RFC 8285 方向过滤
// 扩展。两个客户端对无方向 extmap 的处理都是正确的。
const XRTC_SUPPORTED_EXT_URIS = new Set([
  'http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time',
  'http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01',
  'http://www.webrtc.org/experiments/rtp-hdrext/abs-capture-time',
]);
function remapConsumerExtensions(headerExtensions, kind) {
  // abs-capture-time 仅视频（与 xrtc offer 行为一致）。
  return (headerExtensions ?? [])
    .filter((e) => XRTC_SUPPORTED_EXT_URIS.has(e.uri))
    .filter((e) => kind === 'video' ||
      e.uri !== 'http://www.webrtc.org/experiments/rtp-hdrext/abs-capture-time')
    .map((e) => ({
      value: e.id,
      uri: e.uri,
    }));
}

// 由 consumer + transport 生成发给 xrtc 的 sendonly offer（§9：setup:actpass、
// 带 a=ice-lite、内联候选、方向 sendonly）。xrtc 回应 setup:active 的 answer。
export function buildSendOnlyOffer({ kind, consumerRtpParameters, transport, mid }) {
  const codecs = remapConsumerCodecs(consumerRtpParameters);
  const primary = codecs.find((c) =>
    (kind === 'video' ? c.mimeType === 'video/H264' : c.mimeType === 'audio/opus'));
  if (!primary) {
    throw fail(`consumer has no supported primary codec for ${kind}`);
  }
  const rtx = codecs.find((c) => c.mimeType === 'video/rtx');

  // sdp-transform 的 rtp/fmtp/rtcpFb/ext 结构。
  const rtp = codecs.map((c) => ({
    payload: c.payloadType,
    codec: c.mimeType.split('/')[1],
    rate: c.clockRate,
    ...(c.channels ? { encoding: c.channels } : {}),
  }));
  const fmtp = [];
  for (const c of codecs) {
    const params = c.parameters ?? {};
    const config = Object.entries(params).map(([k, v]) => `${k}=${v}`).join(';');
    if (config) {
      fmtp.push({ payload: c.payloadType, config });
    }
  }
  const rtcpFb = [];
  for (const fb of primary.rtcpFeedback ?? []) {
    rtcpFb.push(fb.parameter
      ? { payload: primary.payloadType, type: fb.type, subtype: fb.parameter }
      : { payload: primary.payloadType, type: fb.type });
  }
  const ext = remapConsumerExtensions(consumerRtpParameters.headerExtensions, kind);

  const tIce = transport.iceParameters;
  const iceUfrag = tIce.usernameFragment ?? tIce.ufrag;
  const icePwd = tIce.password ?? tIce.pwd;
  const tDtls = transport.dtlsParameters;
  const fp =
    tDtls.fingerprints?.find((f) => f.algorithm === 'sha-256') ??
    tDtls.fingerprints?.[0];
  const candidates = transport.iceCandidates.map((c) => ({
    foundation: c.foundation,
    component: 1,
    transport: (c.protocol ?? 'udp').toLowerCase(),
    priority: c.priority,
    ip: c.address ?? c.ip,
    port: c.port,
    type: c.type,
  }));

  // payloads：视频含 RTX，音频只有主 PT。
  const payloads = kind === 'video' && rtx
    ? `${primary.payloadType} ${rtx.payloadType}`
    : `${primary.payloadType}`;

  const session = {
    version: 0,
    origin: {
      username: '-', sessionId: '0', sessionVersion: '1',
      netType: 'IN', ipVer: 4, address: '0.0.0.0',
    },
    name: '-',
    timing: { start: 0, stop: 0 },
    icelite: 'ice-lite',
    groups: [{ type: 'BUNDLE', mids: String(mid) }],
    msidSemantic: { semantic: 'WMS', token: '' },
    media: [
      {
        type: kind,
        port: 9,
        protocol: 'UDP/TLS/RTP/SAVPF',
        payloads,
        connection: { version: 4, ip: '0.0.0.0' },
        rtcp: { port: 9, netType: 'IN', ipVer: 4, address: '0.0.0.0' },
        iceUfrag,
        icePwd,
        fingerprint: { type: fp.algorithm, hash: fp.value },
        setup: 'actpass',
        mid: String(mid),
        direction: 'sendonly',
        rtcpMux: 'rtcp-mux',
        rtp,
        fmtp,
        rtcpFb,
        ext,
        ssrcs: buildConsumerSsrcLines(consumerRtpParameters, kind),
        ssrcGroups: buildConsumerSsrcGroups(consumerRtpParameters),
        candidates,
        endOfCandidates: 'end-of-candidates',
      },
    ],
  };
  return writeSdp(session);
}

function extractTransportSdpHeader(transport) {
  const tIce = transport.iceParameters;
  const iceUfrag = tIce.usernameFragment ?? tIce.ufrag;
  const icePwd = tIce.password ?? tIce.pwd;
  if (!iceUfrag || !icePwd) {
    throw fail('transport iceParameters missing usernameFragment/password');
  }
  const tDtls = transport.dtlsParameters;
  const fp =
    tDtls.fingerprints?.find((f) => f.algorithm === 'sha-256') ??
    tDtls.fingerprints?.[0];
  if (!fp) {
    throw fail('transport dtlsParameters missing fingerprint');
  }
  const candidates = transport.iceCandidates.map((c) => ({
    foundation: c.foundation,
    component: 1,
    transport: (c.protocol ?? 'udp').toLowerCase(),
    priority: c.priority,
    ip: c.address ?? c.ip,
    port: c.port,
    type: c.type,
  }));
  return { iceUfrag, icePwd, fp, candidates };
}

function buildReceiveSessionShell({ version, media }) {
  return {
    version: 0,
    origin: {
      username: '-', sessionId: '0', sessionVersion: Number(version),
      netType: 'IN', ipVer: 4, address: '0.0.0.0',
    },
    name: '-',
    timing: { start: 0, stop: 0 },
    icelite: 'ice-lite',
    groups: [{
      type: 'BUNDLE',
      mids: media.map((m) => String(m.mid)).join(' '),
    }],
    msidSemantic: { semantic: 'WMS', token: '' },
    media,
  };
}

function buildApplicationOfferMedia({ mid, transport }) {
  if (!transport.sctpParameters) {
    throw fail('transport missing sctpParameters for dataChannel');
  }
  const { iceUfrag, icePwd, fp, candidates } = extractTransportSdpHeader(transport);
  return {
    type: 'application',
    port: 9,
    protocol: 'UDP/DTLS/SCTP',
    payloads: 'webrtc-datachannel',
    connection: { version: 4, ip: '0.0.0.0' },
    iceUfrag,
    icePwd,
    fingerprint: { type: fp.algorithm, hash: fp.value },
    setup: 'actpass',
    mid: String(mid),
    direction: 'sendrecv',
    sctpPort: transport.sctpParameters.port,
    maxMessageSize: transport.sctpParameters.maxMessageSize,
    candidates,
    endOfCandidates: 'end-of-candidates',
  };
}

// 接收侧聚合 Offer（支持纯 AV、AV+DC、纯 DC 首次协商与后续追加）：
//   - 会话壳独立于 AV 槽位（纯 DC 时 slots 为空）；
//   - m-line 按 mid 数值顺序排列，确保纯 DC 先协商后追加 AV 时 index 0 与
//     BUNDLE-tag 永不漂移（满足 RFC 3264 / Unified Plan）。
//   - BUNDLE 保留全部槽位（含 inactive）与 application，避免重协商触发传输重置。
export function buildReceiveOffer({ slots = [], dataChannel = null, transport, version = 1 }) {
  if (!slots.length && !dataChannel) {
    throw fail('receive offer has no media slots or dataChannel');
  }
  const items = slots.map((slot, index) => {
    const parsed = parseSdp(buildSendOnlyOffer({
      kind: slot.kind,
      consumerRtpParameters: slot.rtpParameters,
      transport,
      mid: slot.mid,
    }));
    const media = parsed.media[0];
    if (!slot.active) {
      media.direction = 'inactive';
      delete media.ssrcs;
      delete media.ssrcGroups;
    }
    return { mid: String(slot.mid), order: index, media };
  });
  if (dataChannel) {
    items.push({
      mid: String(dataChannel.mid),
      order: items.length,
      media: buildApplicationOfferMedia({ mid: dataChannel.mid, transport }),
    });
  }
  // 按统一单调 mid 分配序（数字优先）稳定排序，保证历史 m-line 永不换位。
  items.sort((a, b) => {
    const na = /^\d+$/.test(a.mid) ? Number(a.mid) : Number.POSITIVE_INFINITY;
    const nb = /^\d+$/.test(b.mid) ? Number(b.mid) : Number.POSITIVE_INFINITY;
    if (na !== nb) return na - nb;
    return a.order - b.order;
  });
  const session = buildReceiveSessionShell({
    version,
    media: items.map((item) => item.media),
  });
  return writeSdp(session);
}

const TWCC_EXT_URI =
  'http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01';

// §9.2：对 consumer.rtpParameters 做断言式校验。mediasoup 派生的参数一旦偏离
// 桥合成的能力集（RTX/apt/nack/TWCC 扩展缺失），不静默降级为无重传、无估计的
// 下行流，直接抛错让本次 subscribe 失败并回错误给客户端。
export function assertConsumerRtpParameters(kind, rtpParameters) {
  const codecs = rtpParameters?.codecs ?? [];
  const primary = codecs.find((c) =>
    kind === 'video' ? c.mimeType === 'video/H264' : c.mimeType === 'audio/opus');
  if (!primary) {
    throw fail(`consumer missing primary codec for ${kind}`);
  }
  const fb = (primary.rtcpFeedback ?? []).map(
    (f) => `${f.type}${f.parameter ? `:${f.parameter}` : ''}`);
  if (!fb.includes('transport-cc')) {
    throw fail('consumer primary codec missing transport-cc rtcpFeedback');
  }
  const enc = rtpParameters.encodings?.[0];
  if (!enc?.ssrc) {
    throw fail('consumer encodings missing primary ssrc');
  }
  if (kind === 'video') {
    if (!fb.includes('nack') || !fb.includes('nack:pli')) {
      throw fail('consumer video codec missing nack / nack pli rtcpFeedback');
    }
    const rtx = codecs.find((c) => c.mimeType === 'video/rtx');
    if (!rtx || Number(rtx.parameters?.apt) !== primary.payloadType) {
      throw fail('consumer video missing RTX codec or apt != primary PT');
    }
    if (!enc.rtx?.ssrc) {
      throw fail('consumer video encodings missing rtx.ssrc');
    }
  }
  // TWCC 扩展必须带具体 id，否则下行包没有 transport-cc 头，mediasoup 接收侧
  // 带宽估计失效（xrtc 发出的 transport-cc feedback 无对象可评）。
  const twcc = (rtpParameters.headerExtensions ?? []).find(
    (e) => e.uri === TWCC_EXT_URI);
  if (!twcc || !Number.isInteger(twcc.id)) {
    throw fail('consumer missing transport-cc header extension id');
  }
}

// consumer 的 SSRC（mediasoup 重新分配，与 producer 无关）转 sdp-transform ssrcs。
function buildConsumerSsrcLines(rtpParameters, kind) {
  const enc = rtpParameters.encodings?.[0];
  if (!enc || !enc.ssrc) {
    return [];
  }
  const cname = rtpParameters.rtcp?.cname ?? 'mediasoup';
  const ssrcs = [
    { id: enc.ssrc, attribute: 'cname', value: cname },
    { id: enc.ssrc, attribute: 'mslabel', value: cname },
    { id: enc.ssrc, attribute: 'label', value: `${kind}-consumer` },
  ];
  if (enc.rtx?.ssrc) {
    ssrcs.push(
      { id: enc.rtx.ssrc, attribute: 'cname', value: cname },
      { id: enc.rtx.ssrc, attribute: 'mslabel', value: cname },
      { id: enc.rtx.ssrc, attribute: 'label', value: `${kind}-consumer-rtx` },
    );
  }
  return ssrcs;
}

function buildConsumerSsrcGroups(rtpParameters) {
  const enc = rtpParameters.encodings?.[0];
  if (!enc?.rtx?.ssrc) {
    return [];
  }
  return [{ semantics: 'FID', ssrcs: `${enc.ssrc} ${enc.rtx.ssrc}` }];
}

// 从 xrtc 的 answer 提取 DTLS 参数（transport.connect 用）。
// mediasoup 的 dtlsParameters.role 描述「对端角色」：xrtc answer 为
// setup:active，即 xrtc 主动当 DTLS client，因此这里传 'client'，
// mediasoup 据此自行承担 DTLS server。传 'server' 会导致双方角色冲突、握手失败。
export function parseAnswerDtls(answerSdp) {
  const parsed = parseSdp(answerSdp);
  const first = parsed.media?.[0];
  // Android 兼容：与 parseOffer 相同的「媒体级 ?? 会话级」回退——现代
  // libwebrtc 可能把 a=ice-ufrag/ice-pwd/a=fingerprint/a=setup 只写在
  // 会话级，sdp-transform 解析到 parsed.* 而不进 media。
  const fingerprint = first?.fingerprint ?? parsed.fingerprint;
  const iceUfrag = first?.iceUfrag ?? parsed.iceUfrag;
  const icePwd = first?.icePwd ?? parsed.icePwd;
  if (!fingerprint?.type || !fingerprint?.hash) {
    throw fail('xrtc answer missing DTLS fingerprint');
  }
  if (!iceUfrag || !icePwd) {
    throw fail('xrtc answer missing ICE ufrag/pwd');
  }
  return {
    dtlsParameters: {
      role: 'client',
      fingerprints: [
        { algorithm: fingerprint.type, value: fingerprint.hash },
      ],
    },
    setup: first?.setup ?? parsed.setup,
  };
}
