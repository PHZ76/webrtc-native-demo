// auth.js 单测：HS256 签发/验证的完整闭环与各类拒绝路径。运行：npm test。
import test from 'node:test';
import assert from 'node:assert/strict';
import { createHmac } from 'node:crypto';

import { signToken, verifyToken, DEBUG_TOKEN, DEBUG_SECRET } from '../auth.js';

const SECRET = 'test-secret-do-not-use-in-prod';
const NOW = 1_700_000_000; // 固定"现在"，保证用例可重复

function makeClaims(overrides = {}) {
  return { room: 'test', name: 'ipc1', role: 'pub', exp: NOW + 3600, ...overrides };
}

test('签发→验证闭环：合法 token 还原 claims', () => {
  const token = signToken(makeClaims(), SECRET);
  const result = verifyToken(token, SECRET, NOW);
  assert.equal(result.ok, true);
  assert.equal(result.claims.room, 'test');
  assert.equal(result.claims.name, 'ipc1');
  assert.equal(result.claims.role, 'pub');
  assert.equal(result.claims.exp, NOW + 3600);
  assert.ok(Number.isFinite(result.claims.iat));
});

test('格式非法：段数不对 / 空串', () => {
  assert.equal(verifyToken('', SECRET, NOW).ok, false);
  assert.equal(verifyToken('a.b', SECRET, NOW).ok, false);
  assert.equal(verifyToken('a.b.c.d', SECRET, NOW).ok, false);
});

test('签名不匹配：密钥错 / token 被篡改', () => {
  const token = signToken(makeClaims(), SECRET);
  assert.equal(verifyToken(token, 'other-secret', NOW).ok, false);
  // 改 payload 最后几个字符（改 claims 但不动签名）
  const parts = token.split('.');
  const tampered = `${parts[0]}.${parts[1].slice(0, -2)}xx.${parts[2]}`;
  assert.equal(verifyToken(tampered, SECRET, NOW).ok, false);
});

test('过期判定：exp <= now 拒绝，exp > now 放行', () => {
  const token = signToken(makeClaims({ exp: NOW + 60 }), SECRET);
  assert.equal(verifyToken(token, SECRET, NOW + 59).ok, true);
  assert.equal(verifyToken(token, SECRET, NOW + 60).ok, false);
  assert.equal(verifyToken(token, SECRET, NOW + 61).reason, 'token expired');
});

test('claims 字段缺失/非法一律拒绝', () => {
  // 绕过 signToken 的入参校验，手工拼非法 payload（真实攻击者会这么做）。
  const b64 = (o) => Buffer.from(JSON.stringify(o)).toString('base64url');
  const sign = (claims) => {
    const input = `${b64({ alg: 'HS256', typ: 'JWT' })}.${b64(claims)}`;
    const sig = createHmac('sha256', SECRET).update(input).digest('base64url');
    return `${input}.${sig}`;
  };
  for (const bad of [
    { name: 'a', role: 'pub', exp: NOW + 60 },            // 缺 room
    { room: 't', role: 'pub', exp: NOW + 60 },            // 缺 name
    { room: 't', name: 'a', role: 'admin', exp: NOW + 60 }, // 非法 role
    { room: 't', name: 'a', role: 'pub' },                // 缺 exp
    'not-an-object',
  ]) {
    const result = verifyToken(sign(bad), SECRET, NOW);
    assert.equal(result.ok, false, JSON.stringify(bad));
  }
});

test('签发侧入参校验：非法 claims 直接抛错', () => {
  assert.throws(() => signToken(makeClaims({ role: 'admin' }), SECRET), /role/);
  assert.throws(() => signToken(makeClaims({ room: '' }), SECRET), /room/);
});

test('通用调试 token：默认调试密钥放行，换私有密钥立即失效', () => {
  const ok = verifyToken(DEBUG_TOKEN, DEBUG_SECRET, NOW);
  assert.equal(ok.ok, true);
  assert.equal(ok.claims.room, '*');
  assert.equal(ok.claims.role, 'pubsub');
  // 生产密钥下 "xrtc" 不再是合法 token（防后门）
  assert.equal(verifyToken(DEBUG_TOKEN, 'prod-secret', NOW).ok, false);
  assert.equal(verifyToken(DEBUG_TOKEN, '', NOW).ok, false);
});
