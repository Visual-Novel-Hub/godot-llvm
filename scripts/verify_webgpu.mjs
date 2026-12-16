// Run against the exported tests/webgpu fixture with Node 22+ and Chrome.
import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { mkdtemp, readFile, rm } from 'node:fs/promises';
import { createServer } from 'node:http';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { setTimeout as sleep } from 'node:timers/promises';
import assert from 'node:assert/strict';

const [, , directory, method = 'mobile'] = process.argv;
if (!directory) throw Error('Usage: node scripts/verify_webgpu.mjs <export directory> [mobile|forward_plus] [--runtime] [--pacing]');
const chrome = process.env.CHROME || (process.platform === 'darwin'
  ? '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome' : 'google-chrome');
const server = createServer(async (req, res) => {
  try {
    const file = new URL(req.url, 'http://localhost').pathname.slice(1);
    if (!/^[\w.-]+$/.test(file)) throw Error('Invalid path');
    const data = await readFile(join(directory, file));
    res.writeHead(200, {
      'Content-Type': ({js: 'text/javascript', html: 'text/html', wasm: 'application/wasm'})[file.split('.').pop()] || 'application/octet-stream',
      'Cross-Origin-Opener-Policy': 'same-origin',
      'Cross-Origin-Embedder-Policy': 'require-corp',
    });
    res.end(data);
  } catch {
    res.writeHead(404).end();
  }
});
server.listen(0, '127.0.0.1');
await once(server, 'listening');

async function run(fallback) {
  const profile = await mkdtemp(join(tmpdir(), 'godot-webgpu-'));
  const child = spawn(chrome, ['--headless=new', '--no-first-run', '--disable-background-networking',
    '--remote-debugging-port=0', '--user-data-dir=' + profile, 'about:blank'], {stdio: 'ignore'});
  let ws;
  try {
    await once(child, 'spawn');
    let port;
    for (let attempt = 0; attempt < 100 && !port; attempt++) {
      await sleep(100);
      port = await readFile(join(profile, 'DevToolsActivePort'), 'utf8').then(s => s.split('\n')[0], () => '');
    }
    const pages = await (await fetch('http://127.0.0.1:' + port + '/json/list')).json();
    ws = new WebSocket(pages.find(p => p.type === 'page').webSocketDebuggerUrl);
    await once(ws, 'open');
    let id = 0;
    const pending = new Map();
    const errors = [];
    let rendered;
    ws.onmessage = ({ data }) => {
      const msg = JSON.parse(data);
      if (pending.has(msg.id)) {
        pending.get(msg.id)(msg);
        pending.delete(msg.id);
      }
      if (msg.method === 'Runtime.exceptionThrown') errors.push(msg.params.exceptionDetails.exception?.description);
      if (msg.method !== 'Runtime.consoleAPICalled') return;
      const line = msg.params.args.map(a => a.value ?? a.description).join(' ');
      if (line.includes('RENDERED ')) rendered = line;
      // Godot also routes warnings and their stack frames through stderr.
      if (msg.params.type === 'error' && !/^(WARNING:|\s+at:)/.test(line)) errors.push(line);
      if (errors.length < 8) console.log(line.slice(0, 900));
    };
    async function call(method, params = {}) {
      const reply = new Promise(resolve => pending.set(++id, resolve));
      ws.send(JSON.stringify({id, method, params}));
      const { result, error } = await reply;
      if (error) throw Error(error.message);
      return result;
    }
    await call('Runtime.enable');
    await call('Page.enable');
    // Keep animation frames active when the host display sleeps.
    await call('Emulation.setFocusEmulationEnabled', { enabled: true });
    // Adaptive resizing can hide an incorrectly sized first frame on the next tick.
    await call('Emulation.setDeviceMetricsOverride', {
      width: 456, height: 811, deviceScaleFactor: 2, mobile: true,
    });
    if (!fallback) await call('Page.addScriptToEvaluateOnNewDocument', {source: `
      const getTexture = GPUCanvasContext.prototype.getCurrentTexture;
      GPUCanvasContext.prototype.getCurrentTexture = function () {
        const texture = getTexture.call(this);
        globalThis.firstFrameSize ??= [texture.width, texture.height];
        if (globalThis.pacingProbe) pacingProbe.frames++;
        return texture;
      };
    `});
    const pacing = !fallback && process.argv.includes('--pacing');
    if (pacing) await call('Page.addScriptToEvaluateOnNewDocument', {source: `
      // Delay completion notifications, leaving actual GPU work untouched.
      // The single-threaded main loop must pause and return to the browser.
      const done = GPUQueue.prototype.onSubmittedWorkDone;
      let gate;
      globalThis.pacingProbe = {
        frames: 0,
        hold() {
          this.frames = 0;
          gate = new Promise(resolve => {
            this.release = () => { gate = undefined; resolve(); };
          });
        },
      };
      GPUQueue.prototype.onSubmittedWorkDone = function () {
        const pending = gate;
        const completion = done.call(this);
        return pending ? completion.then(() => pending) : completion;
      };
    `});
    if (fallback === 'missing' || fallback === 'rejected') await call('Page.addScriptToEvaluateOnNewDocument', {
      source: fallback === 'missing'
        ? "Object.defineProperty(navigator, 'gpu', {value: undefined})"
        : "GPUAdapter.prototype.requestDevice = () => Promise.reject(new Error('Device unavailable'))",
    });
    const query = fallback === 'limits' ? '?webgpu_profile=compact' : '';
    await call('Page.navigate', {url: 'http://127.0.0.1:' + server.address().port + '/index.html' + query});
    for (let i = 0; i < 600 && !rendered && !errors.length; i++) await sleep(100);
    await sleep(500);
    if (!fallback) {
      const { result } = await call('Runtime.evaluate', {
        expression: '[globalThis.godotWebGPUShaderStats, globalThis.firstFrameSize]', returnByValue: true,
      });
      const [{ baked, translated }, firstFrameSize] = result.value;
      console.log({ baked, translated, firstFrameSize });
      assert.deepEqual(firstFrameSize, [912, 1622], 'WebGPU must use the canvas size from the first frame');
      assert(process.argv.includes('--runtime') ? translated > 0 : baked > 0);
    }
    assert.deepEqual(errors.slice(0, 3), []);
    assert.equal(rendered, 'RENDERED ' + (fallback ? 'opengl3 gl_compatibility' : 'webgpu ' + method));
    if (pacing) {
      const { result } = await call('Runtime.evaluate', { awaitPromise: true, returnByValue: true, expression: `
        (async () => {
          const wait = ms => new Promise(resolve => setTimeout(resolve, ms));
          pacingProbe.hold();
          let paused;
          try {
            for (let i = 0; i < 100 && pacingProbe.frames < 5; i++) await wait(25);
            await wait(300);
            paused = pacingProbe.frames;
            await wait(250);
          } finally {
            pacingProbe.release();
          }
          const held = pacingProbe.frames;
          for (let i = 0; i < 100 && pacingProbe.frames <= held; i++) await wait(25);
          return [paused, held, pacingProbe.frames];
        })()` });
      const [paused, held, resumed] = result.value;
      assert.equal(held, paused, 'WebGPU kept drawing while completions were held');
      assert(held >= 5 && held <= 24, `Unexpected number of unacknowledged frames: ${held}`);
      assert(resumed > held, 'WebGPU did not resume after queue completion');
      assert.deepEqual(errors.slice(0, 3), []);
    }
    // Sample the composited frame. Readback from the game's canvas may be disabled.
    const { data } = await call('Page.captureScreenshot');
    const { result } = await call('Runtime.evaluate', {awaitPromise: true, returnByValue: true, expression: `
      (async () => {
        const image = new Image();
        image.src = 'data:image/png;base64,${data}';
        await image.decode();
        const c = new OffscreenCanvas(image.width, image.height).getContext('2d');
        c.drawImage(image, 0, 0);
        const pixel = (x, y) => Array.from(c.getImageData(x, y, 1, 1).data);
        return [pixel(20, 20), pixel(image.width / 2, image.height / 2)];
      })()`});
    const [overlay, cube] = result.value;
    console.log({overlay, cube});
    assert(overlay[1] > 180 && overlay[0] < 60 && overlay[2] < 60);
    assert(cube[0] > 180 && cube[1] < 60 && cube[2] < 60);
  } finally {
    ws?.close();
    if (child.exitCode === null && child.kill()) await once(child, 'exit');
    await rm(profile, {recursive: true, force: true, maxRetries: 3});
  }
}

try {
  await run(false);
  await run('missing');
  await run('rejected');
  await run('limits');
} finally {
  server.close();
}
