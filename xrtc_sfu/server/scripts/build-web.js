// 把 web/src 下的 ES module 用 esbuild 打成浏览器可直接引用的 IIFE 单文件，
// 输出到 web/ 目录（与 index.html / self-test.html 同级），不引入 node_modules 运行时。
import { build } from 'esbuild';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const webRoot = path.resolve(__dirname, '..', '..', 'web');
const srcDir = path.join(webRoot, 'src');
// web 源码在 server 之外，node 解析默认找不到 server/node_modules，显式补充。
const nodeModules = path.resolve(__dirname, '..', 'node_modules');

const common = {
  bundle: true,
  format: 'iife',
  platform: 'browser',
  target: ['es2020'],
  sourcemap: true,
  logLevel: 'info',
  nodePaths: [nodeModules],
};

await build({
  ...common,
  entryPoints: [path.join(srcDir, 'main.js')],
  outfile: path.join(webRoot, 'app.bundle.js'),
});

await build({
  ...common,
  entryPoints: [path.join(srcDir, 'self-test.js')],
  outfile: path.join(webRoot, 'selftest.bundle.js'),
});

console.log('[build-web] bundles written to', webRoot);
