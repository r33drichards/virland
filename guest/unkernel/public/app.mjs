import { pointerInput } from './pointer.mjs';

const $ = selector => document.querySelector(selector);
const main = $('main'), tasks = $('#tasks'), menu = $('#launcher');
const solo = location.pathname.match(/^\/windows\/(h?c\d+s\d+)$/)?.[1];
const apple = /Mac|iPhone|iPad/.test(navigator.platform);
const windows = new Map(), canvases = new Map();
let ws, active, top = 0, reconnect = 500, reconnectTimer, noticeTimer, resizeTimer;
let manualCopy;
document.body.classList.toggle('solo', !!solo);

function send(type, fields) {
  if (ws?.readyState === WebSocket.OPEN) ws.send(JSON.stringify({ type, ...fields }));
}

function subscribe() {
  if (document.hidden) send('pause');
  else send('subscribe', { window: solo ?? null, hidden: [...windows.values()].filter(w => w.el.hidden).map(w => w.id) });
}

function notice(message, back = false) {
  manualCopy = undefined;
  clearTimeout(noticeTimer);
  $('#notice').hidden = !message;
  $('#notice span').textContent = message ?? '';
  $('#notice a').hidden = !back;
}

function warn(message, duration = 3000) {
  notice(message);
  noticeTimer = setTimeout(() => notice(), duration);
}

// The guest replies asynchronously. If the browser needs a fresh user
// gesture, let the next native Copy event carry this selection instead.
async function copySelection(win, text) {
  try {
    await navigator.clipboard.writeText(text);
  } catch {
    if (!win || win !== active || !document.hasFocus()) return;
    warn(`Press ${apple ? '⌘C' : 'Ctrl+C'} again to copy the selected text.`, 6000);
    manualCopy = { win, text };
  }
}

function resetInput() {
  for (const win of windows.values()) win.resetPointer();
  if (manualCopy) notice();
}

function disconnect() {
  resetInput();
  clearTimeout(reconnectTimer);
  ws.onclose = null;
  ws.close();
}

function connect() {
  ws = new WebSocket('ws://' + location.host + '/ws');
  ws.binaryType = 'arraybuffer';
  ws.onopen = () => {
    reconnect = 500;
    document.body.classList.add('online');
    subscribe();
  };
  ws.onmessage = ({ data }) => {
    if (typeof data !== 'string') return paint(data);
    const message = JSON.parse(data);
    if (message.type === 'scene') update(message);
    if (message.type === 'error') warn(message.message);
    if (message.type === 'clipboard' && document.hasFocus()) {
      void copySelection(active, message.text);
    }
  };
  ws.onclose = () => {
    resetInput();
    document.body.classList.remove('online');
    notice('Reconnecting…');
    reconnectTimer = setTimeout(connect, reconnect);
    reconnect = Math.min(reconnect * 2, 10000);
  };
}

const decoder = new TextDecoder();
function paint(buffer) {
  const length = new DataView(buffer).getUint32(0, true);
  const { id, width, height, damage } = JSON.parse(decoder.decode(new Uint8Array(buffer, 4, length)));
  const canvas = canvases.get(id);
  if (!canvas) return;
  if (canvas.width !== width) canvas.width = width;
  if (canvas.height !== height) canvas.height = height;
  const ctx = canvas.getContext('2d');
  let offset = length + 4;
  for (let i = 0; i < damage.length; i += 4) {
    const x = damage[i], y = damage[i + 1], w = damage[i + 2], h = damage[i + 3];
    if (!w || !h) continue;
    const pixels = new Uint8ClampedArray(buffer, offset, w * h * 4);
    ctx.putImageData(new ImageData(pixels, w, h), x, y);
    offset += pixels.length;
  }
}

function foreground(win, focus = true) {
  if (win.el.hidden) {
    win.el.hidden = false;
    win.task.classList.remove('minimized');
    send('show', { window: win.id });
    layout(win);
  }
  if (active !== win) {
    active?.el.classList.remove('active');
    active?.task.classList.remove('active');
    active = win;
    win.el.classList.add('active');
    win.task.classList.add('active');
    win.el.style.zIndex = ++top;
  }
  if (focus) send('focus', { window: win.id });
}

function minimize(win) {
  win.el.hidden = true;
  win.task.classList.add('minimized');
  send('hide', { window: win.id });
  if (active !== win) return;
  win.task.classList.remove('active');
  active = undefined;
  const next = [...windows.values()].filter(w => !w.el.hidden).sort((a, b) => b.el.style.zIndex - a.el.style.zIndex)[0];
  if (next) foreground(next);
}

function layout(win) {
  const { el, scene, box, data } = win;
  const W = main.clientWidth, H = main.clientHeight;
  const width = win.max ? W : Math.min(box.width, W);
  const height = win.max ? H : Math.min(H, win.bar + Math.round((box.height - win.bar) * width / box.width));
  const x = win.max ? 0 : Math.max(0, Math.min(box.x, W - width));
  const y = win.max ? 0 : Math.max(0, Math.min(box.y, H - height));
  Object.assign(el.style, { left: x + 'px', top: y + 'px', width: width + 'px', height: height + 'px' });
  // Match the actual committed size, including apps that resize in cells
  // or cannot fit the requested size. Keep the input transform identical.
  const cw = win.content.clientWidth, ch = win.content.clientHeight;
  const scale = Math.min(cw / data.width, ch / data.height);
  Object.assign(scene.style, {
    width: data.width + 'px', height: data.height + 'px', transform: 'scale(' + scale + ')',
    left: (cw - data.width * scale) / 2 + 'px', top: (ch - data.height * scale) / 2 + 'px',
  });
}

function resize(win) {
  const width = Math.min(3000, win.content.clientWidth);
  const height = Math.min(3000, win.content.clientHeight);
  if (width && height) send('resize', { window: win.id, width, height });
}

function maximize(win) {
  win.max = !win.max;
  win.el.classList.toggle('maximized', win.max);
  const control = win.el.querySelector('.max');
  control.title = win.max ? 'Restore' : 'Maximize';
  control.setAttribute('aria-label', control.title);
  control.querySelector('use').setAttribute('href', win.max ? '#restore' : '#max');
  layout(win);
  resize(win);
}

function drag(win, handle, resizing) {
  handle.onpointerdown = e => {
    if (win.max || e.button || e.target.closest('button, a')) return;
    const { offsetLeft: x, offsetTop: y, offsetWidth: width, offsetHeight: height } = win.el;
    handle.setPointerCapture(e.pointerId);
    handle.onpointermove = ev => {
      const dx = ev.clientX - e.clientX, dy = ev.clientY - e.clientY;
      if (resizing) {
        win.box.width = Math.min(main.clientWidth - x, Math.max(240, width + dx));
        win.box.height = Math.min(main.clientHeight - y, Math.max(120, height + dy));
      } else {
        win.box.x = x + dx;
        win.box.y = y + dy;
      }
      layout(win);
    };
    handle.onlostpointercapture = () => {
      handle.onpointermove = null;
      if (resizing) resize(win);
    };
  };
}

function createWindow(data) {
  const { id } = data;
  const el = $('#frame').content.firstElementChild.cloneNode(true);
  const task = document.createElement('button');
  task.append(el.querySelector('.app-icon').cloneNode(true), document.createElement('span'));
  const bar = parseFloat(getComputedStyle(main).getPropertyValue('--bar'));
  const scale = Math.min(1, (main.clientWidth - 20) / data.width, (main.clientHeight - bar - 20) / data.height);
  const width = Math.max(240, Math.round(data.width * scale));
  const height = Math.max(1, Math.round(data.height * scale)) + bar;
  const right = windows.size % 2;
  const shift = Math.floor(windows.size / 2) % 5 * 32;
  const win = {
    id, el, task, data, bar, max: !!solo, scene: el.querySelector('.scene'), content: el.querySelector('.content'),
    box: { width, height, x: Math.round((main.clientWidth - width) * (right ? .8 : .24)) + shift,
      y: Math.round((main.clientHeight - height) * (right ? .64 : .28)) + shift },
  };
  el.dataset.window = id;
  el.querySelector('.pop').href = '/windows/' + id;
  el.querySelector('.close').onclick = () => send('close', { window: id });
  el.querySelector('.min').onclick = () => minimize(win);
  el.querySelector('.max').onclick = () => maximize(win);
  const title = el.querySelector('.titlebar');
  title.ondblclick = e => { if (!e.target.closest('button, a')) maximize(win); };
  drag(win, title, false);
  drag(win, el.querySelector('.grip'), true);
  el.addEventListener('pointerdown', e => {
    if (!win.content.contains(e.target) && !e.target.closest('button, a')) foreground(win);
  }, true);
  win.resetPointer = pointerInput(win, foreground, send);
  task.onclick = () => active === win ? minimize(win) : foreground(win);
  windows.set(id, win);
  tasks.append(task);
  main.append(el);
  return win;
}

function update({ name, windows: list }) {
  $('#instance').textContent = name;
  document.title = (solo ? list[0]?.title || 'Window closed' : name) + ' · Virland';
  // A compositor can reuse a surface ID later. A tab whose application
  // has exited must not silently attach to a different window.
  if (solo && windows.size && !list.length) disconnect();
  const ids = new Set(list.map(w => w.id));
  for (const [id, win] of windows) {
    if (ids.has(id)) continue;
    win.el.remove();
    win.task.remove();
    windows.delete(id);
    if (active === win) active = undefined;
  }
  const layers = new Set();
  for (const data of list) {
    const fresh = !windows.has(data.id);
    const win = windows.get(data.id) ?? createWindow(data);
    const { el, task, scene } = win;
    const focusChanged = fresh || !win.data.focused;
    win.data = data;
    const title = data.title || data.appId || 'Linux app';
    const icon = /foot/i.test(data.appId) ? '#terminal' : /chrom/i.test(data.appId) ? '#browser' : '#generic';
    el.setAttribute('aria-label', title);
    el.querySelector('.caption').textContent = task.title = task.querySelector('span').textContent = title;
    el.querySelector('.app-icon use').setAttribute('href', icon);
    task.querySelector('use').setAttribute('href', icon);
    for (const layer of data.layers) {
      layers.add(layer.id);
      const canvas = canvases.get(layer.id) ?? document.createElement('canvas');
      canvases.set(layer.id, canvas);
      Object.assign(canvas.style, { left: layer.x + 'px', top: layer.y + 'px',
        width: layer.width + 'px', height: layer.height + 'px' });
      scene.append(canvas);
    }
    const pointer = scene.querySelector('.pointer');
    pointer.toggleAttribute('hidden', !data.pointer);
    if (data.pointer) Object.assign(pointer.style, { left: data.pointer.x + 'px', top: data.pointer.y + 'px' });
    if (!el.hidden) {
      layout(win);
      if (!active || (data.focused && focusChanged)) foreground(win, false);
      if (fresh && solo) resize(win);
    }
  }
  for (const [id, canvas] of canvases) {
    if (!layers.has(id)) {
      canvas.remove();
      canvases.delete(id);
    }
  }
  // Keep a pending Copy through unrelated scene changes such as title updates.
  if (!manualCopy || manualCopy.win !== active) {
    notice(solo && !list.length ? 'This window is no longer open.' : '', !!solo);
  }
}

function resizeAll() {
  clearTimeout(resizeTimer);
  for (const win of windows.values()) if (!win.el.hidden) layout(win);
  resizeTimer = setTimeout(() => {
    for (const win of windows.values()) if (win.max && !win.el.hidden) resize(win);
  }, 100);
}
window.addEventListener('resize', resizeAll);
window.addEventListener('blur', () => {
  resetInput();
  send('blur');
});
document.addEventListener('visibilitychange', () => {
  if (document.hidden) resetInput();
  subscribe();
  if (!document.hidden && solo) resizeAll();
});
window.addEventListener('pagehide', disconnect);
window.addEventListener('pageshow', e => { if (e.persisted) connect(); });

for (const button of document.querySelectorAll('[data-launch]')) {
  button.onclick = () => {
    menu.open = false;
    send('launch', { app: button.dataset.launch });
  };
}
document.addEventListener('pointerdown', e => {
  if (manualCopy) notice();
  if (!menu.contains(e.target)) {
    menu.open = false;
    document.activeElement.blur();
  }
});
$('#fullscreen').onclick = () => document.fullscreenElement ? document.exitFullscreen() : document.documentElement.requestFullscreen();
document.onfullscreenchange = () => {
  const button = $('#fullscreen');
  button.title = document.fullscreenElement ? 'Exit fullscreen' : 'Enter fullscreen';
  button.setAttribute('aria-label', button.title);
  button.querySelector('use').setAttribute('href', document.fullscreenElement ? '#collapse' : '#expand');
};
if (!document.fullscreenEnabled) $('#fullscreen').hidden = true;

document.onkeydown = document.onkeyup = e => {
  if (menu.open || !active) {
    if (e.key === 'Escape') menu.open = false;
    return;
  }
  if (e.target.closest('a, button, summary')?.matches(':focus-visible') && ['Enter', 'Space', 'Tab'].includes(e.code)) return;
  if (e.isComposing || !e.code) return;
  const terminal = active.data.appId === 'foot';
  if (manualCopy && e.type === 'keydown' && !e.repeat && !/^(Control|Shift|Alt|Meta)/.test(e.code)) {
    if (manualCopy.win === active && e.code === 'KeyC' && (apple ? e.metaKey : e.ctrlKey)) return;
    notice();
  }
  if ((apple && e.metaKey) || (e.ctrlKey && (!terminal || e.shiftKey))) {
    if (e.code === 'KeyV') return; // let the browser deliver a paste event
    if (e.code === 'KeyC') {
      e.preventDefault();
      if (e.type === 'keydown' && !e.repeat) send('copy', { window: active.id });
      return;
    }
  }
  // Browsers on macOS can omit keyup for letters held with Command.
  if (apple && (e.metaKey || e.code.startsWith('Meta'))) return;
  e.preventDefault();
  if (e.repeat) return;
  send('key', { window: active.id, code: e.code, down: e.type === 'keydown' });
};
document.oncopy = e => {
  if (!e.isTrusted || !manualCopy || manualCopy.win !== active || !e.clipboardData) return;
  e.preventDefault();
  e.clipboardData.setData('text/plain', manualCopy.text);
  notice();
};
document.onpaste = e => {
  if (!active || menu.open) return;
  e.preventDefault();
  const text = e.clipboardData.getData('text/plain');
  if (new TextEncoder().encode(JSON.stringify(text)).length > 64000) warn('Paste fewer than 64 KB at once.');
  else if (text) send('paste', { window: active.id, text });
};

function tick() {
  $('time').textContent = new Date().toLocaleString(undefined, {
    weekday: 'short', month: 'short', day: 'numeric', hour: '2-digit', minute: '2-digit',
  });
}
tick();
setInterval(tick, 10000);
connect();
