// Measure exported Web builds in Chrome: node measure_web.mjs name=directory ... [--rounds=N] [--query=...] [--shot=DIR]
// The display does not cap the frame rate. Builds alternate within each round. Needs Node 22+.
import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { createServer } from 'node:http';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { setTimeout as sleep } from 'node:timers/promises';

const args = process.argv.slice(2);
const option = (name, fallback) => args.find(a => a.startsWith(`--${name}=`))?.slice(name.length + 3) ?? fallback;
const builds = Object.fromEntries(args.filter(a => !a.startsWith('--')).map(a => a.split(/=(.*)/).slice(0, 2)));
const rounds = Number(option('rounds', '1'));
const query = option('query', 'quality=medium&height=720');
const shots = option('shot', '');
const [width, height] = option('size', '1280x720').split('x').map(Number);
const chrome = process.env.CHROME || (process.platform === 'darwin'
  ? '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome' : 'google-chrome');
const types = { js: 'text/javascript', html: 'text/html', wasm: 'application/wasm', png: 'image/png' };

const server = createServer(async (req, res) => {
  try {
    const [, build, file] = new URL(req.url, 'http://localhost').pathname.split('/');
    if (!Object.hasOwn(builds, build) || !/^[\w.-]+$/.test(file)) throw Error('Invalid path');
    const data = await readFile(join(builds[build], file));
    res.writeHead(200, { 'Content-Type': types[file.split('.').pop()] || 'application/octet-stream' }).end(data);
  } catch {
    res.writeHead(404).end();
  }
});
server.listen(0, '127.0.0.1');
await once(server, 'listening');

async function run(build, round) {
  const profile = await mkdtemp(join(tmpdir(), 'black-hole-'));
  const child = spawn(chrome, ['--no-first-run', '--no-default-browser-check', '--disable-background-networking',
    '--disable-frame-rate-limit', '--disable-gpu-vsync', '--force-device-scale-factor=1',
    `--window-size=${width},${height + 140}`, '--remote-debugging-port=0', '--user-data-dir=' + profile, 'about:blank'],
  { stdio: 'ignore' });
  let ws;
  try {
    let port;
    for (let i = 0; i < 100 && !port; i++) {
      await sleep(100);
      port = await readFile(join(profile, 'DevToolsActivePort'), 'utf8').then(s => s.split('\n')[0], () => '');
    }
    const pages = await (await fetch(`http://127.0.0.1:${port}/json/list`)).json();
    ws = new WebSocket(pages.find(p => p.type === 'page').webSocketDebuggerUrl);
    await once(ws, 'open');
    let id = 0;
    const pending = new Map();
    const lines = [];
    ws.onmessage = ({ data }) => {
      const msg = JSON.parse(data);
      pending.get(msg.id)?.(msg);
      pending.delete(msg.id);
      if (msg.method === 'Runtime.exceptionThrown') lines.push(msg.params.exceptionDetails.exception?.description);
      if (msg.method === 'Runtime.consoleAPICalled') lines.push(msg.params.args.map(a => a.value ?? a.description).join(' '));
    };
    const send = (method, params = {}) => new Promise(done => {
      pending.set(++id, done);
      ws.send(JSON.stringify({ id, method, params }));
    });
    await send('Runtime.enable');
    await send('Emulation.setDeviceMetricsOverride', { width, height, deviceScaleFactor: 1, mobile: false });
    const started = Date.now();
    await send('Page.navigate', { url: `http://127.0.0.1:${server.address().port}/${build}/index.html?bench&${query}` });
    let value;
    while (!value && Date.now() - started < 90000) {
      await sleep(250);
      const reply = await send('Runtime.evaluate', { expression: 'window.blackHoleResult && JSON.stringify(window.blackHoleResult)' });
      value = reply.result?.result?.value;
    }
    if (shots) {
      const shot = await send('Page.captureScreenshot');
      await writeFile(join(shots, `${build}-${round}.png`), Buffer.from(shot.result.data, 'base64'));
    }
    if (!value) throw Error(`${build} gave no result:\n${lines.slice(-20).join('\n')}`);
    const errors = lines.filter(l => /error/i.test(l));
    if (errors.length) console.error(build, errors.slice(0, 5));
    return JSON.parse(value);
  } finally {
    ws?.close();
    child.kill();
    await once(child, 'exit');
    await sleep(300);
    await rm(profile, { recursive: true, force: true, maxRetries: 5 });
  }
}

for (let round = 0; round < rounds; round++) {
  const order = Object.keys(builds);
  if (round % 2) order.reverse();
  for (const build of order) console.log(JSON.stringify({ round, build, ...await run(build, round) }));
}
server.close();
