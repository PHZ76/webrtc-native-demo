// P0 自动化自测：同一房间两个 peer（A/B）互推互拉，断言帧活动、producerClosed
// 通知与对端清理。结果经 window.__selfTestResult 与 postMessage 暴露给外层。
import { SignalClient } from './signaling.js';
import { MediaSession } from './mediasession.js';

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

async function waitFor(desc, predicate, timeoutMs = 15000, intervalMs = 300, details = () => undefined) {
  const deadline = Date.now() + timeoutMs;
  let last;
  while (Date.now() < deadline) {
    last = await predicate();
    if (last) {
      return last;
    }
    await sleep(intervalMs);
  }
  throw new Error(`timeout waiting for: ${desc} (last=${JSON.stringify(last)}) ` +
    `details=${JSON.stringify(details())}`);
}

async function makePeer(name, roomId, container) {
  const wsUrl = `${location.protocol === 'https:' ? 'wss' : 'ws'}://${location.host}/ws`;
  const signal = new SignalClient(wsUrl);
  const session = new MediaSession({ signal, logger: () => {}, mediaContainer: container });
  await signal.connect();
  // 鉴权 token：默认通用调试 token "xrtc"（room="*"/pubsub，随机房间
  // 自测可直接用）；生产部署经 URL ?token=... 传入正式 token。
  const token = new URLSearchParams(location.search).get('token') ?? 'xrtc';
  const joined = await signal.request('join', {
    roomId,
    displayName: name,
    ...(token ? { token } : {}),
  });
  signal.on('newProducer', (info) => {
    session.consumeProducer(info).catch(() => {});
  });
  signal.on('producerClosed', (info) => {
    session.removeConsumer(info.producerId);
    if (info.resetReceive || info.sessionId) {
      session.applyRenegotiation(info).catch(() => {});
    }
  });
  signal.on('renegotiate', (info) => session.applyRenegotiation(info).catch(() => {}));
  signal.on('producerDemand', (info) => session.onProducerDemand(info));
  return { signal, session, joined, name };
}

async function run() {
  const results = [];
  const check = (name, ok, detail = '') => {
    results.push({ name, ok: Boolean(ok), detail });
    // eslint-disable-next-line no-console
    console.log(`[selftest] ${ok ? 'PASS' : 'FAIL'} ${name} ${detail}`);
  };
  const roomId = `selftest-${Date.now()}`;
  const container = document.getElementById('grid');

  let peerA;
  let peerB;
  let peerC;
  let peerD;
  try {
    peerA = await makePeer('selftest-A', roomId, container);
    const kindsA = await peerA.session.publish('selftest-A');
    check('A publishes video+audio', kindsA.includes('video') && kindsA.includes('audio'), kindsA.join(','));

    peerB = await makePeer('selftest-B', roomId, container);
    check('B join sees A producers', peerB.joined.producers.length >= 2,
      `count=${peerB.joined.producers.length}`);
    const kindsB = await peerB.session.publish('selftest-B');
    check('B publishes video+audio', kindsB.includes('video') && kindsB.includes('audio'), kindsB.join(','));

    // B 立即消费 join 时已存在的 A 的 producer。
    for (const info of peerB.joined.producers) {
      await peerB.session.consumeProducer(info);
    }

    // 等待双方各自看到对方 2 路 consumer。
    await waitFor('A has 2 consumers', async () => peerA.session.snapshot().consumerCount === 2);
    await waitFor('B has 2 consumers', async () => peerB.session.snapshot().consumerCount === 2);
    check('mutual consumers established', true);

    // 帧活动：两路视频 consumer 都应收到真实视频帧（编码/解码链路打通）。
    await waitFor('both video consumers receive frames', async () => {
      const snaps = [peerA.session.snapshot(), peerB.session.snapshot()];
      const videoConsumers = snaps.flatMap((s) => s.consumers.filter((c) => c.kind === 'video'));
      return videoConsumers.length === 2 && videoConsumers.every((c) => c.frames > 3);
    }, 20000);
    const frameSnap = [peerA.session.snapshot(), peerB.session.snapshot()]
      .flatMap((s) => s.consumers.filter((c) => c.kind === 'video'))
      .map((c) => c.frames);
    check('video frames flowing both directions', frameSnap.every((f) => f > 3), `frames=[${frameSnap.join(',')}]`);
    check('A/B share one receive PC', [peerA, peerB].every((p) => {
      const s = p.session.snapshot();
      return s.receivePeerConnections === 1 && s.receiveTransceivers === 2;
    }));

    const aVideo = peerB.joined.producers.find((p) => p.kind === 'video');
    await peerB.session.unsubscribe(aVideo.producerId);
    check('active closeConsumer removes subscription',
      peerB.session.snapshot().consumerCount === 1);
    await peerB.session.consumeProducer(aVideo);
    await waitFor('resubscribed video flows', async () => {
      const c = peerB.session.snapshot().consumers.find((p) => p.producerId === aVideo.producerId);
      return c && c.frames > 3;
    });
    check('closeConsumer and resubscribe succeed', true);

    // C 动态加入：A/B 已建立的接收 PC 通过重协商追加两个 m-line。
    peerC = await makePeer('selftest-C', roomId, container);
    const kindsC = await peerC.session.publish('selftest-C');
    check('C publishes video+audio', kindsC.includes('video') && kindsC.includes('audio'));
    for (const info of peerC.joined.producers) {
      await peerC.session.consumeProducer(info);
    }
    await waitFor('three peers have four consumers each', async () =>
      [peerA, peerB, peerC].every((p) => p.session.snapshot().consumerCount === 4));
    check('all remote tracks share one receive PC', [peerA, peerB, peerC].every((p) => {
      const s = p.session.snapshot();
      return s.receivePeerConnections === 1 && s.receiveTransceivers === 4;
    }));
    await waitFor('new video tracks flow after renegotiation', async () => {
      const snaps = [peerA, peerB, peerC].map((p) => p.session.snapshot());
      const videos = snaps.flatMap((s) => s.consumers.filter((c) => c.kind === 'video'));
      return videos.length === 6 && videos.every((c) => c.frames > 3);
    }, 20000);
    check('dynamic renegotiation keeps all video tracks flowing', true);

    await peerB.session.recoverReceive();
    check('resetReceive restores all desired subscriptions', (() => {
      const s = peerB.session.snapshot();
      return s.consumerCount === 4 && s.receivePeerConnections === 1 &&
        s.receiveTransceivers === 4;
    })());
    await waitFor('video flows after receive recovery', async () => {
      const videos = peerB.session.snapshot().consumers.filter((c) => c.kind === 'video');
      return videos.length === 2 && videos.every((c) => c.frames > 3);
    }, 20000);

    // producerClosed：A 关闭视频 producer，B/C 的对应 consumer 应被移除。
    const beforeB = peerB.session.snapshot().consumerCount;
    await peerA.session.closeProducer('video');
    await waitFor('B consumer removed after producerClosed',
      async () => peerB.session.snapshot().consumerCount === beforeB - 1);
    check('producerClosed propagates and removes consumer', true,
      `${beforeB} -> ${peerB.session.snapshot().consumerCount}`);

    // D 加入后复用 B/C 已停止的视频槽位，并立即完成新一轮协商。
    peerD = await makePeer('selftest-D', roomId, container);
    check('D sees current producers before publishing', peerD.joined.producers.length === 5,
      JSON.stringify(peerD.joined.producers.map((p) => [p.name, p.kind])));
    await peerD.session.publish('selftest-D');
    for (const info of peerD.joined.producers) {
      await peerD.session.consumeProducer(info);
    }
    await waitFor('four peers resubscribe after slot reuse', async () =>
      peerA.session.snapshot().consumerCount === 6 &&
      peerB.session.snapshot().consumerCount === 5 &&
      peerC.session.snapshot().consumerCount === 5 &&
      peerD.session.snapshot().consumerCount === 5,
      15000, 300,
      () => [peerA, peerB, peerC, peerD].map((p) => p.session.snapshot()));
    check('inactive video slots are reused', [peerB, peerC].every((p) => {
      const s = p.session.snapshot();
      return s.receivePeerConnections === 1 && s.receiveTransceivers === 5;
    }));
    await waitFor('video flows in reused slots', async () => {
      const videos = [peerB, peerC, peerD].flatMap((p) =>
        p.session.snapshot().consumers.filter((c) => c.kind === 'video'));
      return videos.length === 6 && videos.every((c) => c.frames > 3);
    }, 20000);
    check('slot reuse keeps all video tracks flowing', true);

    await peerD.session.publish('selftest-D', 'fake', { append: true });
    check('append audio/video on the same send PC', (() => {
      const s = peerD.session.snapshot();
      return s.producers.length === 4 && s.sendPeerConnections === 1 &&
        s.sendTransceivers === 4;
    })());
    await peerD.session.closeProducer('video');
    check('remove one producer and renegotiate remaining tracks', (() => {
      const s = peerD.session.snapshot();
      return s.producers.length === 3 && s.sendPeerConnections === 1;
    })());

    await waitFor('final subscriptions settled', async () => {
      const resources = await (await fetch('/debug/resources')).json();
      const room = resources.rooms.find((r) => r.roomId === roomId);
      return room && room.peers === 4 && room.transports === 8 &&
        room.producers === 8 && room.consumers === 24;
    }, 20000);

    // 服务端资源计数（断开前应非零）。
    const beforeClose = await (await fetch('/debug/resources')).json();
    const roomRes = beforeClose.rooms.find((r) => r.roomId === roomId);
    check('server resources active before disconnect',
      roomRes && roomRes.peers === 4 && roomRes.transports === 8 && roomRes.producers === 8,
      JSON.stringify(roomRes));
  } catch (err) {
    check('self-test exception', false, err.message);
  } finally {
    // 断开：触发服务端 close 清理路径。
    await peerA?.session.close().catch(() => {});
    peerA?.signal.close();
    await peerB?.session.close().catch(() => {});
    peerB?.signal.close();
    await peerC?.session.close().catch(() => {});
    peerC?.signal.close();
    await peerD?.session.close().catch(() => {});
    peerD?.signal.close();
    await sleep(1500);
    try {
      const after = await (await fetch('/debug/resources')).json();
      const leftover = after.rooms.find((r) => r.roomId === roomId);
      check('server resources released after disconnect', !leftover,
        leftover ? JSON.stringify(leftover) : 'room removed');
    } catch (err) {
      check('server cleanup query', false, err.message);
    }
  }

  const passed = results.every((r) => r.ok);
  const summary = { passed, results, at: new Date().toISOString() };
  window.__selfTestResult = summary;
  document.getElementById('result').textContent = passed ? 'ALL PASS' : 'FAILED';
  document.getElementById('detail').textContent = JSON.stringify(results, null, 2);
  window.parent?.postMessage({ type: 'selftest-done', summary }, '*');
}

run();
