// 主页面控制器：登录面板 → 加入房间 → SDP 发布/订阅 → 成员列表与媒体统计。
// URL 带 room/name/token/server 任一参数时跳过登录面板直接入房
// （邀请链接、自动化），?login=1 强制显示面板。
import { SignalClient } from './signaling.js';
import { MediaSession } from './mediasession.js';
import {
  defaultServerUrl,
  hideLoginPanel,
  resolveConfig,
  setupLoginPanel,
  shouldAutoJoin,
  showLoginPanel,
} from './loginForm.js';

const $ = (sel) => document.querySelector(sel);

// 行为类 URL 参数（identity 四项由 loginForm.resolveConfig 统一合并）。
function params() {
  const q = new URLSearchParams(location.search);
  return {
    autoPublish: q.get('publish') !== '0',
    autoSubscribe: q.get('subscribe') !== '0',
    // fake 测试源帧率（1-60，默认 30），如 ?fps=60。
    fakeFps: Math.min(60, Math.max(1, parseInt(q.get('fps'), 10) || 30)),
  };
}

function setAppVisible(visible) {
  for (const el of document.querySelectorAll('.app-section')) {
    el.hidden = !visible;
  }
}

class App {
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
    this._membersSig = '';
    // 退出登录中标记：signal close 事件不当作异常断线处理。
    this._leaving = false;
    // DataChannel 右侧抽屉状态与未读消息计数。
    this._dcOpen = false;
    this._dcUnread = 0;

    document.addEventListener('keydown', (ev) => {
      if (ev.key === 'Escape' && this._dcOpen) {
        this.setDcDrawerOpen(false);
      }
    });

    // 发布页切到后台时，浏览器会把定时器节流（Chrome 约 1 次/秒），
    // fake 画布帧率暴跌，对端看到的画面会明显变卡。这里给出可见提示。
    // 只注册一次（run 可能因退出再入房被多次调用）。
    document.addEventListener('visibilitychange', () => {
      if (!this.session) {
        return;
      }
      if (document.hidden && this.session.producers.size > 0) {
        this.setStatus('joined（后台运行：浏览器限制帧率，对端画面会变卡）');
      } else if (!document.hidden) {
        this.setStatus('joined');
      }
    });
  }

  log(line) {
    const box = $('#log');
    const time = new Date().toISOString().slice(11, 19);
    box.textContent += `${time} ${line}\n`;
    box.scrollTop = box.scrollHeight;
  }

  logData(line) {
    const box = $('#dc-log');
    if (!box) return;
    const time = new Date().toISOString().slice(11, 19);
    box.textContent += `${time} ${line}\n`;
    box.scrollTop = box.scrollHeight;
  }

  setDcDrawerOpen(open) {
    this._dcOpen = !!open;
    const drawer = $('#dc-drawer');
    const toggle = $('#btn-dc-toggle');
    if (drawer) drawer.hidden = !this._dcOpen;
    if (toggle) {
      toggle.classList.toggle('dc-open', this._dcOpen);
      toggle.setAttribute('aria-expanded', String(this._dcOpen));
    }
    if (this._dcOpen) {
      this._dcUnread = 0;
      this._syncDcBadge();
      const msgInput = $('#dc-msg');
      const labelInput = $('#dc-label');
      if (msgInput && !msgInput.disabled) {
        msgInput.focus();
      } else if (labelInput) {
        labelInput.focus();
      }
    }
  }

  _syncDcBadge() {
    const badge = $('#dc-badge');
    if (!badge) return;
    if (this._dcUnread <= 0) {
      badge.hidden = true;
      badge.textContent = '0';
    } else {
      badge.hidden = false;
      badge.textContent = this._dcUnread > 99 ? '99+' : String(this._dcUnread);
    }
  }

  _syncDcUi() {
    const active = this.session
      ? [...this.session.dataProducers.values()][0] ?? null
      : null;
    const stateEl = $('#dc-state');
    const openBtn = $('#btn-dc-open');
    const msgInput = $('#dc-msg');
    const sendBtn = $('#btn-dc-send');
    if (stateEl) {
      stateEl.textContent = active ? `已开通: ${active.label}` : '未开通';
      stateEl.classList.toggle('dc-state-on', Boolean(active));
    }
    if (openBtn && !this._openingDc) {
      openBtn.textContent = active ? '切换通道' : '开通通道';
    }
    if (msgInput) {
      msgInput.disabled = !active;
      msgInput.placeholder = active ? '输入消息回车发送...' : '请先开通通道...';
    }
    if (sendBtn) {
      sendBtn.disabled = !active;
    }
  }

  setStatus(text) {
    $('#status').textContent = text;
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
      // 切换来源（摄像头 / 共享屏幕 / 测试源）统一替换当前轨道，避免叠加多路重复流，
      // 也避免本地预览 <video> 仍停留在第一条旧轨道上导致首次切屏“看似失败”。
      const kinds = await this.session.publish(this.cfg.name, source, {
        fakeFps: this.cfg.fakeFps,
      });
      const fpsNote = source === 'fake' ? ` fps=${this.cfg.fakeFps}` : '';
      this.log(`published source=${source}${fpsNote} kinds=${kinds.join(',')}`);
      this._showLocalTile(source);
    } catch (err) {
      this.log(`publish(${source}) failed: ${this._friendlyMediaError(err)}`);
      if (source === 'camera' || source === 'screen') {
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
      this.log('stopped publishing');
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
      const tile = document.createElement('div');
      tile.className = 'tile tile-local';
      const v = document.createElement('video');
      v.autoplay = true;
      v.muted = true;
      v.playsInline = true;
      const badge = document.createElement('span');
      badge.className = 'badge';
      tile.appendChild(v);
      tile.appendChild(badge);
      this.localTile = tile;
      this.localVideo = v;
      this.localBadge = badge;
      $('#grid').prepend(tile);
    }
    if (stream && stream.getVideoTracks().length > 0) {
      this.localBadge.textContent = `${this.cfg.name}（我）· ${source}`;
      this.localVideo.srcObject = stream;
      this.localTile.style.display = '';
      // 复用 <video> 切换 srcObject 时显式调用 play()，避免旧轨道 stop 后停在黑屏/暂停态。
      this.localVideo.play().catch(() => {});
    } else {
      this.localVideo.srcObject = null;
      this.localTile.style.display = 'none';
    }
  }

  _hideLocalTile() {
    if (!this.localTile) {
      return;
    }
    this.localVideo.srcObject = null;
    this.localTile.style.display = 'none';
  }

  // 把 getUserMedia/getDisplayMedia 的错误名翻译成中文提示。
  _friendlyMediaError(err) {
    // 非安全上下文（公网 http://IP 打开页面）浏览器不注入 mediaDevices。
    if (!navigator.mediaDevices) {
      return '当前页面非 HTTPS/localhost，浏览器禁用了摄像头/屏幕采集' +
        '（订阅观看不受影响；采集发布请用 localhost 或 HTTPS 打开）';
    }
    switch (err?.name) {
      case 'NotFoundError':
        return '未检测到摄像头/麦克风设备（本机无设备，或设备被禁用）';
      case 'NotAllowedError':
      case 'SecurityError':
        return '摄像头/麦克风权限被拒绝，请在浏览器站点设置中允许';
      case 'NotReadableError':
        return '摄像头/麦克风被其他应用占用，请关闭占用程序后重试';
      case 'OverconstrainedError':
        return '设备不满足请求的分辨率约束';
      case 'AbortError':
        return '设备访问被中止';
      default:
        return err?.message ?? String(err);
    }
  }

  // 采集失败时列出本机媒体设备，帮助定位是缺摄像头还是缺麦克风。
  async _logDevices() {
    try {
      const devs = await navigator.mediaDevices.enumerateDevices();
      const fmt = (kind) =>
        devs
          .filter((d) => d.kind === kind)
          .map((d) => d.label || '(未命名)')
          .join(', ') || '(无)';
      this.log(`本机设备: 摄像头=[${fmt('videoinput')}] 麦克风=[${fmt('audioinput')}]`);
    } catch {
      // 枚举失败忽略
    }
  }

  _syncPublishButtons() {
    const connected = Boolean(this.signal?.connected);
    const active = Boolean(this.session && this.session.producers.size > 0);
    const src = active ? this.session.publishSource : null;
    const locked = this.publishing || !connected;
    $('#btn-cam').disabled = locked;
    $('#btn-screen').disabled = locked;
    $('#btn-fake').disabled = locked || src === 'fake';
    $('#btn-stop').disabled = locked || !active;
    $('#btn-cam').classList.toggle('btn-active', src === 'camera');
    $('#btn-screen').classList.toggle('btn-active', src === 'screen');
    $('#btn-fake').classList.toggle('btn-active', src === 'fake');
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
        pr.source ?? 'web',
        this.session.consumers.has(pr.producerId),
      ]),
      dcs: (p.dataProducers ?? []).map((dp) => [
        dp.dataProducerId,
        dp.label,
        this.session.dataConsumers.has(dp.dataProducerId),
      ]),
    }));
    const sig = JSON.stringify(snap);
    if (sig === this._membersSig) {
      return;
    }
    this._membersSig = sig;
    const box = $('#memberlist');
    box.textContent = '';
    for (const p of peers) {
      const row = document.createElement('div');
      row.className = 'member';
      const title = document.createElement('span');
      title.className = 'member-name';
      title.textContent = p.name;
      row.appendChild(title);

      const dcs = p.dataProducers ?? [];
      if (p.producers.length === 0 && dcs.length === 0) {
        const none = document.createElement('span');
        none.className = 'member-idle';
        none.textContent = '（无流）';
        row.appendChild(none);
      }
      for (const pr of p.producers) {
        const btn = document.createElement('button');
        const watching = this.session.consumers.has(pr.producerId);
        btn.className = `watch-btn ${watching ? 'watch-on' : ''}`;
        btn.textContent = `${watching ? '✓' : '▶'} ${pr.kind}@${pr.source ?? 'web'}`;
        btn.title = watching ? '点击取消订阅' : '点击订阅';
        btn.onclick = () => {
          const promise = watching
            ? this.session.unsubscribe(pr.producerId)
            : this.session.consumeProducer({
                peerId: p.peerId, producerId: pr.producerId,
                kind: pr.kind, name: p.name,
              }).catch((e) => this.log(`consume failed: ${e.message}`));
          promise.then(() => this.refreshMembers());
        };
        row.appendChild(btn);
      }
      for (const dp of dcs) {
        if (p.peerId === this.peerId) {
          const tag = document.createElement('span');
          tag.className = 'member-idle';
          tag.textContent = `[dc:${dp.label}]`;
          row.appendChild(tag);
          continue;
        }
        const btn = document.createElement('button');
        const watching = this.session.dataConsumers.has(dp.dataProducerId);
        btn.className = `watch-btn ${watching ? 'watch-on' : ''}`;
        btn.textContent = `${watching ? '✓' : '▶'} dc:${dp.label}`;
        btn.title = watching ? '点击取消订阅数据通道' : '点击订阅数据通道';
        btn.onclick = () => {
          const promise = watching
            ? this.session.unsubscribeData(dp.dataProducerId)
            : this.session.consumeDataProducer({
                peerId: p.peerId,
                dataProducerId: dp.dataProducerId,
                label: dp.label,
                protocol: dp.protocol,
                name: p.name,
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
      const { peers } = await this.signal.request('listPeers');
      this.renderMembers(peers);
      const snap = this.session.snapshot();
      $('#local').textContent =
        `producers=${snap.producers.length} consumers=${snap.consumerCount}` +
        ` dcPub=${snap.dataProducers.length} dcSub=${snap.dataConsumerCount}`;
    } catch {
      // 断开期间忽略
    }
  }

  async run(cfg) {
    this._leaving = false;
    this.publishing = false;
    this._openingDc = false;
    this._statsBusy = false;
    this.cfg = { ...this.cfg, ...cfg };
    $('#room').textContent = this.cfg.roomId;
    $('#name').textContent = this.cfg.name;
    $('#autosub').checked = this.cfg.autoSubscribe;
    $('#autosub').onchange = (ev) => {
      this.cfg.autoSubscribe = ev.target.checked;
      this.log(`autoSubscribe=${this.cfg.autoSubscribe}`);
    };
    $('#btn-fake').onclick = () => this.publishAs('fake');
    $('#btn-cam').onclick = () => this.publishAs('camera');
    $('#btn-screen').onclick = () => this.publishAs('screen');
    $('#btn-stop').onclick = () => this.stopPublishing();
    $('#btn-leave').onclick = () => this.leave();
    $('#btn-reconnect').onclick = () => location.reload();
    $('#btn-dc-toggle').onclick = () => this.setDcDrawerOpen(!this._dcOpen);
    $('#btn-dc-close').onclick = () => this.setDcDrawerOpen(false);
    this.setDcDrawerOpen(false);
    this._dcUnread = 0;
    this._syncDcBadge();
    this._syncDcUi();
    $('#btn-dc-open').onclick = async () => {
      if (this._openingDc) return;
      const btn = $('#btn-dc-open');
      const label = ($('#dc-label')?.value || 'chat').trim() || 'chat';
      this._openingDc = true;
      if (btn) btn.disabled = true;
      try {
        // 界面只保留一条本地 DataChannel：开新通道前先关闭已有旧通道。
        for (const old of [...this.session.dataProducers.values()]) {
          await this.session.closeDataProducer(old.id);
          this.logData(`[我] 已关闭旧通道 "${old.label}" (sid=${old.streamId})`);
        }
        const entry = await this.session.publishData(label);
        this.logData(`[我] 已开通通道 "${entry.label}" (sid=${entry.streamId})`);
        this.refreshMembers();
      } catch (err) {
        this.log(`publishData failed: ${err.message}`);
        this.logData(`[错误] 开通失败: ${err.message}`);
      } finally {
        this._openingDc = false;
        if (btn) btn.disabled = false;
        this._syncDcUi();
        const msgInput = $('#dc-msg');
        if (this._dcOpen && msgInput && !msgInput.disabled) {
          msgInput.focus();
        }
      }
    };
    const sendDcMsg = () => {
      const input = $('#dc-msg');
      const active = [...(this.session?.dataProducers.values() ?? [])][0];
      const label = active?.label || ($('#dc-label')?.value || 'chat').trim() || 'chat';
      const text = input?.value ?? '';
      if (!text) return;
      try {
        this.session.sendData(label, text);
        this.logData(`[我 -> ${label}] ${text}`);
        input.value = '';
      } catch (err) {
        this.logData(`[错误] 发送失败: ${err.message}`);
      }
    };
    $('#btn-dc-send').onclick = sendDcMsg;
    $('#dc-msg').onkeydown = (ev) => {
      if (ev.key === 'Enter') {
        ev.preventDefault();
        sendDcMsg();
      }
    };

    // 服务器地址来自登录面板/URL/localStorage（loginForm.js 合并），
    // 默认即当前页面所在 SFU。
    const wsUrl = this.cfg.server || defaultServerUrl();
    this.signal = new SignalClient(wsUrl);
    this.session = new MediaSession({
      signal: this.signal,
      logger: (l) => this.log(l),
      mediaContainer: $('#grid'),
      focusContainer: $('#focus'),
    });
    this.session.onLocalTrackEnded = () => {
      // 用户点击浏览器自带“停止共享”浮条时自动停止发布并同步按钮。
      this.stopPublishing();
    };
    this.session.onDataMessage = ({ peerName, peerId, label, data, binary }) => {
      const sender = peerName || peerId || 'remote';
      const preview = binary ? `<binary ${data?.byteLength ?? 0}B>` : data;
      this.logData(`[${sender} @ ${label}] ${preview}`);
      if (!this._dcOpen) {
        this._dcUnread += 1;
        this._syncDcBadge();
      }
    };

    this.signal.on('newProducer', (info) => {
      this.log(`newProducer ${info.kind} from ${info.name} (${info.source ?? 'web'})`);
      this.session.syncProducerDirectory([info]);
      if (this.cfg.autoSubscribe) {
        this.session.consumeProducer(info).catch((e) => this.log(`consume failed: ${e.message}`));
      }
      this.refreshMembers();
    });
    this.signal.on('producerClosed', (info) => {
      this.log(`producerClosed ${info.producerId}`);
      this.session.removeFromProducerDirectory(info.producerId);
      this.session.removeConsumer(info.producerId);
      if (info.resetReceive || info.sessionId) {
        this.session.applyRenegotiation(info)
          .catch((e) => this.log(`close renegotiation failed: ${e.message}`));
      }
      this.refreshMembers();
    });
    this.signal.on('newDataProducer', (info) => {
      this.log(`newDataProducer label=${info.label} from ${info.name}`);
      if (this.cfg.autoSubscribe) {
        this.session.consumeDataProducer(info)
          .catch((e) => this.log(`consumeData failed: ${e.message}`));
      }
      this.refreshMembers();
    });
    this.signal.on('dataProducerClosed', (info) => {
      this.log(`dataProducerClosed ${info.dataProducerId}`);
      this.session.removeDataConsumer(info.dataProducerId);
      if (info.resetReceive) {
        this.session.applyRenegotiation(info)
          .catch((e) => this.log(`dc close renegotiation failed: ${e.message}`));
      }
      this.refreshMembers();
    });
    this.signal.on('renegotiate', (info) => {
      this.session.applyRenegotiation(info)
        .catch((e) => this.log(`renegotiation failed: ${e.message}`));
    });
    // simulcast 档位变化：服务端转发 consumer 的 layerschange。
    this.signal.on('layersChange', (info) => {
      this.session.onLayersChange(info);
    });
    // 按需推流通知：无订阅者时停发 RTP，有订阅者时恢复。
    this.signal.on('producerDemand', (info) => {
      this.session.onProducerDemand(info);
    });
    this.signal.on('close', () => {
      // 主动退出登录触发的 close 不算断线，不显示重连。
      if (this._leaving) {
        return;
      }
      this.setStatus('disconnected');
      this._syncPublishButtons();
      $('#btn-reconnect').hidden = false;
    });

    this.setStatus('connecting');
    this._syncPublishButtons();
    await this.signal.connect();

    const joined = await this.signal.request('join', {
      roomId: this.cfg.roomId,
      displayName: this.cfg.name,
      ...(this.cfg.token ? { token: this.cfg.token } : {}),
    });
    this.peerId = joined.peerId;
    const existingDcs = joined.dataProducers ?? [];
    this.log(`joined as peerId=${joined.peerId}, existing producers=${joined.producers.length}, dataProducers=${existingDcs.length}`);
    this.session.syncProducerDirectory(joined.producers);
    this.setStatus('joined');
    this._syncPublishButtons();
    $('#btn-leave').hidden = false;

    if (this.cfg.autoPublish) {
      // 默认 fake 源（无需权限弹窗）；摄像头/共享屏幕由按钮显式触发。
      await this.publishAs('fake');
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
      // 已关闭则忽略
    }
    try {
      this.signal?.close();
    } catch {
      // ignore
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
    this._membersSig = '';
    $('#grid').textContent = '';
    const focus = $('#focus');
    focus.textContent = '';
    focus.hidden = true;
    $('#memberlist').textContent = '';
    const dcLog = $('#dc-log');
    if (dcLog) dcLog.textContent = '';
    this.setDcDrawerOpen(false);
    this._dcUnread = 0;
    this._syncDcBadge();
    this._syncDcUi();
    this._syncPublishButtons();
    $('#local').textContent = 'producers=0 consumers=0';
    $('#btn-leave').hidden = true;
    $('#btn-reconnect').hidden = true;
    this.setStatus('init');
    $('#room').textContent = '-';
    $('#name').textContent = '-';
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
        // 成员列表 + 本地计数
        await this.refreshMembers();
        if (this.session === session) {
          // 下行码率/丢包 → tile 角标
          await session.pollDownlinkStats();
        }
      } finally {
        this._statsBusy = false;
      }
    }, 2000);
  }
}

window.addEventListener('DOMContentLoaded', () => {
  const app = new App();
  window.__rtcApp = app;

  let joining = false;
  const start = async (cfg) => {
    if (joining) {
      return;
    }
    joining = true;
    const joinBtn = $('#lg-join');
    if (joinBtn) joinBtn.disabled = true;
    setAppVisible(true);
    try {
      await app.run(cfg);
    } catch (err) {
      console.error(err);
      app.log(`FATAL: ${err.message}`);
      app.setStatus('error');
      // join 失败（如 token 错误）回到登录面板，允许改参重试。
      try {
        await app.session?.close();
      } catch {
        // ignore
      }
      try {
        app.signal?.close();
      } catch {
        // ignore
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
  // URL 带身份参数（邀请链接/自动化）→ 跳过面板直接入房。
  if (shouldAutoJoin()) {
    hideLoginPanel();
    void start(resolveConfig({}));
  }
});
