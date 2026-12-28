// Token 签发工具（对应 auth.js 的 HS256 格式）。
//
// 用法：
//   node sign_token.js --room test --name ipc1 --role pub --days 30
//   node sign_token.js --room '*' --name admin --role pubsub --hours 2
//
// 密钥来源（优先级从高到低）：
//   --secret <值>  >  环境变量 SFU_TOKEN_SECRET  >  报错提示
// 生成密钥（一次性，备份好，不进 git）：
//   node -e "console.log(require('crypto').randomBytes(32).toString('hex'))"
//
// 参数：
//   --room    允许加入的房间 id；"*" 为通配（服务端调试 token）
//   --name    设备/用户标识，入房后作为 displayName
//   --role    pub（仅推流）| sub（仅订阅）| pubsub（默认，推流+订阅）
//   --days N  有效期天数（默认 30）；--hours N 有效期小时数（优先于 --days）
//   --exp TS  直接指定过期 Unix 秒（优先于 --hours/--days）
import { signToken, AUTH_ROLES } from './auth.js';

function argValue(key, def = null) {
  const i = process.argv.indexOf(key);
  if (i >= 0 && i + 1 < process.argv.length) {
    return process.argv[i + 1];
  }
  const prefix = `${key}=`;
  const hit = process.argv.find((a) => a.startsWith(prefix));
  return hit ? hit.slice(prefix.length) : def;
}

function main() {
  const room = argValue('--room');
  const name = argValue('--name');
  const role = argValue('--role', 'pubsub');
  const secret = argValue('--secret') || process.env.SFU_TOKEN_SECRET || '';

  const problems = [];
  if (!room) problems.push('缺少 --room <房间id>（"*" 为通配）');
  if (!name) problems.push('缺少 --name <设备/用户标识>');
  if (!AUTH_ROLES.has(role)) {
    problems.push(`--role 必须是 ${[...AUTH_ROLES].join('/')} 之一`);
  }
  if (!secret) {
    problems.push(
      '缺少密钥：用 --secret <值> 或环境变量 SFU_TOKEN_SECRET\n' +
      '生成新密钥：node -e "console.log(require(\'crypto\').randomBytes(32).toString(\'hex\'))"',
    );
  }
  if (problems.length > 0) {
    console.error(problems.join('\n'));
    console.error(
      '\n用法：node sign_token.js --room test --name ipc1 --role pub --days 30');
    process.exit(1);
  }

  const nowSec = Math.floor(Date.now() / 1000);
  const expArg = argValue('--exp');
  const hoursArg = argValue('--hours');
  const daysArg = argValue('--days', '30');
  let exp;
  if (expArg) {
    exp = Number(expArg);
  } else if (hoursArg) {
    exp = nowSec + Number(hoursArg) * 3600;
  } else {
    exp = nowSec + Number(daysArg) * 86400;
  }
  if (!Number.isFinite(exp) || exp <= nowSec) {
    console.error('有效期必须是将来的时间点');
    process.exit(1);
  }

  const token = signToken({ room, name, role, exp }, secret);
  console.log(`token: ${token}`);
  console.log(
    `claims: room=${room} name=${name} role=${role} ` +
    `exp=${exp} (${new Date(exp * 1000).toISOString()})`);
}

main();
