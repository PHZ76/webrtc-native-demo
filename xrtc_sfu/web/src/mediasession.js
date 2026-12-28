function createFakeVideoTrack(label, fps = 30) {
  const canvas = document.createElement('canvas');
  canvas.width = 320;
  canvas.height = 180;
  const ctx = canvas.getContext('2d');
  let frame = 0;
  const timer = setInterval(() => {
    frame += 1;
    ctx.fillStyle = '#0b1020';
    ctx.fillRect(0, 0, canvas.width, canvas.height);
    ctx.fillStyle = '#39d0c0';
    ctx.font = '16px monospace';
    ctx.fillText(label, 12, 28);
    ctx.fillText(`frame ${frame}`, 12, 52);
    ctx.fillText(new Date().toISOString().slice(11, 19), 12, 76);
    ctx.fillStyle = '#e0563b';
    ctx.fillRect(20 + (frame % 240), 110, 36, 36);
  }, Math.round(1000 / fps));
  const track = canvas.captureStream(fps).getVideoTracks()[0];
  track._fakeTimer = timer;
  return track;
}

function createFakeAudioTrack() {
  const Ctx = window.AudioContext || window.webkitAudioContext;
  if (!Ctx) {
    return null;
  }
  const ctx = new Ctx();
  const osc = ctx.createOscillator();
  const gain = ctx.createGain();
  gain.gain.value = 0.02;
  osc.frequency.value = 220;
  osc.connect(gain);
  osc.start();
  const dest = ctx.createMediaStreamDestination();
  gain.connect(dest);
  const track = dest.stream.getAudioTracks()[0];
  track._audioCtx = ctx;
  return track;
}

function stopTrack(track) {
  if (!track) {
    return;
  }
  track.onended = null;
  clearInterval(track._fakeTimer);
  track._audioCtx?.close().catch(() => {});
  track.stop();
}

function getUserMediaWithTimeout(constraints, timeoutMs = 15000) {
  let timedOut = false;
  let timer = null;
  const mediaPromise = navigator.mediaDevices.getUserMedia(constraints).then((stream) => {
    if (timedOut) {
      // 超时后才返回的流立即释放，防止摄像头/麦克风一直被占用。
      for (const track of stream.getTracks()) {
        track.stop();
      }
      return null;
    }
    return stream;
  });
  const timeoutPromise = new Promise((_, reject) => {
    timer = setTimeout(() => {
      timedOut = true;
      reject(new Error(`获取摄像头/麦克风超时（${Math.round(timeoutMs / 1000)}s），请检查设备是否被占用或浏览器权限弹窗`));
    }, timeoutMs);
  });
  return Promise.race([mediaPromise, timeoutPromise]).finally(() => {
    clearTimeout(timer);
  });
}

async function waitIceGathering(pc) {
  if (pc.iceGatheringState === 'complete') {
    return;
  }
  await new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      pc.removeEventListener('icegatheringstatechange', onChange);
      reject(new Error('ICE candidate gathering timed out'));
    }, 10000);
    const onChange = () => {
      if (pc.iceGatheringState === 'complete') {
        clearTimeout(timer);
        pc.removeEventListener('icegatheringstatechange', onChange);
        resolve();
      }
    };
    pc.addEventListener('icegatheringstatechange', onChange);
  });
}

function preferSupportedCodecs(transceiver, kind) {
  const capabilities = RTCRtpSender.getCapabilities(kind);
  const codecs = capabilities?.codecs ?? [];
  const preferred = kind === 'video'
    ? codecs.filter((c) => c.mimeType.toLowerCase() === 'video/h264' ||
      c.mimeType.toLowerCase() === 'video/rtx')
    : codecs.filter((c) => c.mimeType.toLowerCase() === 'audio/opus');
  if (!preferred.some((c) => c.mimeType.toLowerCase() === `video/h264`) && kind === 'video') {
    throw new Error('browser does not support H264');
  }
  if (!preferred.some((c) => c.mimeType.toLowerCase() === 'audio/opus') && kind === 'audio') {
    throw new Error('browser does not support Opus');
  }
  transceiver.setCodecPreferences(preferred);
}

export class MediaSession {
  constructor({ signal, logger = () => {}, mediaContainer = null, focusContainer = null }) {
    this.signal = signal;
    this.log = logger;
    this.container = mediaContainer;
    this.focusContainer = focusContainer;
    this.producers = new Map();
    this.consumers = new Map();
    this.dataProducers = new Map();
    this.dataConsumers = new Map();
    this.desiredDataProducers = new Map();
    this.hasPublishDataSdp = false;
    this.onDataMessage = null;
    this.peerTiles = new Map();
    this.producerDirectory = new Map();
    this.desiredProducers = new Map();
    // consumerId -> 最新档位（layersChange 事件可能早于 subscribeAnswer 到达，先缓存）
    this.pendingLayers = new Map();
    // producerId -> boolean（producerDemand 可能早于 publish 响应到达，先缓存）
    this.pendingDemand = new Map();
    this.recoveringReceive = false;
    this.localTracks = [];
    this.sendPc = null;
    this.recvPc = null;
    this.receiveQueue = Promise.resolve();
    this.receiveEpoch = 0;
    this.publishSource = null;
    this.fakeFps = 30;
    this.focused = null;
    this._lastDown = new Map();
    this._demandQueue = Promise.resolve();
    this._closed = false;
    this.onLocalTrackEnded = null;
  }

  // 释放指定 kind 的旧本地轨道（切到 camera 前先释放硬件设备，避免设备占用导致 getUserMedia 挂起）。
  async _releaseLocalHardwareTracks(kinds) {
    for (const kind of kinds) {
      const idx = this.localTracks.findIndex((t) => t.kind === kind);
      if (idx === -1) {
        continue;
      }
      const oldTrack = this.localTracks[idx];
      const producer = [...this.producers.values()].find((p) => p.track === oldTrack);
      if (producer?.sender && this.sendPc && this.sendPc.signalingState !== 'closed') {
        try {
          await producer.sender.replaceTrack(null);
        } catch {
          // ignore
        }
      }
      stopTrack(oldTrack);
      this.localTracks.splice(idx, 1);
      if (producer) {
        producer.track = null;
      }
    }
  }

  async _acquireTracks(source, opts = {}) {
    const fakeFps = opts.fakeFps ?? this.fakeFps ?? 30;
    if (source === 'camera') {
      if (!navigator.mediaDevices?.getUserMedia) {
        throw new Error('mediaDevices unavailable');
      }
      // 若当前正占用真实摄像头/麦克风，先释放旧硬件再重新申请，避免 Windows/Chrome 驱动层挂起。
      if (!opts.append && (this.publishSource === 'camera' || this.publishSource === 'screen')) {
        await this._releaseLocalHardwareTracks(['video', 'audio']);
      }
      const stream = await getUserMediaWithTimeout({
        video: { width: { ideal: 1280 }, height: { ideal: 720 } },
        audio: true,
      }, 15000);
      return stream.getTracks();
    }
    if (source === 'screen') {
      if (!navigator.mediaDevices?.getDisplayMedia) {
        throw new Error('mediaDevices unavailable');
      }
      const stream = await navigator.mediaDevices.getDisplayMedia({ video: true });
      const tracks = stream.getVideoTracks();
      // 若当前已有活着的真实麦克风轨道，直接复用，避免二次 getUserMedia 冲突或权限挂起。
      const reusableMic = !opts.append &&
        (this.publishSource === 'camera' || this.publishSource === 'screen')
        ? this.localTracks.find((t) => t.kind === 'audio' && t.readyState === 'live')
        : null;
      if (reusableMic) {
        tracks.push(reusableMic);
      } else {
        try {
          const mic = await getUserMediaWithTimeout({ audio: true }, 8000);
          tracks.push(...mic.getAudioTracks());
        } catch {
          this.log('mic unavailable for screen share, video only');
        }
      }
      return tracks;
    }
    const tracks = [createFakeVideoTrack(`pub:${this.peerName}`, fakeFps)];
    const audio = createFakeAudioTrack();
    if (audio) {
      tracks.push(audio);
    }
    return tracks;
  }

  async publish(name, source = 'fake', opts = {}) {
    this.peerName = name;
    const nextFakeFps = opts.fakeFps ?? this.fakeFps ?? 30;
    const prevSource = this.publishSource;
    const tracks = await this._acquireTracks(source, { ...opts, fakeFps: nextFakeFps });
    // 仅记录本次新创建的轨道（不含复用的已有麦克风），失败时只回收新轨道。
    const newlyCreatedTracks = tracks.filter((t) => !this.localTracks.includes(t));
    if (this._closed) {
      newlyCreatedTracks.forEach(stopTrack);
      throw new Error('session closed');
    }
    const created = !this.sendPc;
    const pc = this.sendPc ?? new RTCPeerConnection();
    this.sendPc = pc;
    if (created) {
      pc.onconnectionstatechange = () => {
        if (pc.connectionState === 'failed' && this.sendPc === pc && !this._closed) {
          this.recoverPublish().catch((err) => this.log(`publish recovery failed: ${err.message}`));
        }
      };
    }
    let needNegotiate = created || Boolean(opts.append);
    try {
      for (const track of tracks) {
        if (!opts.append && this.localTracks.includes(track)) {
          // 复用的已有轨道（如 camera → screen 复用麦克风），无需替换。
          continue;
        }
        const previous = opts.append
          ? null
          : this.localTracks.find((item) => item.kind === track.kind);
        const prevProducer = opts.append
          ? null
          : [...this.producers.values()].find(
              (item) => (previous && item.track === previous) ||
                (!previous && item.kind === track.kind));
        const transceiver = prevProducer
          ? pc.getTransceivers().find(
              (item) => (previous && item.sender.track === previous) ||
                item.mid === prevProducer.mid)
          : (previous ? pc.getTransceivers().find((item) => item.sender.track === previous) : null);

        if (transceiver && prevProducer) {
          transceiver.direction = 'sendonly';
          prevProducer.track = track;
          prevProducer.close = () => stopTrack(track);
          if (previous) {
            this.localTracks[this.localTracks.indexOf(previous)] = track;
          } else {
            this.localTracks.push(track);
          }
          // 仅在有订阅需求时推给 sender；无人观看时保持 sender.track=null，避免多余 RTP。
          await this._enqueueDemand(prevProducer);
          if (previous) {
            stopTrack(previous);
          }
        } else {
          const added = pc.addTransceiver(track, {
            direction: 'sendonly',
            streams: [new MediaStream([track])],
          });
          preferSupportedCodecs(added, track.kind);
          this.localTracks.push(track);
          needNegotiate = true;
        }
      }

      if (needNegotiate) {
        await this._negotiatePublish();
      }

      // 非 append 切源时，关闭新源不再包含的旧 kind（如从 fake/camera 切到无麦 screen 时关掉旧 audio）。
      // 放在 _negotiatePublish 之后，确保新增轨道已写入 producers，避免误触发 producers.size === 0。
      let closedStale = false;
      if (!opts.append) {
        const nextKinds = new Set(tracks.map((t) => t.kind));
        const staleKinds = [...new Set([...this.producers.values()].map((p) => p.kind))]
          .filter((kind) => !nextKinds.has(kind));
        for (const kind of staleKinds) {
          await this.closeProducer(kind);
          closedStale = true;
        }
      }

      if (!needNegotiate && !closedStale) {
        this.log(`switched tracks in-place (${[...this.producers.values()].map((p) => `${p.kind}@${p.mid}`).join(',')})`);
      }

      // 监听外部终止（如用户点击浏览器“停止共享”悬浮条）。
      if (source === 'screen' || source === 'camera') {
        for (const track of newlyCreatedTracks) {
          if (track.kind === 'video') {
            track.onended = () => {
              if (!this._closed && this.localTracks.includes(track)) {
                this.log(`local ${source} video track ended by system`);
                this.onLocalTrackEnded?.(track);
              }
            };
          }
        }
      }

      this.publishSource = source;
      this.fakeFps = nextFakeFps;
      return [...new Set([...this.producers.values()].map((p) => p.kind))];
    } catch (err) {
      newlyCreatedTracks.forEach(stopTrack);
      this.publishSource = prevSource;
      if (created) {
        pc.close();
        this.sendPc = null;
        this.producers.clear();
        this.localTracks = [];
        this.publishSource = null;
      }
      throw err;
    }
  }

  async _negotiatePublish() {
    const pc = this.sendPc;
    const prevByMid = new Map(
      [...this.producers.values()].map((item) => [item.mid, item]));
    await pc.setLocalDescription(await pc.createOffer());
    await waitIceGathering(pc);
    const result = await this.signal.request('publish', {
      sdpOffer: pc.localDescription.sdp,
    });
    await pc.setRemoteDescription({ type: 'answer', sdp: result.sdpAnswer });
    this.producers.clear();
    for (const info of result.producers) {
      const transceiver = pc.getTransceivers().find((item) => item.mid === info.mid);
      const prev = prevByMid.get(info.mid);
      const track = transceiver?.sender.track ?? prev?.track;
      if (!transceiver || !track) {
        throw new Error(`local track missing for mid=${info.mid}`);
      }
      const demanded = this.pendingDemand.has(info.id)
        ? this.pendingDemand.get(info.id)
        : (prev && prev.id === info.id ? prev.demanded : false);
      this.pendingDemand.delete(info.id);
      const entry = {
        id: info.id,
        mid: info.mid,
        kind: info.kind,
        track,
        sender: transceiver.sender,
        demanded,
        close: () => stopTrack(track),
      };
      this.producers.set(info.id, entry);
      await this._enqueueDemand(entry);
    }
    this.log(`published ${[...this.producers.values()].map((p) => `${p.kind}@${p.mid}`).join(',')}`);
  }

  _enqueueDemand(entry) {
    const run = () => this._applyProducerDemand(entry);
    const next = this._demandQueue.then(run, run);
    this._demandQueue = next.catch(() => {});
    return next;
  }

  async _applyProducerDemand(entry) {
    if (!entry?.sender || !this.sendPc || this.sendPc.signalingState === 'closed') {
      return;
    }
    if (this.producers.get(entry.id) !== entry) {
      return;
    }
    const target = entry.demanded ? entry.track : null;
    if (entry.sender.track === target) {
      return;
    }
    try {
      await entry.sender.replaceTrack(target);
    } catch (err) {
      this.log(`producerDemand replaceTrack failed (${entry.kind}@${entry.mid}): ${err.message}`);
    }
  }

  onProducerDemand(info) {
    if (!info || typeof info.producerId !== 'string') {
      return;
    }
    const active = Boolean(info.active);
    const entry = this.producers.get(info.producerId);
    if (!entry) {
      this.pendingDemand.set(info.producerId, active);
      return;
    }
    if (entry.demanded === active) {
      return;
    }
    entry.demanded = active;
    this.log(`producerDemand ${entry.kind}@${entry.mid} active=${active}`);
    this._enqueueDemand(entry);
  }

  async recoverPublish() {
    if (this._closed || !this.sendPc) {
      return;
    }
    const source = this.publishSource ?? 'fake';
    const fakeFps = this.fakeFps ?? 30;
    await this.signal.request('resetPublish');
    if (this._closed) {
      return;
    }
    this._clearLocalDataProducers();
    this.sendPc?.close();
    this.sendPc = null;
    this.producers.clear();
    this.pendingDemand.clear();
    this.localTracks.forEach(stopTrack);
    this.localTracks = [];
    this.publishSource = null;
    await this.publish(this.peerName, source, { fakeFps });
  }

  _clearLocalDataProducers() {
    for (const entry of this.dataProducers.values()) {
      try {
        entry.channel?.close();
      } catch {
        // ignore
      }
    }
    this.dataProducers.clear();
    this.hasPublishDataSdp = false;
  }

  // 发布 DataChannel（DC_FORWARD §6.3）：必须先有音视频发布 PC；
  // 首条 DC 会触发一次重协商把 m=application 加入 SDP，后续 DC 无需重协商。
  async publishData(label, opts = {}) {
    if (!this.sendPc || this.producers.size === 0) {
      throw new Error('publishData requires active av publish first');
    }
    const ordered = opts.ordered !== undefined ? Boolean(opts.ordered) : true;
    const protocol = opts.protocol ?? '';
    const req = { label, protocol, ordered };
    if (!ordered && opts.maxRetransmits != null) {
      req.maxRetransmits = Number(opts.maxRetransmits);
    }
    if (!ordered && opts.maxPacketLifeTime != null) {
      req.maxPacketLifeTime = Number(opts.maxPacketLifeTime);
    }
    const res = await this.signal.request('publishData', req);
    const needSdp = !this.hasPublishDataSdp;
    const dcInit = {
      negotiated: true,
      id: res.streamId,
      ordered,
      ...(protocol ? { protocol } : {}),
    };
    if (!ordered && opts.maxRetransmits != null) {
      dcInit.maxRetransmits = Number(opts.maxRetransmits);
    }
    if (!ordered && opts.maxPacketLifeTime != null) {
      dcInit.maxPacketLifeTime = Number(opts.maxPacketLifeTime);
    }
    const channel = this.sendPc.createDataChannel(label, dcInit);
    const entry = {
      id: res.dataProducerId,
      label,
      protocol,
      streamId: res.streamId,
      ordered,
      channel,
    };
    channel.onopen = () => {
      this.log(`dataProducer open label=${label} sid=${res.streamId}`);
    };
    channel.onclose = () => {
      this.log(`dataProducer closed label=${label} sid=${res.streamId}`);
    };
    this.dataProducers.set(res.dataProducerId, entry);
    if (needSdp) {
      try {
        await this._negotiatePublish();
        this.hasPublishDataSdp = true;
      } catch (err) {
        try { channel.close(); } catch { /* ignore */ }
        this.dataProducers.delete(res.dataProducerId);
        throw err;
      }
    }
    this.log(`published dataChannel label=${label} sid=${res.streamId} sdp=${needSdp}`);
    return entry;
  }

  sendData(labelOrId, payload) {
    let entry = this.dataProducers.get(labelOrId);
    if (!entry) {
      entry = [...this.dataProducers.values()].find((e) => e.label === labelOrId);
    }
    if (!entry || !entry.channel || entry.channel.readyState !== 'open') {
      throw new Error(`dataChannel not open: ${labelOrId}`);
    }
    entry.channel.send(payload);
  }

  async closeDataProducer(dataProducerId) {
    const entry = this.dataProducers.get(dataProducerId);
    if (!entry) {
      return;
    }
    await this.signal.request('closeDataProducer', { dataProducerId });
    try {
      entry.channel?.close();
    } catch {
      // ignore
    }
    this.dataProducers.delete(dataProducerId);
  }

  localStream() {
    return this.localTracks.length ? new MediaStream(this.localTracks) : null;
  }

  _queueReceive(run) {
    const result = this.receiveQueue.then(run, run);
    const recovered = result.catch(async (err) => {
      this.log(`receive negotiation failed: ${err.message}; recovering`);
      await this._recoverReceive();
    });
    this.receiveQueue = recovered.catch(() => {});
    return recovered;
  }

  consumeProducer(info) {
    this.desiredProducers.set(info.producerId, info);
    return this._queueReceive(async () => {
      if (!this.consumers.has(info.producerId)) {
        await this._consumeProducer(info);
      }
    });
  }

  consumeDataProducer(info) {
    this.desiredDataProducers.set(info.dataProducerId, info);
    return this._queueReceive(async () => {
      if (!this.dataConsumers.has(info.dataProducerId)) {
        await this._consumeDataProducer(info);
      }
    });
  }

  applyRenegotiation(info) {
    const epoch = this.receiveEpoch;
    return this._queueReceive(() => {
      if (epoch !== this.receiveEpoch) {
        this.log('discard stale renegotiation offer');
        return null;
      }
      return this._applyReceiveOffer(info);
    });
  }

  recoverReceive() {
    return this._queueReceive(() => this._recoverReceive());
  }

  resetReceive() {
    this.receiveEpoch += 1;
    this.recvPc?.close();
    this.recvPc = null;
  }

  async _recoverReceive() {
    if (this._closed || this.recoveringReceive) return;
    this.recoveringReceive = true;
    const desired = [...this.desiredProducers.values()];
    const desiredData = [...this.desiredDataProducers.values()];
    try {
      await this.signal.request('resetReceive');
      this.resetReceive();
      for (const producerId of [...this.consumers.keys()]) {
        this.removeConsumer(producerId, true);
      }
      for (const dpId of [...this.dataConsumers.keys()]) {
        this.removeDataConsumer(dpId, true);
      }
      for (const info of desired) {
        await this._consumeProducer(info);
        await new Promise((resolve) => setTimeout(resolve, 60));
      }
      for (const info of desiredData) {
        await this._consumeDataProducer(info);
      }
      this.log(`receive recovery completed with ${desired.length} av + ${desiredData.length} data subscriptions`);
    } catch (err) {
      this.log(`receive recovery failed: ${err.message}`);
      throw err;
    } finally {
      this.recoveringReceive = false;
    }
  }

  async _applyReceiveOffer(started, { beforeAnswer = null } = {}) {
    if (started.resetReceive) {
      this.resetReceive();
      return null;
    }
    const created = !this.recvPc;
    const pc = this.recvPc ?? new RTCPeerConnection();
    this.recvPc = pc;
    if (created) {
      pc.onconnectionstatechange = () => {
        if (pc.connectionState === 'failed' && this.recvPc === pc) {
          this._queueReceive(() => this._recoverReceive()).catch(() => {});
        }
      };
    }
    try {
      await pc.setRemoteDescription({ type: 'offer', sdp: started.sdpOffer });
      if (beforeAnswer) {
        beforeAnswer(pc);
      }
      await pc.setLocalDescription(await pc.createAnswer());
      await waitIceGathering(pc);
      const answered = await this.signal.request('subscribeAnswer', {
        sessionId: started.sessionId,
        sdpAnswer: pc.localDescription.sdp,
      });
      return { pc, answered };
    } catch (err) {
      if (created) {
        pc.close();
        this.recvPc = null;
      }
      throw err;
    }
  }

  async _consumeDataProducer(info, negotiateRetry = 0) {
    let started;
    try {
      started = await this.signal.request('subscribeData', {
        dataProducerId: info.dataProducerId,
      });
    } catch (err) {
      if (err.message.includes('unknown dataProducer') || err.message.includes('not found')) {
        this.desiredDataProducers.delete(info.dataProducerId);
        this.log(`dataProducer disappeared before subscribeData: ${info.dataProducerId}`);
        return;
      }
      if (err.message.includes('another subscription is being negotiated') && negotiateRetry < 20) {
        await new Promise((resolve) => setTimeout(resolve, 50));
        return this._consumeDataProducer(info, negotiateRetry + 1);
      }
      throw err;
    }

    let channel = null;
    const attachChannel = (pc) => {
      channel = pc.createDataChannel(started.label, {
        negotiated: true,
        id: started.streamId,
        ordered: started.ordered ?? true,
        ...(started.protocol ? { protocol: started.protocol } : {}),
      });
      const entry = {
        dataConsumerId: started.dataConsumerId,
        dataProducerId: info.dataProducerId,
        peerId: info.peerId,
        name: info.name ?? '',
        label: started.label,
        protocol: started.protocol ?? '',
        streamId: started.streamId,
        ordered: started.ordered ?? true,
        channel,
        messages: 0,
      };
      channel.onopen = () => {
        this.log(`dataConsumer open from=${entry.name || entry.peerId} label=${entry.label} sid=${entry.streamId}`);
      };
      channel.onmessage = (ev) => {
        entry.messages += 1;
        this.onDataMessage?.({
          peerId: entry.peerId,
          peerName: entry.name,
          dataProducerId: entry.dataProducerId,
          label: entry.label,
          data: ev.data,
          binary: typeof ev.data !== 'string',
        });
      };
      channel.onclose = () => {
        this.log(`dataConsumer closed from=${entry.name || entry.peerId} label=${entry.label}`);
      };
      this.dataConsumers.set(info.dataProducerId, entry);
    };

    if (started.sdpOffer) {
      try {
        await this._applyReceiveOffer(started, { beforeAnswer: attachChannel });
      } catch (err) {
        this.removeDataConsumer(info.dataProducerId, true);
        throw err;
      }
    } else {
      if (!this.recvPc) {
        throw new Error('recvPc missing for non-SDP subscribeData');
      }
      attachChannel(this.recvPc);
    }
    this.log(`subscribed dataChannel label=${started.label} from ${info.name || info.peerId} sid=${started.streamId}`);
  }

  unsubscribeData(dataProducerId) {
    this.desiredDataProducers.delete(dataProducerId);
    return this._queueReceive(async () => {
      const entry = this.dataConsumers.get(dataProducerId);
      if (!entry) {
        return;
      }
      const res = await this.signal.request('closeDataConsumer', {
        dataConsumerId: entry.dataConsumerId,
      });
      this.removeDataConsumer(dataProducerId);
      if (res?.resetReceive) {
        this.resetReceive();
      }
    });
  }

  removeDataConsumer(dataProducerId, preserveDesired = false) {
    if (!preserveDesired) {
      this.desiredDataProducers.delete(dataProducerId);
    }
    const entry = this.dataConsumers.get(dataProducerId);
    if (!entry) {
      return;
    }
    try {
      entry.channel?.close();
    } catch {
      // ignore
    }
    this.dataConsumers.delete(dataProducerId);
  }

  async _consumeProducer(info, negotiateRetry = 0) {
    let started;
    try {
      started = await this.signal.request('subscribe', {
        producerId: info.producerId,
      });
    } catch (err) {
      if (err.message.includes('unknown producer') || err.message.includes('not found')) {
        this.desiredProducers.delete(info.producerId);
        this.log(`producer disappeared before subscribe: ${info.producerId}`);
        return;
      }
      if (err.message.includes('another subscription is being negotiated') && negotiateRetry < 20) {
        await new Promise((resolve) => setTimeout(resolve, 50));
        return this._consumeProducer(info, negotiateRetry + 1);
      }
      throw err;
    }
    const result = await this._applyReceiveOffer(started);
    const { pc, answered } = result;
    const transceiver = pc.getTransceivers().find(
      (t) => t.mid === started.mid && t.direction !== 'stopped');
    const track = transceiver?.receiver?.track;
    if (!track) {
      throw new Error(`remote ${started.kind} track missing for mid=${started.mid}`);
    }
    const consumer = {
      id: answered.consumerId,
      producerId: info.producerId,
      mid: started.mid,
      kind: started.kind,
      track,
      getStats: () => pc.getStats(track),
      close: () => {},
    };
    this._attachConsumer(info, consumer);
    this.log(`subscribed ${started.kind} from ${info.name || info.peerId} mid=${started.mid}`);
  }

  _attachConsumer(info, consumer) {
    const name = info.name ?? '';
    const peerKey = info.peerId ?? `p:${name || info.producerId}`;
    const ts = this._ensurePeerTile(peerKey, name);
    const element = document.createElement(consumer.kind === 'video' ? 'video' : 'audio');
    element.autoplay = true;
    element.muted = true;
    element.playsInline = true;
    element.srcObject = new MediaStream([consumer.track]);
    element.dataset.producerId = info.producerId;
    element.play().catch(() => {});
    const entry = {
      consumer,
      element,
      kind: consumer.kind,
      codec: consumer.kind === 'video' ? 'H264' : 'Opus',
      name,
      peerKey,
      frames: 0,
      stat: null,
      streamType: 'auto',
      layers: null,
      closed: false,
    };
    if (consumer.kind === 'video' && 'requestVideoFrameCallback' in element) {
      const onFrame = () => {
        if (entry.closed) {
          return;
        }
        entry.frames += 1;
        element.requestVideoFrameCallback(onFrame);
      };
      element.requestVideoFrameCallback(onFrame);
    }
    // 订阅请求里可能只带了部分字段（如成员列表点击订阅），合并目录避免覆盖
    // join/newProducer 带来的 layers/layerLabels。
    this._rememberProducer(info);
    this.consumers.set(info.producerId, entry);
    const cachedLayers = this.pendingLayers.get(consumer.id);
    if (cachedLayers) {
      entry.layers = cachedLayers;
      this.pendingLayers.delete(consumer.id);
    }
    if (consumer.kind === 'video') {
      // 目录信息可能晚于 tile 创建（音频先到），按最新目录刷新选档可选项。
      this._refreshQualityOptions(ts, name);
      ts.video = entry;
      ts.slot.textContent = '';
      ts.slot.appendChild(element);
      // 视频 consumer 就位即同步 tile 上的档位选择到本 consumer。
      if (ts.qualitySel) {
        entry.streamType = ts.qualitySel.value;
      }
      this.signal
        .request('setStreamType', {
          consumerId: consumer.id,
          streamType: entry.streamType,
        })
        .catch(() => {});
    } else {
      ts.audio = entry;
      element.style.display = 'none';
      ts.tile.appendChild(element);
    }
    this._renderBadge(ts);
  }

  // 记录/合并 producer 目录信息（供选档 UI 与角标档位标签使用）。
  _rememberProducer(info) {
    if (!info?.producerId) {
      return;
    }
    const prev = this.producerDirectory.get(info.producerId) ?? {};
    this.producerDirectory.set(info.producerId, { ...prev, ...info });
  }

  // 按成员实际发布的空间层数刷新选档 select 的可选项（服务端 producer 目录
  // 带 layers 字段；单流发布只有"自动"和该流一档，不显示不存在的档位）。
  // 保留当前选中值。
  _refreshQualityOptions(ts, name) {
    const sel = ts.qualitySel;
    if (!sel) {
      return;
    }
    let maxLayers = 1;
    let labels = null; // 服务端按发布实际码率给出的每档标签（layerLabels）
    for (const p of this.producerDirectory.values()) {
      if (p.kind !== 'video') {
        continue;
      }
      if ((p.name && p.name === name) || p.peerId === ts.key) {
        if ((p.layers || 1) >= maxLayers) {
          maxLayers = p.layers || 1;
          if (Array.isArray(p.layerLabels) && p.layerLabels.length > 0) {
            labels = p.layerLabels;
          }
        }
      }
    }
    maxLayers = Math.min(maxLayers, 3);
    const prev = sel.value;
    sel.textContent = '';
    const defaultLabels = ['180p', '360p', '720p'];
    const qualities = [['auto', '自动']];
    for (let i = 0; i < maxLayers; i++) {
      qualities.push([String(i), labels?.[i] || defaultLabels[i] || `L${i}`]);
    }
    for (const [value, label] of qualities) {
      const opt = document.createElement('option');
      opt.value = value;
      opt.textContent = label;
      sel.appendChild(opt);
    }
    sel.value = prev && qualities.some(([v]) => v === prev) ? prev : 'auto';
  }

  _ensurePeerTile(key, name) {
    let ts = this.peerTiles.get(key);
    if (ts) {
      return ts;
    }
    const tile = document.createElement('div');
    tile.className = 'tile';
    tile.dataset.peerId = key;
    const slot = document.createElement('div');
    slot.className = 'tile-slot';
    slot.textContent = name || 'remote';
    const badge = document.createElement('span');
    badge.className = 'badge';
    const qualitySel = document.createElement('select');
    qualitySel.className = 'quality-sel';
    qualitySel.title = '订阅档位（上限语义：带宽不足仍会被自动压低）';
    qualitySel.addEventListener('click', (ev) => ev.stopPropagation()); // 不触发聚焦
    qualitySel.addEventListener('change', () => {
      const video = ts?.video;
      if (!video) {
        return;
      }
      video.streamType = qualitySel.value;
      this.signal
        .request('setStreamType', {
          consumerId: video.consumer.id,
          streamType: qualitySel.value,
        })
        .then(({ spatialLayer }) => {
          this.log(`peer ${ts.name || ts.key} streamType=${qualitySel.value} preferred≤${spatialLayer}`);
        })
        .catch((e) => this.log(`setStreamType failed: ${e.message}`));
    });
    const muteBtn = document.createElement('button');
    muteBtn.className = 'mute-btn';
    muteBtn.textContent = '🔇';
    muteBtn.addEventListener('click', (ev) => {
      ev.stopPropagation();
      if (ts.audio) {
        ts.audio.element.muted = !ts.audio.element.muted;
        muteBtn.textContent = ts.audio.element.muted ? '🔇' : '🔊';
      }
    });
    tile.append(slot, badge, qualitySel, muteBtn);
    tile.addEventListener('click', () => {
      if (this.focused === ts) {
        if (ts.video) {
          this.signal.request('setStreamType', {
            consumerId: ts.video.consumer.id,
            priority: 1,
          }).catch(() => {});
        }
        this.container?.appendChild(tile);
        this.focused = null;
        this.focusContainer.hidden = true;
      } else {
        this.focused = ts;
        this.focusContainer.hidden = false;
        this.focusContainer.appendChild(tile);
        if (ts.video) {
          this.signal.request('setStreamType', {
            consumerId: ts.video.consumer.id,
            priority: 2,
          }).catch(() => {});
        }
      }
    });
    ts = { key, name, tile, slot, badge, qualitySel, muteBtn, video: null, audio: null };
    this._refreshQualityOptions(ts, name);
    this.peerTiles.set(key, ts);
    this.container?.appendChild(tile);
    return ts;
  }

  // 角标按成员渲染：名字 · 当前档位/分辨率（simulcast）· 视频信息（编解码/帧率/码率/丢包）。
  _renderBadge(ts) {
    const parts = [ts.name || 'remote'];
    const v = ts.video;
    // 档位标签：优先用服务端 producer 目录的 layerLabels（cpp 发布者上报），
    // 无 labels（web 发布者）回退默认三档表。
    const labels = v
      ? this.producerDirectory.get(v.consumer.producerId)?.layerLabels
      : null;
    if (v?.layers && v.layers.spatial != null) {
      // 当前档位：被动降档（如砍层后 720p→360p）用户可见。
      const def = ['180p', '360p', '720p'];
      parts.push(labels?.[v.layers.spatial] ?? def[v.layers.spatial] ?? `${v.layers.spatial}p`);
    } else if (v && v.layers === null) {
      // 单空间层 producer mediasoup 不触发 layerschange，layers 未知不等于无流：
      // 单流（labels 仅一档）直接显示该档；simulcast 从未上报层才判定无流；
      // web 发布者无 labels，用视频元素实际分辨率兜底；都拿不到则不显示档位。
      if (Array.isArray(labels) && labels.length === 1) {
        parts.push(labels[0]);
      } else if (v.element?.videoWidth) {
        parts.push(`${v.element.videoWidth}x${v.element.videoHeight}`);
      } else if (Array.isArray(labels) && labels.length > 1) {
        parts.push('无流');
      }
    }
    if (v?.stat) {
      parts.push(`${v.codec} · ${v.stat.fps} fps · ${v.stat.kbps} kbps · loss ${v.stat.lossPct}%`);
    } else if (v) {
      parts.push(v.codec);
    }
    ts.badge.textContent = parts.join(' · ');
    // 视频丢包率超 2% 视为弱网，角标变红告警。
    ts.badge.classList.toggle('badge-warn', Boolean(v?.stat && v.stat.lossPct > 2));
  }

  // 服务端转发 consumer 档位变化（cppHandler 的 layerschange → WS layersChange）。
  // spatialLayer 为 null 表示 SFU 当前未向该 consumer 转发任何层（真·无流）。
  onLayersChange({ consumerId, spatialLayer, temporalLayer } = {}) {
    const layers = spatialLayer == null
      ? null
      : { spatial: spatialLayer, temporal: temporalLayer };
    for (const entry of this.consumers.values()) {
      if (entry.consumer.id !== consumerId) {
        continue;
      }
      entry.layers = layers;
      const tileState = this.peerTiles.get(entry.peerKey);
      if (tileState) {
        this._renderBadge(tileState);
      }
      return;
    }
    // consumer 尚未挂到 UI（事件早于 subscribeAnswer）先缓存。
    this.pendingLayers.set(consumerId, layers);
  }

  syncProducerDirectory(infos) {
    for (const info of infos) {
      this._rememberProducer(info);
    }
  }

  removeFromProducerDirectory(producerId) {
    this.producerDirectory.delete(producerId);
  }

  unsubscribe(producerId) {
    this.desiredProducers.delete(producerId);
    return this._queueReceive(async () => {
      const entry = this.consumers.get(producerId);
      if (!entry) {
        return;
      }
      const epoch = this.receiveEpoch;
      const negotiation = await this.signal.request('closeConsumer', {
        consumerId: entry.consumer.id,
      });
      this.removeConsumer(producerId);
      if (!negotiation.pending && epoch === this.receiveEpoch) {
        await this._applyReceiveOffer(negotiation);
      }
    });
  }

  removeConsumer(producerId, preserveDesired = false) {
    if (!preserveDesired) {
      this.desiredProducers.delete(producerId);
    }
    const entry = this.consumers.get(producerId);
    if (!entry) {
      return;
    }
    entry.closed = true;
    entry.consumer.close();
    entry.element.srcObject = null;
    entry.element.remove();
    const ts = this.peerTiles.get(entry.peerKey);
    if (ts) {
      if (ts.video === entry) {
        ts.video = null;
      }
      if (ts.audio === entry) {
        ts.audio = null;
      }
      if (!ts.video && !ts.audio) {
        if (this.focused === ts) {
          this.focused = null;
          this.focusContainer.hidden = true;
        }
        ts.tile.remove();
        this.peerTiles.delete(entry.peerKey);
      } else if (!ts.video) {
        ts.slot.textContent = ts.name || 'remote';
      }
    }
    this._lastDown.delete(entry.consumer.id);
    this.pendingLayers.delete(entry.consumer.id);
    this.consumers.delete(producerId);
  }

  async closeProducer(kind) {
    const producer = [...this.producers.values()].find((item) => item.kind === kind);
    if (!producer) {
      return;
    }
    const result = await this.signal.request('closeProducer', {
      producerId: producer.id,
    });
    this.producers.delete(producer.id);
    const transceiver = this.sendPc?.getTransceivers().find(
      (item) => item.mid === producer.mid);
    if (transceiver) {
      transceiver.direction = 'inactive';
    }
    producer.close();
    this.localTracks = this.localTracks.filter((track) => track !== producer.track);
    if (result.resetPublish || this.producers.size === 0) {
      this._clearLocalDataProducers();
      this.sendPc?.close();
      this.sendPc = null;
      this.localTracks.forEach(stopTrack);
      this.localTracks = [];
      this.publishSource = null;
      return;
    }
    await this._negotiatePublish();
  }

  async stopPublishing() {
    for (const id of [...this.dataProducers.keys()]) {
      await this.closeDataProducer(id).catch(() => {});
    }
    for (const kind of new Set([...this.producers.values()].map((p) => p.kind))) {
      await this.closeProducer(kind);
    }
    this._clearLocalDataProducers();
    this.sendPc?.close();
    this.sendPc = null;
    this.localTracks.forEach(stopTrack);
    this.localTracks = [];
    this.publishSource = null;
  }

  async pollDownlinkStats() {
    for (const entry of this.consumers.values()) {
      try {
        const stats = await entry.consumer.getStats();
        let bytes = 0;
        let lost = 0;
        let received = 0;
        let decoded = 0;
        let fps = 0;
        for (const [, s] of stats) {
          if (s.type === 'inbound-rtp') {
            bytes += s.bytesReceived ?? 0;
            lost += s.packetsLost ?? 0;
            received += s.packetsReceived ?? 0;
            decoded += s.framesDecoded ?? 0;
            fps = Math.max(fps, s.framesPerSecond ?? 0);
          }
        }
        const now = performance.now();
        const last = this._lastDown.get(entry.consumer.id);
        if (last && now > last.now) {
          const dt = now - last.now;
          const dLost = lost - last.lost;
          const dRecv = received - last.received;
          entry.stat = {
            kbps: Math.round(((bytes - last.bytes) * 8) / dt),
            lossPct: dRecv + dLost > 0 ? Math.round((dLost * 1000) / (dRecv + dLost)) / 10 : 0,
            fps: Math.round(fps || ((decoded - last.decoded) * 1000) / dt),
          };
          const ts = this.peerTiles.get(entry.peerKey);
          if (ts) {
            this._renderBadge(ts);
          }
        }
        this._lastDown.set(entry.consumer.id, { now, bytes, lost, received, decoded });
      } catch {
        // 已关闭的 consumer 由 removeConsumer 清理。
      }
    }
  }

  snapshot() {
    const consumers = [...this.consumers.entries()].map(([producerId, e]) => ({
      producerId,
      kind: e.kind,
      frames: e.frames,
      elementAlive: Boolean(e.element.isConnected),
    }));
    return {
      producers: [...this.producers.values()].map((p) => p.kind),
      consumers,
      consumerCount: consumers.length,
      dataProducers: [...this.dataProducers.values()].map((dp) => ({
        id: dp.id, label: dp.label, streamId: dp.streamId,
        state: dp.channel?.readyState ?? 'closed',
      })),
      dataConsumers: [...this.dataConsumers.values()].map((dc) => ({
        dataProducerId: dc.dataProducerId, label: dc.label, streamId: dc.streamId,
        state: dc.channel?.readyState ?? 'closed', messages: dc.messages,
      })),
      dataConsumerCount: this.dataConsumers.size,
      receivePeerConnections: this.recvPc ? 1 : 0,
      receiveTransceivers: this.recvPc?.getTransceivers().length ?? 0,
      sendPeerConnections: this.sendPc ? 1 : 0,
      sendTransceivers: this.sendPc?.getTransceivers().length ?? 0,
    };
  }

  async close() {
    this._closed = true;
    this._clearLocalDataProducers();
    for (const dpId of [...this.dataConsumers.keys()]) {
      this.removeDataConsumer(dpId);
    }
    this.desiredDataProducers.clear();
    this.sendPc?.close();
    this.sendPc = null;
    this.recvPc?.close();
    this.recvPc = null;
    for (const entry of this.consumers.values()) {
      entry.consumer.close();
    }
    this.consumers.clear();
    this.pendingLayers.clear();
    this.pendingDemand.clear();
    this.desiredProducers.clear();
    this.localTracks.forEach(stopTrack);
    this.localTracks = [];
    this.producers.clear();
    for (const ts of this.peerTiles.values()) {
      ts.tile.remove();
    }
    this.peerTiles.clear();
    this.focused = null;
    if (this.focusContainer) {
      this.focusContainer.hidden = true;
    }
  }
}
