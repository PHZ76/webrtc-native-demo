(() => {
  // ../web/src/signaling.js
  var SignalClient = class {
    constructor(wsUrl) {
      this.wsUrl = wsUrl;
      this.ws = null;
      this.nextId = 1;
      this.pending = /* @__PURE__ */ new Map();
      this.eventHandlers = /* @__PURE__ */ new Map();
      this.connected = false;
    }
    on(event, handler) {
      if (!this.eventHandlers.has(event)) {
        this.eventHandlers.set(event, []);
      }
      this.eventHandlers.get(event).push(handler);
    }
    emit(event, data) {
      for (const h of this.eventHandlers.get(event) ?? []) {
        try {
          h(data);
        } catch (err) {
          console.error("[signal] handler error", event, err);
        }
      }
    }
    connect(timeoutMs = 1e4) {
      return new Promise((resolve, reject) => {
        let settled = false;
        const ws = new WebSocket(this.wsUrl);
        this.ws = ws;
        const timer = setTimeout(() => {
          if (settled) return;
          settled = true;
          try {
            ws.close();
          } catch {
          }
          reject(new Error(`websocket connect timeout (${timeoutMs}ms)`));
        }, timeoutMs);
        ws.onopen = () => {
          if (settled) return;
          settled = true;
          clearTimeout(timer);
          this.connected = true;
          resolve();
        };
        ws.onerror = () => {
          if (settled) return;
          settled = true;
          clearTimeout(timer);
          reject(new Error("websocket error"));
        };
        ws.onclose = () => {
          const wasConnected = this.connected;
          this.connected = false;
          if (!settled) {
            settled = true;
            clearTimeout(timer);
            reject(new Error("websocket closed before open"));
          }
          for (const { reject: rej, timer: reqTimer } of this.pending.values()) {
            clearTimeout(reqTimer);
            rej(new Error("websocket closed"));
          }
          this.pending.clear();
          if (wasConnected) {
            this.emit("close");
          }
        };
        ws.onmessage = (ev) => {
          let msg;
          try {
            msg = JSON.parse(ev.data);
          } catch {
            return;
          }
          if (msg.event) {
            this.emit(msg.event, msg.data);
            return;
          }
          const entry = this.pending.get(msg.id);
          if (!entry) {
            return;
          }
          this.pending.delete(msg.id);
          clearTimeout(entry.timer);
          if (msg.ok) {
            entry.resolve(msg.data);
          } else {
            entry.reject(new Error(msg.error || "request failed"));
          }
        };
      });
    }
    request(method, data = {}, timeoutMs = 15e3) {
      return new Promise((resolve, reject) => {
        if (!this.connected) {
          reject(new Error("not connected"));
          return;
        }
        const id = this.nextId++;
        const timer = setTimeout(() => {
          if (!this.pending.has(id)) {
            return;
          }
          this.pending.delete(id);
          reject(new Error(`signal request timeout: ${method} (${timeoutMs}ms)`));
        }, timeoutMs);
        this.pending.set(id, { resolve, reject, timer });
        try {
          this.ws.send(JSON.stringify({ id, method, data }));
        } catch (err) {
          this.pending.delete(id);
          clearTimeout(timer);
          reject(err);
        }
      });
    }
    close() {
      try {
        this.ws?.close();
      } catch {
      }
    }
  };

  // ../web/src/mediasession.js
  function createFakeVideoTrack(label, fps = 30) {
    const canvas = document.createElement("canvas");
    canvas.width = 320;
    canvas.height = 180;
    const ctx = canvas.getContext("2d");
    let frame = 0;
    const timer = setInterval(() => {
      frame += 1;
      ctx.fillStyle = "#0b1020";
      ctx.fillRect(0, 0, canvas.width, canvas.height);
      ctx.fillStyle = "#39d0c0";
      ctx.font = "16px monospace";
      ctx.fillText(label, 12, 28);
      ctx.fillText(`frame ${frame}`, 12, 52);
      ctx.fillText((/* @__PURE__ */ new Date()).toISOString().slice(11, 19), 12, 76);
      ctx.fillStyle = "#e0563b";
      ctx.fillRect(20 + frame % 240, 110, 36, 36);
    }, Math.round(1e3 / fps));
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
    track._audioCtx?.close().catch(() => {
    });
    track.stop();
  }
  function getUserMediaWithTimeout(constraints, timeoutMs = 15e3) {
    let timedOut = false;
    let timer = null;
    const mediaPromise = navigator.mediaDevices.getUserMedia(constraints).then((stream) => {
      if (timedOut) {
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
        reject(new Error(`\u83B7\u53D6\u6444\u50CF\u5934/\u9EA6\u514B\u98CE\u8D85\u65F6\uFF08${Math.round(timeoutMs / 1e3)}s\uFF09\uFF0C\u8BF7\u68C0\u67E5\u8BBE\u5907\u662F\u5426\u88AB\u5360\u7528\u6216\u6D4F\u89C8\u5668\u6743\u9650\u5F39\u7A97`));
      }, timeoutMs);
    });
    return Promise.race([mediaPromise, timeoutPromise]).finally(() => {
      clearTimeout(timer);
    });
  }
  async function waitIceGathering(pc) {
    if (pc.iceGatheringState === "complete") {
      return;
    }
    await new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        pc.removeEventListener("icegatheringstatechange", onChange);
        reject(new Error("ICE candidate gathering timed out"));
      }, 1e4);
      const onChange = () => {
        if (pc.iceGatheringState === "complete") {
          clearTimeout(timer);
          pc.removeEventListener("icegatheringstatechange", onChange);
          resolve();
        }
      };
      pc.addEventListener("icegatheringstatechange", onChange);
    });
  }
  function preferSupportedCodecs(transceiver, kind) {
    const capabilities = RTCRtpSender.getCapabilities(kind);
    const codecs = capabilities?.codecs ?? [];
    const preferred = kind === "video" ? codecs.filter((c) => c.mimeType.toLowerCase() === "video/h264" || c.mimeType.toLowerCase() === "video/rtx") : codecs.filter((c) => c.mimeType.toLowerCase() === "audio/opus");
    if (!preferred.some((c) => c.mimeType.toLowerCase() === `video/h264`) && kind === "video") {
      throw new Error("browser does not support H264");
    }
    if (!preferred.some((c) => c.mimeType.toLowerCase() === "audio/opus") && kind === "audio") {
      throw new Error("browser does not support Opus");
    }
    transceiver.setCodecPreferences(preferred);
  }
  var MediaSession = class {
    constructor({ signal, logger = () => {
    }, mediaContainer = null, focusContainer = null }) {
      this.signal = signal;
      this.log = logger;
      this.container = mediaContainer;
      this.focusContainer = focusContainer;
      this.producers = /* @__PURE__ */ new Map();
      this.consumers = /* @__PURE__ */ new Map();
      this.dataProducers = /* @__PURE__ */ new Map();
      this.dataConsumers = /* @__PURE__ */ new Map();
      this.desiredDataProducers = /* @__PURE__ */ new Map();
      this.hasPublishDataSdp = false;
      this.onDataMessage = null;
      this.peerTiles = /* @__PURE__ */ new Map();
      this.producerDirectory = /* @__PURE__ */ new Map();
      this.desiredProducers = /* @__PURE__ */ new Map();
      this.pendingLayers = /* @__PURE__ */ new Map();
      this.pendingDemand = /* @__PURE__ */ new Map();
      this.recoveringReceive = false;
      this.localTracks = [];
      this.sendPc = null;
      this.recvPc = null;
      this.receiveQueue = Promise.resolve();
      this.receiveEpoch = 0;
      this.publishSource = null;
      this.fakeFps = 30;
      this.focused = null;
      this._lastDown = /* @__PURE__ */ new Map();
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
        if (producer?.sender && this.sendPc && this.sendPc.signalingState !== "closed") {
          try {
            await producer.sender.replaceTrack(null);
          } catch {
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
      if (source === "camera") {
        if (!navigator.mediaDevices?.getUserMedia) {
          throw new Error("mediaDevices unavailable");
        }
        if (!opts.append && (this.publishSource === "camera" || this.publishSource === "screen")) {
          await this._releaseLocalHardwareTracks(["video", "audio"]);
        }
        const stream = await getUserMediaWithTimeout({
          video: { width: { ideal: 1280 }, height: { ideal: 720 } },
          audio: true
        }, 15e3);
        return stream.getTracks();
      }
      if (source === "screen") {
        if (!navigator.mediaDevices?.getDisplayMedia) {
          throw new Error("mediaDevices unavailable");
        }
        const stream = await navigator.mediaDevices.getDisplayMedia({ video: true });
        const tracks2 = stream.getVideoTracks();
        const reusableMic = !opts.append && (this.publishSource === "camera" || this.publishSource === "screen") ? this.localTracks.find((t) => t.kind === "audio" && t.readyState === "live") : null;
        if (reusableMic) {
          tracks2.push(reusableMic);
        } else {
          try {
            const mic = await getUserMediaWithTimeout({ audio: true }, 8e3);
            tracks2.push(...mic.getAudioTracks());
          } catch {
            this.log("mic unavailable for screen share, video only");
          }
        }
        return tracks2;
      }
      const tracks = [createFakeVideoTrack(`pub:${this.peerName}`, fakeFps)];
      const audio = createFakeAudioTrack();
      if (audio) {
        tracks.push(audio);
      }
      return tracks;
    }
    async publish(name, source = "fake", opts = {}) {
      this.peerName = name;
      const nextFakeFps = opts.fakeFps ?? this.fakeFps ?? 30;
      const prevSource = this.publishSource;
      const tracks = await this._acquireTracks(source, { ...opts, fakeFps: nextFakeFps });
      const newlyCreatedTracks = tracks.filter((t) => !this.localTracks.includes(t));
      if (this._closed) {
        newlyCreatedTracks.forEach(stopTrack);
        throw new Error("session closed");
      }
      const created = !this.sendPc;
      const pc = this.sendPc ?? new RTCPeerConnection();
      this.sendPc = pc;
      if (created) {
        pc.onconnectionstatechange = () => {
          if (pc.connectionState === "failed" && this.sendPc === pc && !this._closed) {
            this.recoverPublish().catch((err) => this.log(`publish recovery failed: ${err.message}`));
          }
        };
      }
      let needNegotiate = created || Boolean(opts.append);
      try {
        for (const track of tracks) {
          if (!opts.append && this.localTracks.includes(track)) {
            continue;
          }
          const previous = opts.append ? null : this.localTracks.find((item) => item.kind === track.kind);
          const prevProducer = opts.append ? null : [...this.producers.values()].find(
            (item) => previous && item.track === previous || !previous && item.kind === track.kind
          );
          const transceiver = prevProducer ? pc.getTransceivers().find(
            (item) => previous && item.sender.track === previous || item.mid === prevProducer.mid
          ) : previous ? pc.getTransceivers().find((item) => item.sender.track === previous) : null;
          if (transceiver && prevProducer) {
            transceiver.direction = "sendonly";
            prevProducer.track = track;
            prevProducer.close = () => stopTrack(track);
            if (previous) {
              this.localTracks[this.localTracks.indexOf(previous)] = track;
            } else {
              this.localTracks.push(track);
            }
            await this._enqueueDemand(prevProducer);
            if (previous) {
              stopTrack(previous);
            }
          } else {
            const added = pc.addTransceiver(track, {
              direction: "sendonly",
              streams: [new MediaStream([track])]
            });
            preferSupportedCodecs(added, track.kind);
            this.localTracks.push(track);
            needNegotiate = true;
          }
        }
        if (needNegotiate) {
          await this._negotiatePublish();
        }
        let closedStale = false;
        if (!opts.append) {
          const nextKinds = new Set(tracks.map((t) => t.kind));
          const staleKinds = [...new Set([...this.producers.values()].map((p) => p.kind))].filter((kind) => !nextKinds.has(kind));
          for (const kind of staleKinds) {
            await this.closeProducer(kind);
            closedStale = true;
          }
        }
        if (!needNegotiate && !closedStale) {
          this.log(`switched tracks in-place (${[...this.producers.values()].map((p) => `${p.kind}@${p.mid}`).join(",")})`);
        }
        if (source === "screen" || source === "camera") {
          for (const track of newlyCreatedTracks) {
            if (track.kind === "video") {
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
        [...this.producers.values()].map((item) => [item.mid, item])
      );
      await pc.setLocalDescription(await pc.createOffer());
      await waitIceGathering(pc);
      const result = await this.signal.request("publish", {
        sdpOffer: pc.localDescription.sdp
      });
      await pc.setRemoteDescription({ type: "answer", sdp: result.sdpAnswer });
      this.producers.clear();
      for (const info of result.producers) {
        const transceiver = pc.getTransceivers().find((item) => item.mid === info.mid);
        const prev = prevByMid.get(info.mid);
        const track = transceiver?.sender.track ?? prev?.track;
        if (!transceiver || !track) {
          throw new Error(`local track missing for mid=${info.mid}`);
        }
        const demanded = this.pendingDemand.has(info.id) ? this.pendingDemand.get(info.id) : prev && prev.id === info.id ? prev.demanded : false;
        this.pendingDemand.delete(info.id);
        const entry = {
          id: info.id,
          mid: info.mid,
          kind: info.kind,
          track,
          sender: transceiver.sender,
          demanded,
          close: () => stopTrack(track)
        };
        this.producers.set(info.id, entry);
        await this._enqueueDemand(entry);
      }
      this.log(`published ${[...this.producers.values()].map((p) => `${p.kind}@${p.mid}`).join(",")}`);
    }
    _enqueueDemand(entry) {
      const run = () => this._applyProducerDemand(entry);
      const next = this._demandQueue.then(run, run);
      this._demandQueue = next.catch(() => {
      });
      return next;
    }
    async _applyProducerDemand(entry) {
      if (!entry?.sender || !this.sendPc || this.sendPc.signalingState === "closed") {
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
      if (!info || typeof info.producerId !== "string") {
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
      const source = this.publishSource ?? "fake";
      const fakeFps = this.fakeFps ?? 30;
      await this.signal.request("resetPublish");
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
        }
      }
      this.dataProducers.clear();
      this.hasPublishDataSdp = false;
    }
    // 发布 DataChannel（DC_FORWARD §6.3）：必须先有音视频发布 PC；
    // 首条 DC 会触发一次重协商把 m=application 加入 SDP，后续 DC 无需重协商。
    async publishData(label, opts = {}) {
      if (!this.sendPc || this.producers.size === 0) {
        throw new Error("publishData requires active av publish first");
      }
      const ordered = opts.ordered !== void 0 ? Boolean(opts.ordered) : true;
      const protocol = opts.protocol ?? "";
      const req = { label, protocol, ordered };
      if (!ordered && opts.maxRetransmits != null) {
        req.maxRetransmits = Number(opts.maxRetransmits);
      }
      if (!ordered && opts.maxPacketLifeTime != null) {
        req.maxPacketLifeTime = Number(opts.maxPacketLifeTime);
      }
      const res = await this.signal.request("publishData", req);
      const needSdp = !this.hasPublishDataSdp;
      const dcInit = {
        negotiated: true,
        id: res.streamId,
        ordered,
        ...protocol ? { protocol } : {}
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
        channel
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
          try {
            channel.close();
          } catch {
          }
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
      if (!entry || !entry.channel || entry.channel.readyState !== "open") {
        throw new Error(`dataChannel not open: ${labelOrId}`);
      }
      entry.channel.send(payload);
    }
    async closeDataProducer(dataProducerId) {
      const entry = this.dataProducers.get(dataProducerId);
      if (!entry) {
        return;
      }
      await this.signal.request("closeDataProducer", { dataProducerId });
      try {
        entry.channel?.close();
      } catch {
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
      this.receiveQueue = recovered.catch(() => {
      });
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
          this.log("discard stale renegotiation offer");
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
        await this.signal.request("resetReceive");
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
          if (pc.connectionState === "failed" && this.recvPc === pc) {
            this._queueReceive(() => this._recoverReceive()).catch(() => {
            });
          }
        };
      }
      try {
        await pc.setRemoteDescription({ type: "offer", sdp: started.sdpOffer });
        if (beforeAnswer) {
          beforeAnswer(pc);
        }
        await pc.setLocalDescription(await pc.createAnswer());
        await waitIceGathering(pc);
        const answered = await this.signal.request("subscribeAnswer", {
          sessionId: started.sessionId,
          sdpAnswer: pc.localDescription.sdp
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
        started = await this.signal.request("subscribeData", {
          dataProducerId: info.dataProducerId
        });
      } catch (err) {
        if (err.message.includes("unknown dataProducer") || err.message.includes("not found")) {
          this.desiredDataProducers.delete(info.dataProducerId);
          this.log(`dataProducer disappeared before subscribeData: ${info.dataProducerId}`);
          return;
        }
        if (err.message.includes("another subscription is being negotiated") && negotiateRetry < 20) {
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
          ...started.protocol ? { protocol: started.protocol } : {}
        });
        const entry = {
          dataConsumerId: started.dataConsumerId,
          dataProducerId: info.dataProducerId,
          peerId: info.peerId,
          name: info.name ?? "",
          label: started.label,
          protocol: started.protocol ?? "",
          streamId: started.streamId,
          ordered: started.ordered ?? true,
          channel,
          messages: 0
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
            binary: typeof ev.data !== "string"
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
          throw new Error("recvPc missing for non-SDP subscribeData");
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
        const res = await this.signal.request("closeDataConsumer", {
          dataConsumerId: entry.dataConsumerId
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
      }
      this.dataConsumers.delete(dataProducerId);
    }
    async _consumeProducer(info, negotiateRetry = 0) {
      let started;
      try {
        started = await this.signal.request("subscribe", {
          producerId: info.producerId
        });
      } catch (err) {
        if (err.message.includes("unknown producer") || err.message.includes("not found")) {
          this.desiredProducers.delete(info.producerId);
          this.log(`producer disappeared before subscribe: ${info.producerId}`);
          return;
        }
        if (err.message.includes("another subscription is being negotiated") && negotiateRetry < 20) {
          await new Promise((resolve) => setTimeout(resolve, 50));
          return this._consumeProducer(info, negotiateRetry + 1);
        }
        throw err;
      }
      const result = await this._applyReceiveOffer(started);
      const { pc, answered } = result;
      const transceiver = pc.getTransceivers().find(
        (t) => t.mid === started.mid && t.direction !== "stopped"
      );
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
        close: () => {
        }
      };
      this._attachConsumer(info, consumer);
      this.log(`subscribed ${started.kind} from ${info.name || info.peerId} mid=${started.mid}`);
    }
    _attachConsumer(info, consumer) {
      const name = info.name ?? "";
      const peerKey = info.peerId ?? `p:${name || info.producerId}`;
      const ts = this._ensurePeerTile(peerKey, name);
      const element = document.createElement(consumer.kind === "video" ? "video" : "audio");
      element.autoplay = true;
      element.muted = true;
      element.playsInline = true;
      element.srcObject = new MediaStream([consumer.track]);
      element.dataset.producerId = info.producerId;
      element.play().catch(() => {
      });
      const entry = {
        consumer,
        element,
        kind: consumer.kind,
        codec: consumer.kind === "video" ? "H264" : "Opus",
        name,
        peerKey,
        frames: 0,
        stat: null,
        streamType: "auto",
        layers: null,
        closed: false
      };
      if (consumer.kind === "video" && "requestVideoFrameCallback" in element) {
        const onFrame = () => {
          if (entry.closed) {
            return;
          }
          entry.frames += 1;
          element.requestVideoFrameCallback(onFrame);
        };
        element.requestVideoFrameCallback(onFrame);
      }
      this._rememberProducer(info);
      this.consumers.set(info.producerId, entry);
      const cachedLayers = this.pendingLayers.get(consumer.id);
      if (cachedLayers) {
        entry.layers = cachedLayers;
        this.pendingLayers.delete(consumer.id);
      }
      if (consumer.kind === "video") {
        this._refreshQualityOptions(ts, name);
        ts.video = entry;
        ts.slot.textContent = "";
        ts.slot.appendChild(element);
        if (ts.qualitySel) {
          entry.streamType = ts.qualitySel.value;
        }
        this.signal.request("setStreamType", {
          consumerId: consumer.id,
          streamType: entry.streamType
        }).catch(() => {
        });
      } else {
        ts.audio = entry;
        element.style.display = "none";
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
      let labels = null;
      for (const p of this.producerDirectory.values()) {
        if (p.kind !== "video") {
          continue;
        }
        if (p.name && p.name === name || p.peerId === ts.key) {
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
      sel.textContent = "";
      const defaultLabels = ["180p", "360p", "720p"];
      const qualities = [["auto", "\u81EA\u52A8"]];
      for (let i = 0; i < maxLayers; i++) {
        qualities.push([String(i), labels?.[i] || defaultLabels[i] || `L${i}`]);
      }
      for (const [value, label] of qualities) {
        const opt = document.createElement("option");
        opt.value = value;
        opt.textContent = label;
        sel.appendChild(opt);
      }
      sel.value = prev && qualities.some(([v]) => v === prev) ? prev : "auto";
    }
    _ensurePeerTile(key, name) {
      let ts = this.peerTiles.get(key);
      if (ts) {
        return ts;
      }
      const tile = document.createElement("div");
      tile.className = "tile";
      tile.dataset.peerId = key;
      const slot = document.createElement("div");
      slot.className = "tile-slot";
      slot.textContent = name || "remote";
      const badge = document.createElement("span");
      badge.className = "badge";
      const qualitySel = document.createElement("select");
      qualitySel.className = "quality-sel";
      qualitySel.title = "\u8BA2\u9605\u6863\u4F4D\uFF08\u4E0A\u9650\u8BED\u4E49\uFF1A\u5E26\u5BBD\u4E0D\u8DB3\u4ECD\u4F1A\u88AB\u81EA\u52A8\u538B\u4F4E\uFF09";
      qualitySel.addEventListener("click", (ev) => ev.stopPropagation());
      qualitySel.addEventListener("change", () => {
        const video = ts?.video;
        if (!video) {
          return;
        }
        video.streamType = qualitySel.value;
        this.signal.request("setStreamType", {
          consumerId: video.consumer.id,
          streamType: qualitySel.value
        }).then(({ spatialLayer }) => {
          this.log(`peer ${ts.name || ts.key} streamType=${qualitySel.value} preferred\u2264${spatialLayer}`);
        }).catch((e) => this.log(`setStreamType failed: ${e.message}`));
      });
      const muteBtn = document.createElement("button");
      muteBtn.className = "mute-btn";
      muteBtn.textContent = "\u{1F507}";
      muteBtn.addEventListener("click", (ev) => {
        ev.stopPropagation();
        if (ts.audio) {
          ts.audio.element.muted = !ts.audio.element.muted;
          muteBtn.textContent = ts.audio.element.muted ? "\u{1F507}" : "\u{1F50A}";
        }
      });
      tile.append(slot, badge, qualitySel, muteBtn);
      tile.addEventListener("click", () => {
        if (this.focused === ts) {
          if (ts.video) {
            this.signal.request("setStreamType", {
              consumerId: ts.video.consumer.id,
              priority: 1
            }).catch(() => {
            });
          }
          this.container?.appendChild(tile);
          this.focused = null;
          this.focusContainer.hidden = true;
        } else {
          this.focused = ts;
          this.focusContainer.hidden = false;
          this.focusContainer.appendChild(tile);
          if (ts.video) {
            this.signal.request("setStreamType", {
              consumerId: ts.video.consumer.id,
              priority: 2
            }).catch(() => {
            });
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
      const parts = [ts.name || "remote"];
      const v = ts.video;
      const labels = v ? this.producerDirectory.get(v.consumer.producerId)?.layerLabels : null;
      if (v?.layers && v.layers.spatial != null) {
        const def = ["180p", "360p", "720p"];
        parts.push(labels?.[v.layers.spatial] ?? def[v.layers.spatial] ?? `${v.layers.spatial}p`);
      } else if (v && v.layers === null) {
        if (Array.isArray(labels) && labels.length === 1) {
          parts.push(labels[0]);
        } else if (v.element?.videoWidth) {
          parts.push(`${v.element.videoWidth}x${v.element.videoHeight}`);
        } else if (Array.isArray(labels) && labels.length > 1) {
          parts.push("\u65E0\u6D41");
        }
      }
      if (v?.stat) {
        parts.push(`${v.codec} \xB7 ${v.stat.fps} fps \xB7 ${v.stat.kbps} kbps \xB7 loss ${v.stat.lossPct}%`);
      } else if (v) {
        parts.push(v.codec);
      }
      ts.badge.textContent = parts.join(" \xB7 ");
      ts.badge.classList.toggle("badge-warn", Boolean(v?.stat && v.stat.lossPct > 2));
    }
    // 服务端转发 consumer 档位变化（cppHandler 的 layerschange → WS layersChange）。
    // spatialLayer 为 null 表示 SFU 当前未向该 consumer 转发任何层（真·无流）。
    onLayersChange({ consumerId, spatialLayer, temporalLayer } = {}) {
      const layers = spatialLayer == null ? null : { spatial: spatialLayer, temporal: temporalLayer };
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
        const negotiation = await this.signal.request("closeConsumer", {
          consumerId: entry.consumer.id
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
          ts.slot.textContent = ts.name || "remote";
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
      const result = await this.signal.request("closeProducer", {
        producerId: producer.id
      });
      this.producers.delete(producer.id);
      const transceiver = this.sendPc?.getTransceivers().find(
        (item) => item.mid === producer.mid
      );
      if (transceiver) {
        transceiver.direction = "inactive";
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
        await this.closeDataProducer(id).catch(() => {
        });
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
            if (s.type === "inbound-rtp") {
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
              kbps: Math.round((bytes - last.bytes) * 8 / dt),
              lossPct: dRecv + dLost > 0 ? Math.round(dLost * 1e3 / (dRecv + dLost)) / 10 : 0,
              fps: Math.round(fps || (decoded - last.decoded) * 1e3 / dt)
            };
            const ts = this.peerTiles.get(entry.peerKey);
            if (ts) {
              this._renderBadge(ts);
            }
          }
          this._lastDown.set(entry.consumer.id, { now, bytes, lost, received, decoded });
        } catch {
        }
      }
    }
    snapshot() {
      const consumers = [...this.consumers.entries()].map(([producerId, e]) => ({
        producerId,
        kind: e.kind,
        frames: e.frames,
        elementAlive: Boolean(e.element.isConnected)
      }));
      return {
        producers: [...this.producers.values()].map((p) => p.kind),
        consumers,
        consumerCount: consumers.length,
        dataProducers: [...this.dataProducers.values()].map((dp) => ({
          id: dp.id,
          label: dp.label,
          streamId: dp.streamId,
          state: dp.channel?.readyState ?? "closed"
        })),
        dataConsumers: [...this.dataConsumers.values()].map((dc) => ({
          dataProducerId: dc.dataProducerId,
          label: dc.label,
          streamId: dc.streamId,
          state: dc.channel?.readyState ?? "closed",
          messages: dc.messages
        })),
        dataConsumerCount: this.dataConsumers.size,
        receivePeerConnections: this.recvPc ? 1 : 0,
        receiveTransceivers: this.recvPc?.getTransceivers().length ?? 0,
        sendPeerConnections: this.sendPc ? 1 : 0,
        sendTransceivers: this.sendPc?.getTransceivers().length ?? 0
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
  };

  // ../web/src/loginForm.js
  var LS_KEY = "rtc.login";
  var $ = (sel) => document.querySelector(sel);
  function defaultServerUrl() {
    return `${location.protocol === "https:" ? "wss" : "ws"}://${location.host}/ws`;
  }
  function randomName(prefix = "web") {
    return `${prefix}-${Math.random().toString(36).slice(2, 7)}`;
  }
  function loadSaved() {
    try {
      return JSON.parse(localStorage.getItem(LS_KEY)) ?? null;
    } catch {
      return null;
    }
  }
  function saveSaved(cfg) {
    try {
      localStorage.setItem(LS_KEY, JSON.stringify({
        server: cfg.server,
        roomId: cfg.roomId,
        name: cfg.name,
        token: cfg.token
      }));
    } catch {
    }
  }
  function clearSaved() {
    try {
      localStorage.removeItem(LS_KEY);
    } catch {
    }
  }
  function urlOverrides() {
    const q = new URLSearchParams(location.search);
    const pick = (k) => q.get(k) ?? void 0;
    return {
      forceLogin: q.get("login") === "1",
      hasIdentity: ["room", "name", "token", "server"].some((k) => q.get(k) != null),
      cfg: {
        server: pick("server"),
        roomId: pick("room"),
        name: pick("name"),
        token: pick("token")
      }
    };
  }
  function resolveConfig(form = {}) {
    const url = urlOverrides();
    const saved = loadSaved() ?? {};
    const pick = (key, dflt) => url.cfg[key] ?? form[key] ?? saved[key] ?? dflt;
    return {
      server: pick("server", defaultServerUrl()),
      roomId: pick("roomId", "test"),
      name: pick("name", randomName()),
      token: pick("token", "xrtc")
    };
  }
  function shouldAutoJoin() {
    const url = urlOverrides();
    return url.hasIdentity && !url.forceLogin;
  }
  function hideLoginPanel() {
    $("#login").hidden = true;
  }
  function showLoginPanel() {
    $("#login").hidden = false;
  }
  function setupLoginPanel(onJoin) {
    const defaults = resolveConfig({});
    $("#lg-server").value = defaults.server;
    $("#lg-room").value = defaults.roomId;
    $("#lg-name").value = defaults.name;
    $("#lg-token").value = defaults.token;
    $("#lg-remember").checked = loadSaved() != null;
    $("#lg-form").addEventListener("submit", (ev) => {
      ev.preventDefault();
      const cfg = {
        server: $("#lg-server").value.trim() || defaultServerUrl(),
        roomId: $("#lg-room").value.trim() || "test",
        name: $("#lg-name").value.trim() || randomName(),
        token: $("#lg-token").value.trim()
      };
      if ($("#lg-remember").checked) {
        saveSaved(cfg);
      } else {
        clearSaved();
      }
      hideLoginPanel();
      onJoin(cfg);
    });
  }

  // ../web/src/main.js
  var $2 = (sel) => document.querySelector(sel);
  function params() {
    const q = new URLSearchParams(location.search);
    return {
      autoPublish: q.get("publish") !== "0",
      autoSubscribe: q.get("subscribe") !== "0",
      // fake 测试源帧率（1-60，默认 30），如 ?fps=60。
      fakeFps: Math.min(60, Math.max(1, parseInt(q.get("fps"), 10) || 30))
    };
  }
  function setAppVisible(visible) {
    for (const el of document.querySelectorAll(".app-section")) {
      el.hidden = !visible;
    }
  }
  var App = class {
    constructor() {
      this.cfg = params();
      this.signal = null;
      this.session = null;
      this.statsTimer = null;
      this._statsBusy = false;
      this.publishing = false;
      this._openingDc = false;
      this.peerId = null;
      this.localTile = null;
      this.localVideo = null;
      this.localBadge = null;
      this._membersSig = "";
      this._leaving = false;
      this._dcOpen = false;
      this._dcUnread = 0;
      document.addEventListener("keydown", (ev) => {
        if (ev.key === "Escape" && this._dcOpen) {
          this.setDcDrawerOpen(false);
        }
      });
      document.addEventListener("visibilitychange", () => {
        if (!this.session) {
          return;
        }
        if (document.hidden && this.session.producers.size > 0) {
          this.setStatus("joined\uFF08\u540E\u53F0\u8FD0\u884C\uFF1A\u6D4F\u89C8\u5668\u9650\u5236\u5E27\u7387\uFF0C\u5BF9\u7AEF\u753B\u9762\u4F1A\u53D8\u5361\uFF09");
        } else if (!document.hidden) {
          this.setStatus("joined");
        }
      });
    }
    log(line) {
      const box = $2("#log");
      const time = (/* @__PURE__ */ new Date()).toISOString().slice(11, 19);
      box.textContent += `${time} ${line}
`;
      box.scrollTop = box.scrollHeight;
    }
    logData(line) {
      const box = $2("#dc-log");
      if (!box) return;
      const time = (/* @__PURE__ */ new Date()).toISOString().slice(11, 19);
      box.textContent += `${time} ${line}
`;
      box.scrollTop = box.scrollHeight;
    }
    setDcDrawerOpen(open) {
      this._dcOpen = !!open;
      const drawer = $2("#dc-drawer");
      const toggle = $2("#btn-dc-toggle");
      if (drawer) drawer.hidden = !this._dcOpen;
      if (toggle) {
        toggle.classList.toggle("dc-open", this._dcOpen);
        toggle.setAttribute("aria-expanded", String(this._dcOpen));
      }
      if (this._dcOpen) {
        this._dcUnread = 0;
        this._syncDcBadge();
        const msgInput = $2("#dc-msg");
        const labelInput = $2("#dc-label");
        if (msgInput && !msgInput.disabled) {
          msgInput.focus();
        } else if (labelInput) {
          labelInput.focus();
        }
      }
    }
    _syncDcBadge() {
      const badge = $2("#dc-badge");
      if (!badge) return;
      if (this._dcUnread <= 0) {
        badge.hidden = true;
        badge.textContent = "0";
      } else {
        badge.hidden = false;
        badge.textContent = this._dcUnread > 99 ? "99+" : String(this._dcUnread);
      }
    }
    _syncDcUi() {
      const active = this.session ? [...this.session.dataProducers.values()][0] ?? null : null;
      const stateEl = $2("#dc-state");
      const openBtn = $2("#btn-dc-open");
      const msgInput = $2("#dc-msg");
      const sendBtn = $2("#btn-dc-send");
      if (stateEl) {
        stateEl.textContent = active ? `\u5DF2\u5F00\u901A: ${active.label}` : "\u672A\u5F00\u901A";
        stateEl.classList.toggle("dc-state-on", Boolean(active));
      }
      if (openBtn && !this._openingDc) {
        openBtn.textContent = active ? "\u5207\u6362\u901A\u9053" : "\u5F00\u901A\u901A\u9053";
      }
      if (msgInput) {
        msgInput.disabled = !active;
        msgInput.placeholder = active ? "\u8F93\u5165\u6D88\u606F\u56DE\u8F66\u53D1\u9001..." : "\u8BF7\u5148\u5F00\u901A\u901A\u9053...";
      }
      if (sendBtn) {
        sendBtn.disabled = !active;
      }
    }
    setStatus(text) {
      $2("#status").textContent = text;
    }
    // 发布指定来源；已发布时原地换轨。fake 无需权限，camera/screen 需用户手势点击。
    async publishAs(source) {
      if (this.publishing || !this.session || !this.signal?.connected) {
        return;
      }
      this.publishing = true;
      this._syncPublishButtons();
      if (this.session.producers.size > 0) {
        this.log(`switching source -> ${source}...`);
      }
      try {
        const kinds = await this.session.publish(this.cfg.name, source, {
          fakeFps: this.cfg.fakeFps
        });
        const fpsNote = source === "fake" ? ` fps=${this.cfg.fakeFps}` : "";
        this.log(`published source=${source}${fpsNote} kinds=${kinds.join(",")}`);
        this._showLocalTile(source);
      } catch (err) {
        this.log(`publish(${source}) failed: ${this._friendlyMediaError(err)}`);
        if (source === "camera" || source === "screen") {
          this._logDevices();
        }
        if (!this.session?.localStream()) {
          this._hideLocalTile();
        }
      } finally {
        this.publishing = false;
        this._syncPublishButtons();
        this._syncDcUi();
        this.refreshMembers();
      }
    }
    async stopPublishing() {
      if (this.publishing || !this.session) {
        return;
      }
      this.publishing = true;
      this._syncPublishButtons();
      try {
        await this.session.stopPublishing();
        this._hideLocalTile();
        this.log("stopped publishing");
      } catch (err) {
        this.log(`stopPublishing failed: ${err?.message ?? String(err)}`);
      } finally {
        this.publishing = false;
        this._syncPublishButtons();
        this._syncDcUi();
        this.refreshMembers();
      }
    }
    // 本地画面并入远端网格的第一个 tile（带「我」标记）。
    _showLocalTile(source) {
      const stream = this.session?.localStream();
      if (!this.localTile) {
        const tile = document.createElement("div");
        tile.className = "tile tile-local";
        const v = document.createElement("video");
        v.autoplay = true;
        v.muted = true;
        v.playsInline = true;
        const badge = document.createElement("span");
        badge.className = "badge";
        tile.appendChild(v);
        tile.appendChild(badge);
        this.localTile = tile;
        this.localVideo = v;
        this.localBadge = badge;
        $2("#grid").prepend(tile);
      }
      if (stream && stream.getVideoTracks().length > 0) {
        this.localBadge.textContent = `${this.cfg.name}\uFF08\u6211\uFF09\xB7 ${source}`;
        this.localVideo.srcObject = stream;
        this.localTile.style.display = "";
        this.localVideo.play().catch(() => {
        });
      } else {
        this.localVideo.srcObject = null;
        this.localTile.style.display = "none";
      }
    }
    _hideLocalTile() {
      if (!this.localTile) {
        return;
      }
      this.localVideo.srcObject = null;
      this.localTile.style.display = "none";
    }
    // 把 getUserMedia/getDisplayMedia 的错误名翻译成中文提示。
    _friendlyMediaError(err) {
      if (!navigator.mediaDevices) {
        return "\u5F53\u524D\u9875\u9762\u975E HTTPS/localhost\uFF0C\u6D4F\u89C8\u5668\u7981\u7528\u4E86\u6444\u50CF\u5934/\u5C4F\u5E55\u91C7\u96C6\uFF08\u8BA2\u9605\u89C2\u770B\u4E0D\u53D7\u5F71\u54CD\uFF1B\u91C7\u96C6\u53D1\u5E03\u8BF7\u7528 localhost \u6216 HTTPS \u6253\u5F00\uFF09";
      }
      switch (err?.name) {
        case "NotFoundError":
          return "\u672A\u68C0\u6D4B\u5230\u6444\u50CF\u5934/\u9EA6\u514B\u98CE\u8BBE\u5907\uFF08\u672C\u673A\u65E0\u8BBE\u5907\uFF0C\u6216\u8BBE\u5907\u88AB\u7981\u7528\uFF09";
        case "NotAllowedError":
        case "SecurityError":
          return "\u6444\u50CF\u5934/\u9EA6\u514B\u98CE\u6743\u9650\u88AB\u62D2\u7EDD\uFF0C\u8BF7\u5728\u6D4F\u89C8\u5668\u7AD9\u70B9\u8BBE\u7F6E\u4E2D\u5141\u8BB8";
        case "NotReadableError":
          return "\u6444\u50CF\u5934/\u9EA6\u514B\u98CE\u88AB\u5176\u4ED6\u5E94\u7528\u5360\u7528\uFF0C\u8BF7\u5173\u95ED\u5360\u7528\u7A0B\u5E8F\u540E\u91CD\u8BD5";
        case "OverconstrainedError":
          return "\u8BBE\u5907\u4E0D\u6EE1\u8DB3\u8BF7\u6C42\u7684\u5206\u8FA8\u7387\u7EA6\u675F";
        case "AbortError":
          return "\u8BBE\u5907\u8BBF\u95EE\u88AB\u4E2D\u6B62";
        default:
          return err?.message ?? String(err);
      }
    }
    // 采集失败时列出本机媒体设备，帮助定位是缺摄像头还是缺麦克风。
    async _logDevices() {
      try {
        const devs = await navigator.mediaDevices.enumerateDevices();
        const fmt = (kind) => devs.filter((d) => d.kind === kind).map((d) => d.label || "(\u672A\u547D\u540D)").join(", ") || "(\u65E0)";
        this.log(`\u672C\u673A\u8BBE\u5907: \u6444\u50CF\u5934=[${fmt("videoinput")}] \u9EA6\u514B\u98CE=[${fmt("audioinput")}]`);
      } catch {
      }
    }
    _syncPublishButtons() {
      const connected = Boolean(this.signal?.connected);
      const active = Boolean(this.session && this.session.producers.size > 0);
      const src = active ? this.session.publishSource : null;
      const locked = this.publishing || !connected;
      $2("#btn-cam").disabled = locked;
      $2("#btn-screen").disabled = locked;
      $2("#btn-fake").disabled = locked || src === "fake";
      $2("#btn-stop").disabled = locked || !active;
      $2("#btn-cam").classList.toggle("btn-active", src === "camera");
      $2("#btn-screen").classList.toggle("btn-active", src === "screen");
      $2("#btn-fake").classList.toggle("btn-active", src === "fake");
    }
    // 成员列表渲染：名字、来源（web/xrtc）、在推的流、观看按钮。
    // 只有内容变化时才重建 DOM，避免 2 秒轮询打断按钮的悬停/点击。
    renderMembers(peers) {
      const snap = peers.map((p) => ({
        id: p.peerId,
        name: p.name,
        streams: p.producers.map((pr) => [
          pr.producerId,
          pr.kind,
          pr.source ?? "web",
          this.session.consumers.has(pr.producerId)
        ]),
        dcs: (p.dataProducers ?? []).map((dp) => [
          dp.dataProducerId,
          dp.label,
          this.session.dataConsumers.has(dp.dataProducerId)
        ])
      }));
      const sig = JSON.stringify(snap);
      if (sig === this._membersSig) {
        return;
      }
      this._membersSig = sig;
      const box = $2("#memberlist");
      box.textContent = "";
      for (const p of peers) {
        const row = document.createElement("div");
        row.className = "member";
        const title = document.createElement("span");
        title.className = "member-name";
        title.textContent = p.name;
        row.appendChild(title);
        const dcs = p.dataProducers ?? [];
        if (p.producers.length === 0 && dcs.length === 0) {
          const none = document.createElement("span");
          none.className = "member-idle";
          none.textContent = "\uFF08\u65E0\u6D41\uFF09";
          row.appendChild(none);
        }
        for (const pr of p.producers) {
          const btn = document.createElement("button");
          const watching = this.session.consumers.has(pr.producerId);
          btn.className = `watch-btn ${watching ? "watch-on" : ""}`;
          btn.textContent = `${watching ? "\u2713" : "\u25B6"} ${pr.kind}@${pr.source ?? "web"}`;
          btn.title = watching ? "\u70B9\u51FB\u53D6\u6D88\u8BA2\u9605" : "\u70B9\u51FB\u8BA2\u9605";
          btn.onclick = () => {
            const promise = watching ? this.session.unsubscribe(pr.producerId) : this.session.consumeProducer({
              peerId: p.peerId,
              producerId: pr.producerId,
              kind: pr.kind,
              name: p.name
            }).catch((e) => this.log(`consume failed: ${e.message}`));
            promise.then(() => this.refreshMembers());
          };
          row.appendChild(btn);
        }
        for (const dp of dcs) {
          if (p.peerId === this.peerId) {
            const tag = document.createElement("span");
            tag.className = "member-idle";
            tag.textContent = `[dc:${dp.label}]`;
            row.appendChild(tag);
            continue;
          }
          const btn = document.createElement("button");
          const watching = this.session.dataConsumers.has(dp.dataProducerId);
          btn.className = `watch-btn ${watching ? "watch-on" : ""}`;
          btn.textContent = `${watching ? "\u2713" : "\u25B6"} dc:${dp.label}`;
          btn.title = watching ? "\u70B9\u51FB\u53D6\u6D88\u8BA2\u9605\u6570\u636E\u901A\u9053" : "\u70B9\u51FB\u8BA2\u9605\u6570\u636E\u901A\u9053";
          btn.onclick = () => {
            const promise = watching ? this.session.unsubscribeData(dp.dataProducerId) : this.session.consumeDataProducer({
              peerId: p.peerId,
              dataProducerId: dp.dataProducerId,
              label: dp.label,
              protocol: dp.protocol,
              name: p.name
            }).catch((e) => this.log(`consumeData failed: ${e.message}`));
            promise.then(() => this.refreshMembers());
          };
          row.appendChild(btn);
        }
        box.appendChild(row);
      }
    }
    async refreshMembers() {
      try {
        const { peers } = await this.signal.request("listPeers");
        this.renderMembers(peers);
        const snap = this.session.snapshot();
        $2("#local").textContent = `producers=${snap.producers.length} consumers=${snap.consumerCount} dcPub=${snap.dataProducers.length} dcSub=${snap.dataConsumerCount}`;
      } catch {
      }
    }
    async run(cfg) {
      this._leaving = false;
      this.publishing = false;
      this._openingDc = false;
      this._statsBusy = false;
      this.cfg = { ...this.cfg, ...cfg };
      $2("#room").textContent = this.cfg.roomId;
      $2("#name").textContent = this.cfg.name;
      $2("#autosub").checked = this.cfg.autoSubscribe;
      $2("#autosub").onchange = (ev) => {
        this.cfg.autoSubscribe = ev.target.checked;
        this.log(`autoSubscribe=${this.cfg.autoSubscribe}`);
      };
      $2("#btn-fake").onclick = () => this.publishAs("fake");
      $2("#btn-cam").onclick = () => this.publishAs("camera");
      $2("#btn-screen").onclick = () => this.publishAs("screen");
      $2("#btn-stop").onclick = () => this.stopPublishing();
      $2("#btn-leave").onclick = () => this.leave();
      $2("#btn-reconnect").onclick = () => location.reload();
      $2("#btn-dc-toggle").onclick = () => this.setDcDrawerOpen(!this._dcOpen);
      $2("#btn-dc-close").onclick = () => this.setDcDrawerOpen(false);
      this.setDcDrawerOpen(false);
      this._dcUnread = 0;
      this._syncDcBadge();
      this._syncDcUi();
      $2("#btn-dc-open").onclick = async () => {
        if (this._openingDc) return;
        const btn = $2("#btn-dc-open");
        const label = ($2("#dc-label")?.value || "chat").trim() || "chat";
        this._openingDc = true;
        if (btn) btn.disabled = true;
        try {
          for (const old of [...this.session.dataProducers.values()]) {
            await this.session.closeDataProducer(old.id);
            this.logData(`[\u6211] \u5DF2\u5173\u95ED\u65E7\u901A\u9053 "${old.label}" (sid=${old.streamId})`);
          }
          const entry = await this.session.publishData(label);
          this.logData(`[\u6211] \u5DF2\u5F00\u901A\u901A\u9053 "${entry.label}" (sid=${entry.streamId})`);
          this.refreshMembers();
        } catch (err) {
          this.log(`publishData failed: ${err.message}`);
          this.logData(`[\u9519\u8BEF] \u5F00\u901A\u5931\u8D25: ${err.message}`);
        } finally {
          this._openingDc = false;
          if (btn) btn.disabled = false;
          this._syncDcUi();
          const msgInput = $2("#dc-msg");
          if (this._dcOpen && msgInput && !msgInput.disabled) {
            msgInput.focus();
          }
        }
      };
      const sendDcMsg = () => {
        const input = $2("#dc-msg");
        const active = [...this.session?.dataProducers.values() ?? []][0];
        const label = active?.label || ($2("#dc-label")?.value || "chat").trim() || "chat";
        const text = input?.value ?? "";
        if (!text) return;
        try {
          this.session.sendData(label, text);
          this.logData(`[\u6211 -> ${label}] ${text}`);
          input.value = "";
        } catch (err) {
          this.logData(`[\u9519\u8BEF] \u53D1\u9001\u5931\u8D25: ${err.message}`);
        }
      };
      $2("#btn-dc-send").onclick = sendDcMsg;
      $2("#dc-msg").onkeydown = (ev) => {
        if (ev.key === "Enter") {
          ev.preventDefault();
          sendDcMsg();
        }
      };
      const wsUrl = this.cfg.server || defaultServerUrl();
      this.signal = new SignalClient(wsUrl);
      this.session = new MediaSession({
        signal: this.signal,
        logger: (l) => this.log(l),
        mediaContainer: $2("#grid"),
        focusContainer: $2("#focus")
      });
      this.session.onLocalTrackEnded = () => {
        this.stopPublishing();
      };
      this.session.onDataMessage = ({ peerName, peerId, label, data, binary }) => {
        const sender = peerName || peerId || "remote";
        const preview = binary ? `<binary ${data?.byteLength ?? 0}B>` : data;
        this.logData(`[${sender} @ ${label}] ${preview}`);
        if (!this._dcOpen) {
          this._dcUnread += 1;
          this._syncDcBadge();
        }
      };
      this.signal.on("newProducer", (info) => {
        this.log(`newProducer ${info.kind} from ${info.name} (${info.source ?? "web"})`);
        this.session.syncProducerDirectory([info]);
        if (this.cfg.autoSubscribe) {
          this.session.consumeProducer(info).catch((e) => this.log(`consume failed: ${e.message}`));
        }
        this.refreshMembers();
      });
      this.signal.on("producerClosed", (info) => {
        this.log(`producerClosed ${info.producerId}`);
        this.session.removeFromProducerDirectory(info.producerId);
        this.session.removeConsumer(info.producerId);
        if (info.resetReceive || info.sessionId) {
          this.session.applyRenegotiation(info).catch((e) => this.log(`close renegotiation failed: ${e.message}`));
        }
        this.refreshMembers();
      });
      this.signal.on("newDataProducer", (info) => {
        this.log(`newDataProducer label=${info.label} from ${info.name}`);
        if (this.cfg.autoSubscribe) {
          this.session.consumeDataProducer(info).catch((e) => this.log(`consumeData failed: ${e.message}`));
        }
        this.refreshMembers();
      });
      this.signal.on("dataProducerClosed", (info) => {
        this.log(`dataProducerClosed ${info.dataProducerId}`);
        this.session.removeDataConsumer(info.dataProducerId);
        if (info.resetReceive) {
          this.session.applyRenegotiation(info).catch((e) => this.log(`dc close renegotiation failed: ${e.message}`));
        }
        this.refreshMembers();
      });
      this.signal.on("renegotiate", (info) => {
        this.session.applyRenegotiation(info).catch((e) => this.log(`renegotiation failed: ${e.message}`));
      });
      this.signal.on("layersChange", (info) => {
        this.session.onLayersChange(info);
      });
      this.signal.on("producerDemand", (info) => {
        this.session.onProducerDemand(info);
      });
      this.signal.on("close", () => {
        if (this._leaving) {
          return;
        }
        this.setStatus("disconnected");
        this._syncPublishButtons();
        $2("#btn-reconnect").hidden = false;
      });
      this.setStatus("connecting");
      this._syncPublishButtons();
      await this.signal.connect();
      const joined = await this.signal.request("join", {
        roomId: this.cfg.roomId,
        displayName: this.cfg.name,
        ...this.cfg.token ? { token: this.cfg.token } : {}
      });
      this.peerId = joined.peerId;
      const existingDcs = joined.dataProducers ?? [];
      this.log(`joined as peerId=${joined.peerId}, existing producers=${joined.producers.length}, dataProducers=${existingDcs.length}`);
      this.session.syncProducerDirectory(joined.producers);
      this.setStatus("joined");
      this._syncPublishButtons();
      $2("#btn-leave").hidden = false;
      if (this.cfg.autoPublish) {
        await this.publishAs("fake");
      }
      if (this.cfg.autoSubscribe) {
        for (const info of joined.producers) {
          await this.session.consumeProducer(info);
        }
        for (const info of existingDcs) {
          await this.session.consumeDataProducer(info);
        }
      }
      this.startStats();
      this.refreshMembers();
    }
    // 退出登录：断信令、释放媒体资源、清 UI，回到登录面板。
    async leave() {
      this._leaving = true;
      clearInterval(this.statsTimer);
      this.statsTimer = null;
      try {
        await this.session?.close();
      } catch {
      }
      try {
        this.signal?.close();
      } catch {
      }
      this.session = null;
      this.signal = null;
      this.peerId = null;
      this.publishing = false;
      this._openingDc = false;
      this._statsBusy = false;
      this.localTile = null;
      this.localVideo = null;
      this.localBadge = null;
      this._membersSig = "";
      $2("#grid").textContent = "";
      const focus = $2("#focus");
      focus.textContent = "";
      focus.hidden = true;
      $2("#memberlist").textContent = "";
      const dcLog = $2("#dc-log");
      if (dcLog) dcLog.textContent = "";
      this.setDcDrawerOpen(false);
      this._dcUnread = 0;
      this._syncDcBadge();
      this._syncDcUi();
      this._syncPublishButtons();
      $2("#local").textContent = "producers=0 consumers=0";
      $2("#btn-leave").hidden = true;
      $2("#btn-reconnect").hidden = true;
      this.setStatus("init");
      $2("#room").textContent = "-";
      $2("#name").textContent = "-";
      setAppVisible(false);
      showLoginPanel();
    }
    startStats() {
      clearInterval(this.statsTimer);
      this.statsTimer = setInterval(async () => {
        if (this._statsBusy || !this.session) {
          return;
        }
        this._statsBusy = true;
        const session = this.session;
        try {
          await this.refreshMembers();
          if (this.session === session) {
            await session.pollDownlinkStats();
          }
        } finally {
          this._statsBusy = false;
        }
      }, 2e3);
    }
  };
  window.addEventListener("DOMContentLoaded", () => {
    const app = new App();
    window.__rtcApp = app;
    let joining = false;
    const start = async (cfg) => {
      if (joining) {
        return;
      }
      joining = true;
      const joinBtn = $2("#lg-join");
      if (joinBtn) joinBtn.disabled = true;
      setAppVisible(true);
      try {
        await app.run(cfg);
      } catch (err) {
        console.error(err);
        app.log(`FATAL: ${err.message}`);
        app.setStatus("error");
        try {
          await app.session?.close();
        } catch {
        }
        try {
          app.signal?.close();
        } catch {
        }
        app.signal = null;
        app.session = null;
        setAppVisible(false);
        showLoginPanel();
      } finally {
        joining = false;
        if (joinBtn) joinBtn.disabled = false;
      }
    };
    setupLoginPanel((cfg) => void start(cfg));
    if (shouldAutoJoin()) {
      hideLoginPanel();
      void start(resolveConfig({}));
    }
  });
})();
//# sourceMappingURL=app.bundle.js.map
