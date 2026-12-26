// Player of black-hole.md. One build runs at a time so that they never share the GPU.
(() => {
  const root = document.querySelector('.orbit-player');
  if (!root) return;
  const names = { webgpu: 'godot-llvm, WebGPU', webgl: 'Godot 4.8, WebGL 2' };
  const screen = root.querySelector('.screen');
  const status = root.querySelector('[role="status"]');
  const rows = root.querySelector('tbody');
  const compare = root.querySelector('[data-compare]');
  const picks = [...root.querySelectorAll('[data-build]')];
  const wait = ms => new Promise(done => setTimeout(done, ms));
  let current = '';

  function start(build, extra) {
    const quality = root.querySelector('[name="quality"]').value;
    const bodies = root.querySelector('[name="bodies"]').value;
    const frame = document.createElement('iframe');
    frame.title = 'Gargantua Orbit, ' + names[build];
    frame.allow = 'fullscreen; autoplay';
    frame.src = `play/${build}/index.html?quality=${quality}&bodies=${bodies}${extra}`;
    frame.addEventListener('load', () => frame.contentWindow.focus());
    screen.replaceChildren(frame);
    current = build;
    for (const pick of picks) pick.setAttribute('aria-pressed', String(pick.dataset.build === build));
    return frame;
  }

  function play(build) {
    start(build, '');
    status.textContent = `Running ${names[build]}. The first start downloads the engine.`;
  }

  async function measure() {
    for (const control of [compare, ...picks]) control.disabled = true;
    rows.replaceChildren();
    rows.closest('table').hidden = false;
    try {
      for (const build of ['webgl', 'webgpu']) {
        status.textContent = `Measuring ${names[build]}. Keep this tab visible.`;
        const frame = start(build, '&bench');
        let result;
        for (let i = 0; i < 480 && !result; i++) {
          await wait(250);
          result = frame.contentWindow?.blackHoleResult;
        }
        const row = rows.insertRow();
        const cells = result
          ? [names[build], result.driver, result.fps.toFixed(1), result.median_ms.toFixed(1), result.script_ms.toFixed(1), `${result.width} × ${result.height}`]
          : [names[build], 'no result', '', '', '', ''];
        for (const text of cells) row.insertCell().textContent = text;
      }
      status.textContent = 'Done. If both builds reach the refresh rate of your display, raise the quality. Choose 10,000 bodies to compare script speed.';
    } finally {
      for (const control of [compare, ...picks]) control.disabled = false;
    }
  }

  for (const pick of picks) pick.addEventListener('click', () => play(pick.dataset.build));
  for (const select of root.querySelectorAll('select')) select.addEventListener('change', () => current && !compare.disabled && play(current));
  compare.addEventListener('click', measure);
  if (!navigator.gpu) status.textContent = 'This browser does not offer WebGPU, so both builds use WebGL 2.';
})();
