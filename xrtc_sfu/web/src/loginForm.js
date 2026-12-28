// 主页面登录面板。
// 职责：字段默认值（服务器地址取当前页面来源）、localStorage 回填/记忆、
// URL 参数覆盖合并、是否跳过面板直接入房的判定。
//
// 合并优先级：URL 参数 > 表单输入 > localStorage > 内置默认。

const LS_KEY = 'rtc.login';

const $ = (sel) => document.querySelector(sel);

export function defaultServerUrl() {
  return `${location.protocol === 'https:' ? 'wss' : 'ws'}://${location.host}/ws`;
}

export function randomName(prefix = 'web') {
  return `${prefix}-${Math.random().toString(36).slice(2, 7)}`;
}

export function loadSaved() {
  try {
    return JSON.parse(localStorage.getItem(LS_KEY)) ?? null;
  } catch {
    return null;
  }
}

function saveSaved(cfg) {
  try {
    localStorage.setItem(LS_KEY, JSON.stringify({
      server: cfg.server, roomId: cfg.roomId, name: cfg.name, token: cfg.token,
    }));
  } catch {
    // 隐私模式等写入失败忽略
  }
}

function clearSaved() {
  try {
    localStorage.removeItem(LS_KEY);
  } catch {
    // ignore
  }
}

// URL 覆盖参数。带 room/name/token/server 任一即视为"带参直跳"
// （邀请链接、headless 自动化场景）；?login=1 强制显示面板。
export function urlOverrides() {
  const q = new URLSearchParams(location.search);
  const pick = (k) => q.get(k) ?? undefined;
  return {
    forceLogin: q.get('login') === '1',
    hasIdentity: ['room', 'name', 'token', 'server'].some((k) => q.get(k) != null),
    cfg: {
      server: pick('server'),
      roomId: pick('room'),
      name: pick('name'),
      token: pick('token'),
    },
  };
}

// 合并出最终入房配置（identity 四项；publish/subscribe/fps 行为参数不在此处）。
export function resolveConfig(form = {}) {
  const url = urlOverrides();
  const saved = loadSaved() ?? {};
  const pick = (key, dflt) => url.cfg[key] ?? form[key] ?? saved[key] ?? dflt;
  return {
    server: pick('server', defaultServerUrl()),
    roomId: pick('roomId', 'test'),
    name: pick('name', randomName()),
    token: pick('token', 'xrtc'),
  };
}

export function shouldAutoJoin() {
  const url = urlOverrides();
  return url.hasIdentity && !url.forceLogin;
}

export function hideLoginPanel() {
  $('#login').hidden = true;
}

export function showLoginPanel() {
  $('#login').hidden = false;
}

// 绑定登录面板：填默认值（localStorage 回填）、提交时记忆/清除并回调 onJoin(cfg)。
export function setupLoginPanel(onJoin) {
  const defaults = resolveConfig({});
  $('#lg-server').value = defaults.server;
  $('#lg-room').value = defaults.roomId;
  $('#lg-name').value = defaults.name;
  $('#lg-token').value = defaults.token;
  $('#lg-remember').checked = loadSaved() != null;

  $('#lg-form').addEventListener('submit', (ev) => {
    ev.preventDefault();
    const cfg = {
      server: $('#lg-server').value.trim() || defaultServerUrl(),
      roomId: $('#lg-room').value.trim() || 'test',
      name: $('#lg-name').value.trim() || randomName(),
      token: $('#lg-token').value.trim(),
    };
    if ($('#lg-remember').checked) {
      saveSaved(cfg);
    } else {
      clearSaved();
    }
    hideLoginPanel();
    onJoin(cfg);
  });

}
