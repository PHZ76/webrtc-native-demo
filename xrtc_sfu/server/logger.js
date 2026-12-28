// 服务端持久化日志：每条带本地时间（含时区偏移），同时写控制台与文件。
// 文件默认 server/logs/sfu.log（可用环境变量 SFU_LOG_FILE 覆盖，=off 关闭文件写入）。
// 部署脚本每次更新会删除旧 xrtc_sfu 目录（含 logs/），因此每次部署日志自动清空。
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const DEFAULT_LOG_FILE = path.join(__dirname, 'logs', 'sfu.log');
const envFile = process.env.SFU_LOG_FILE;
const LOG_FILE = envFile === 'off' ? null : (envFile || DEFAULT_LOG_FILE);
// 单日志文件大小上限（默认 20 MB），超限轮转到 .1 备份，防止长期运行打满磁盘。
const MAX_LOG_BYTES = Math.max(
  1024 * 1024,
  Number(process.env.SFU_LOG_MAX_BYTES) || 20 * 1024 * 1024,
);

let dirReady = false;
let lastDirError = null;
let approxLogBytes = -1;

function pad(n, width = 2) {
  return String(Math.abs(n)).padStart(width, '0');
}

// 本地时间 + 时区偏移，如 2026-12-15 15:54:42.123+08:00，便于与浏览器日志对照。
function localTimestamp(date = new Date()) {
  const offsetMin = -date.getTimezoneOffset();
  const sign = offsetMin >= 0 ? '+' : '-';
  const hh = pad(Math.floor(Math.abs(offsetMin) / 60));
  const mm = pad(Math.abs(offsetMin) % 60);
  return `${date.getFullYear()}-${pad(date.getMonth() + 1)}-${pad(date.getDate())} `
    + `${pad(date.getHours())}:${pad(date.getMinutes())}:${pad(date.getSeconds())}`
    + `.${pad(date.getMilliseconds(), 3)}${sign}${hh}${mm}`;
}

function formatArg(arg) {
  if (typeof arg === 'string') {
    return arg;
  }
  if (arg instanceof Error) {
    return arg.stack || arg.message;
  }
  try {
    return JSON.stringify(arg);
  } catch {
    return String(arg);
  }
}

function ensureDir() {
  if (dirReady || !LOG_FILE) {
    return;
  }
  try {
    fs.mkdirSync(path.dirname(LOG_FILE), { recursive: true });
    dirReady = true;
  } catch (err) {
    if (lastDirError !== err.message) {
      lastDirError = err.message;
      process.stderr.write(`[logger] 创建日志目录失败 ${path.dirname(LOG_FILE)}: ${err.message}\n`);
    }
  }
}

function maybeRotate(nextLineBytes) {
  if (approxLogBytes < 0) {
    try {
      approxLogBytes = fs.statSync(LOG_FILE).size;
    } catch {
      approxLogBytes = 0;
    }
  }
  if (approxLogBytes + nextLineBytes <= MAX_LOG_BYTES) {
    return;
  }
  try {
    fs.renameSync(LOG_FILE, `${LOG_FILE}.1`);
    approxLogBytes = 0;
  } catch {
    // 轮转失败不阻断写入，重置计数避免每条日志都重试 rename。
    approxLogBytes = 0;
  }
}

function write(level, args) {
  const line = `${localTimestamp()} [${level}] ${args.map(formatArg).join(' ')}\n`;
  if (level === 'ERROR' || level === 'WARN') {
    process.stderr.write(line);
  } else {
    process.stdout.write(line);
  }
  if (!LOG_FILE) {
    return;
  }
  ensureDir();
  if (!dirReady) {
    return;
  }
  try {
    const byteLen = Buffer.byteLength(line);
    maybeRotate(byteLen);
    // 追加同步写：日志量低，且保证进程崩溃前最后几条不丢。
    fs.appendFileSync(LOG_FILE, line);
    approxLogBytes += byteLen;
  } catch (err) {
    dirReady = false;
    approxLogBytes = -1;
    process.stderr.write(`[logger] 写日志文件失败 ${LOG_FILE}: ${err.message}\n`);
  }
}

export const logger = {
  file: LOG_FILE,
  info: (...args) => write('INFO', args),
  warn: (...args) => write('WARN', args),
  error: (...args) => write('ERROR', args),
};
