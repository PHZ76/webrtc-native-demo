// 信令 Token 鉴权（HS256，仿 JWT 三段式，无第三方依赖）。
//
// 背景：demo 信令最初对 join/publish 等消息无条件信任（"裸奔"），
// 本模块补生产化第一步——所有 join 必须携带合法 token，服务端验签 +
// 过期 + 房间绑定，并按 role 限制后续消息（见 index.js 的角色门）。
//
// token 格式（与 JWT 兼容的子集，方便将来接入标准 JWT）：
//   base64url(header) . base64url(payload) . base64url(HMAC-SHA256(前段, secret))
//   header  = {"alg":"HS256","typ":"JWT"}
//   payload = {room, name, role, exp, iat}
//     room : 允许加入的房间 id；"*" 为通配（服务端专用调试 token）
//     name : 设备/用户标识，入房后作为 displayName（不再信客户端自报）
//     role : pub（仅推流）| sub（仅订阅）| pubsub（推流+订阅）
//     exp  : 过期 Unix 秒；iat 签发 Unix 秒
// 验证 = 签名比对（timingSafeEqual 防时序侧信道）+ exp 未过期；
// room/role 匹配由调用方（index.js）按业务语义判定。
// 签发工具见 sign_token.js；密钥不进仓库，经环境变量 SFU_TOKEN_SECRET 下发。

import crypto from 'node:crypto';

// 调试约定（仅调试用，生产必须换密钥）：
//   服务端默认密钥 = DEBUG_SECRET（config.js 在 SFU_TOKEN_SECRET 未设置时使用）；
//   通用调试 token = DEBUG_TOKEN，仅当服务端密钥恰为 DEBUG_SECRET 时放行
//   （claims 视为 room="*" / role=pubsub）。生产设置私有密钥后 DEBUG_TOKEN
//   自动失效，不会成为后门。各 demo 客户端默认携带该 token。
export const DEBUG_SECRET = 'xrtc-sfu-debug-secret';
export const DEBUG_TOKEN = 'xrtc';

// role 取值；AUTH_ROLES 供校验，ROLE_* 供 index.js 分组判定。
export const ROLE_PUB = 'pub';
export const ROLE_SUB = 'sub';
export const ROLE_PUBSUB = 'pubsub';
export const AUTH_ROLES = new Set([ROLE_PUB, ROLE_SUB, ROLE_PUBSUB]);

function b64urlEncode(buf) {
  return Buffer.from(buf).toString('base64url');
}

function b64urlDecode(str) {
  return Buffer.from(str, 'base64url');
}

function hmacSha256(data, secret) {
  return crypto.createHmac('sha256', secret).update(data).digest();
}

// 校验 claims 字段合法性；返回 null 表示合法，否则返回错误原因字符串。
function validateClaims(claims) {
  if (typeof claims !== 'object' || claims === null) {
    return 'payload not an object';
  }
  if (typeof claims.room !== 'string' || claims.room.length === 0) {
    return 'claims.room missing';
  }
  if (typeof claims.name !== 'string' || claims.name.length === 0) {
    return 'claims.name missing';
  }
  if (!AUTH_ROLES.has(claims.role)) {
    return `claims.role must be one of ${[...AUTH_ROLES].join('/')}`;
  }
  if (!Number.isFinite(claims.exp)) {
    return 'claims.exp missing';
  }
  return null;
}

// 签发 token。claims: {room, name, role, exp(Unix秒)}；iat 自动补当前时间。
export function signToken(claims, secret) {
  const invalid = validateClaims(claims);
  if (invalid) {
    throw new Error(`invalid claims: ${invalid}`);
  }
  const header = { alg: 'HS256', typ: 'JWT' };
  const payload = { ...claims, iat: Math.floor(Date.now() / 1000) };
  const signingInput =
    `${b64urlEncode(JSON.stringify(header))}.${b64urlEncode(JSON.stringify(payload))}`;
  const sig = hmacSha256(signingInput, secret);
  return `${signingInput}.${b64urlEncode(sig)}`;
}

// 验证 token；nowSec 可注入（测试用）。返回 {ok:true, claims} 或
// {ok:false, reason}——reason 给日志/错误响应用，不区分"签名错"还是
// "过期"以外的细节（对外只报 unauthorized，防枚举）。
export function verifyToken(token, secret, nowSec = Math.floor(Date.now() / 1000)) {
  if (typeof secret !== 'string' || secret.length === 0) {
    return { ok: false, reason: 'missing secret' };
  }
  if (typeof token !== 'string' || token.length === 0) {
    return { ok: false, reason: 'empty token' };
  }
  // 通用调试 token：仅默认调试密钥下有效（见文件头 DEBUG_* 说明）。
  // debug=true 标记给 index.js：该 token 的 name 只是占位（全网都是
  // 'xrtc'），无区分度，入房显示名应取客户端自报的 displayName；
  // 真实签名 token 仍以 claims.name 为准（不信客户端自报）。
  if (token === DEBUG_TOKEN && secret === DEBUG_SECRET) {
    return {
      ok: true,
      claims: {
        room: '*', name: DEBUG_TOKEN, role: ROLE_PUBSUB,
        exp: nowSec + 1, iat: nowSec, debug: true,
      },
    };
  }
  const parts = token.split('.');
  if (parts.length !== 3) {
    return { ok: false, reason: 'bad token format' };
  }
  const signingInput = `${parts[0]}.${parts[1]}`;
  const expect = hmacSha256(signingInput, secret);
  let actual;
  try {
    actual = b64urlDecode(parts[2]);
  } catch {
    return { ok: false, reason: 'bad signature encoding' };
  }
  if (actual.length !== expect.length || !crypto.timingSafeEqual(actual, expect)) {
    return { ok: false, reason: 'signature mismatch' };
  }
  let claims;
  try {
    claims = JSON.parse(b64urlDecode(parts[1]).toString('utf8'));
  } catch {
    return { ok: false, reason: 'bad payload encoding' };
  }
  const invalid = validateClaims(claims);
  if (invalid) {
    return { ok: false, reason: invalid };
  }
  if (claims.exp <= nowSec) {
    return { ok: false, reason: 'token expired' };
  }
  return { ok: true, claims };
}
