import { ROLE_POPUP, ROLE_SUBSURFACE, ROLE_TOPLEVEL, stackOrder } from 'wland/engine';

const maxBuffered = 4 * 1024 * 1024;
const validSize = n => Number.isInteger(n) && n > 0 && n <= 3000;
const windowId = /^h?c\d+s\d+$/;
const roles = new Set([ROLE_TOPLEVEL, ROLE_SUBSURFACE, ROLE_POPUP]);

// Binary messages carry one surface update. Damage is in buffer pixels, with
// tightly packed RGBA rectangles in the same order as the header. A commit's
// pixels are only borrowed for the duration of wland's onEvent callback.
function packet(id, { width, height }, damage, pixels) {
  const header = Buffer.from(JSON.stringify({ id, width, height, damage }));
  const data = Buffer.allocUnsafe(4 + header.length + pixels.length);
  data.writeUInt32LE(header.length);
  data.set(header, 4);
  data.set(pixels, 4 + header.length);
  return data;
}

// Keep the one headless viewer in charge of the seat, compositor replay and
// automation. Web clients subscribe to its existing scene, never to vsock.
export function createWebStream({ name, displays, findWindow, launch, setPointer, getPointer }) {
  const clients = new Set();
  const surfaces = new Map();
  const desktopSizes = new Map();
  let scheduled, retry, revision = 0, owner;

  function changed() {
    if (!scheduled && [...clients].some(client => client.active)) scheduled = setImmediate(flush);
  }

  function event({ prefix, desktop }, ev) {
    const id = prefix + 'c' + ev.conn + 's' + ev.surface;
    switch (ev.type) {
      case 'selection': {
        // Only forward a selection made in response to this tab's Copy.
        const client = owner;
        const request = client?.copy;
        if (!request || client.desktop !== desktop || request.until <= Date.now() ||
            !ev.conn || !ev.mimes.length || ev.conn !== findWindow(client.target)?.window.conn) return;
        request.until = 0;
        void desktop.readClipboard({ timeout: 2000, maxBytes: 64 * 1024 }).then(text => {
          // Switching windows or copying again invalidates the in-flight read.
          if (text && client.copy === request && client.ws.readyState === 1) {
            client.ws.send(JSON.stringify({ type: 'clipboard', text }));
          }
        }, () => {});
        return;
      }
      case 'close':
      case 'disconnect': {
        const start = ev.type === 'close' ? prefix + 'c' : prefix + 'c' + ev.conn + 's';
        for (const key of surfaces.keys()) if (key.startsWith(start)) surfaces.delete(key);
        break;
      }
      case 'destroy':
        surfaces.delete(id);
        break;
      case 'commit':
      case 'surface':
      case 'position': {
        // Headless.surfaces() omits parent and z. Retain them for stackOrder,
        // including for a viewer that arrives after the app opened its menu.
        const state = surfaces.get(id) ?? {};
        surfaces.set(id, state);
        if (ev.parent !== undefined) state.parent = ev.parent;
        if (ev.z !== undefined) state.z = ev.z;
        if (ev.type !== 'commit') break;
        state.previous = state.revision;
        state.revision = ++revision;
        state.delta = null;
        if (!roles.has(ev.role) || ev.format !== 'rgba' || !validSize(ev.width) || !validSize(ev.height)) break;
        for (const client of clients) {
          if (client.active && client.sent.has(id) && client.sent.get(id) === state.previous &&
              client.ws.bufferedAmount < maxBuffered) {
            state.delta = packet(id, ev, [...ev.damage], ev.pixels);
            break;
          }
        }
        break;
      }
      default: return;
    }
    changed();
  }

  function scene() {
    const windows = [], sources = new Map();
    for (const { desktop, prefix } of displays.values()) {
      const groups = new Map();
      for (const [seq, s] of desktop.surfaces().entries()) {
        if (!roles.has(s.role) || !validSize(s.width) || !validSize(s.height)) continue;
        const id = prefix + s.key;
        const state = surfaces.get(id) ?? {};
        const root = prefix + 'c' + s.conn + 's' + s.root;
        if (!groups.has(root)) groups.set(root, []);
        groups.get(root).push({ ...s, id, seq, parent: state.parent, z: state.z });
        sources.set(id, { desktop, s, state, version: state.revision ?? s.commits ?? 0 });
      }
      for (const win of desktop.windows()) {
        const id = prefix + win.key;
        const group = groups.get(id);
        if (!group?.some(s => s.surface === win.surface)) continue;
        const layers = stackOrder(group, win.surface).map(s => ({
          id: s.id, x: s.x + win.originX - win.x, y: s.y + win.originY - win.y,
          width: s.logicalWidth, height: s.logicalHeight,
        }));
        const { title, appId, focused, width, height } = win;
        windows.push({ id, title, appId, focused, width, height, layers, pointer: getPointer?.(id) });
      }
    }
    return { windows, sources };
  }

  function flush() {
    scheduled = undefined;
    const { windows, sources } = scene();
    for (const id of desktopSizes.keys()) if (!sources.has(id)) desktopSizes.delete(id);
    for (const client of clients) {
      const { ws } = client;
      if (!client.active || ws.readyState !== 1) continue;
      const visible = windows.filter(w => !client.window || w.id === client.window);
      for (const id of client.hidden) if (!sources.has(id)) client.hidden.delete(id);
      if (client === owner && !visible.some(w => w.id === client.target)) release(client);
      const info = JSON.stringify({ type: 'scene', name, windows: visible });
      if (ws.bufferedAmount < maxBuffered && info !== client.scene) {
        ws.send(info);
        client.scene = info;
      }
      const ids = new Set(visible.flatMap(w => client.hidden.has(w.id) ? [] : w.layers.map(layer => layer.id)));
      for (const id of client.sent.keys()) if (!ids.has(id)) client.sent.delete(id);
      // Keep unfinished surfaces ahead of the next update from a busy app.
      // One compressed send can fill the entire queue on a large display.
      for (const id of client.pending) if (!ids.has(id)) client.pending.delete(id);
      for (const id of ids) {
        if (client.sent.get(id) !== sources.get(id).version) client.pending.add(id);
      }
      for (const id of client.pending) {
        if (ws.bufferedAmount >= maxBuffered) break;
        client.pending.delete(id);
        const source = sources.get(id);
        const { s, desktop, state, version } = source;
        // A late join, multiple commits in one tick, or a slow socket can
        // miss a base. Repair just that surface from the current scene.
        let update = client.sent.get(id) === state.previous && state.delta;
        if (!update) {
          if (!source.full) {
            const image = desktop.surfacePixels(s.conn, s.surface);
            if (!image) continue;
            source.full = packet(id, image, [0, 0, image.width, image.height], image.data);
          }
          update = source.full;
        }
        ws.send(update);
        client.sent.set(id, version);
      }
      if (ws.bufferedAmount >= maxBuffered && !retry) {
        retry = setTimeout(() => { retry = undefined; changed(); }, 32);
      }
    }
    for (const state of surfaces.values()) state.delta = null;
  }

  function release(client) {
    if (owner !== client) return;
    client.copy = undefined;
    const { desktop, keys, buttons } = client;
    for (const key of [...keys].reverse()) desktop.keyUp(key);
    for (const button of buttons) desktop.pointerUp(button);
    keys.clear();
    buttons.clear();
    desktop.pointerMove(-1, -1);
    owner = undefined;
  }

  const popped = id => [...clients].some(c => c.active && c.window === id);

  function pause(client) {
    release(client);
    client.active = false;
    const id = client.window;
    if (!desktopSizes.has(id) || popped(id)) return;
    const { width, height } = desktopSizes.get(id);
    desktopSizes.delete(id);
    const route = findWindow(id);
    if (route) route.display.desktop.resize(route.window, width, height);
  }

  function receive(client, msg) {
    if (msg.type === 'subscribe') {
      if (msg.window !== null && (typeof msg.window !== 'string' || !windowId.test(msg.window))) return;
      if (client.window !== msg.window) pause(client);
      client.active = true;
      client.window = msg.window;
      client.hidden = new Set(!msg.window && Array.isArray(msg.hidden) ? msg.hidden : []);
      client.scene = undefined;
      client.sent.clear();
      changed();
      return;
    }
    if (msg.type === 'pause') return pause(client);
    if (msg.type === 'blur') return release(client);
    if (!client.active) return;
    if (msg.type === 'launch' && !client.window && ['foot', 'chromium'].includes(msg.app)) {
      void launch(msg.app).catch(() => {
        if (client.ws.readyState === 1) client.ws.send(JSON.stringify({ type: 'error', message: 'Could not start the application.' }));
      });
      return;
    }
    const id = msg.window;
    if (typeof id !== 'string' || (client.window && client.window !== id)) return;
    const route = findWindow(id);
    if (!route) return;
    const { display: { desktop }, window: win } = route;
    if (msg.type === 'hide' || msg.type === 'show') {
      if (client.window) return;
      if (msg.type === 'hide') {
        if (client.target === id) release(client);
        client.hidden.add(id);
      } else client.hidden.delete(id);
      changed();
      return;
    }
    if (client.hidden.has(id)) return;
    if (msg.type === 'resize') {
      // The standalone view owns resolution while visible. The desktop
      // scales its local view, so the two tabs cannot resize each other.
      const { width, height } = msg;
      if (!validSize(width) || !validSize(height)) return;
      if (!client.window && popped(id)) {
        desktopSizes.set(id, { width, height });
        return;
      }
      if (client.window && !desktopSizes.has(id)) desktopSizes.set(id, { width: win.width, height: win.height });
      desktop.resize(win, width, height);
      return;
    }
    if (msg.type === 'close') return desktop.close(win.key);
    if (msg.type === 'leave') {
      if (owner === client && !client.buttons.size) desktop.pointerMove(-1, -1);
      return;
    }

    if (!['key', 'button', 'focus', 'move', 'scroll', 'copy', 'paste'].includes(msg.type)) return;
    const { code, down, x, y } = msg;
    if (msg.type === 'key' || msg.type === 'button') {
      if (typeof down !== 'boolean') return;
      if (msg.type === 'key' ? typeof code !== 'string' || !/^[A-Za-z0-9]{1,32}$/.test(code)
        : ![272, 273, 274].includes(code)) return;
      if (!down && (owner !== client || client.target !== id)) return;
    }
    const point = ['move', 'button', 'scroll'].includes(msg.type);
    if (point && (!Number.isFinite(x) || !Number.isFinite(y) || Math.abs(x) > 10000 || Math.abs(y) > 10000)) return;
    if (msg.type === 'move' && owner &&
        (owner !== client || (owner.target !== id && (owner.keys.size || owner.buttons.size)))) return;
    if (owner && (owner !== client || owner.target !== id)) release(owner);
    owner = client;
    client.target = id;
    client.desktop = desktop;
    if (msg.type === 'focus' || (msg.type !== 'move' && !win.focused)) desktop.raise(win.key);
    if (point) {
      const px = win.x + x, py = win.y + y;
      const hit = desktop.surfaceAt(px, py);
      if (!client.buttons.size && (hit?.conn !== win.conn || hit.root !== win.surface)) {
        desktop.pointerMove(-1, -1);
        return;
      }
      desktop.pointerMove(px, py);
      setPointer?.(id, win, x, y);
    }
    switch (msg.type) {
      case 'key':
        if (down && !client.keys.has(code)) {
          // The host keyboard may have media keys absent from wland's map.
          try { desktop.keyDown(code); }
          catch { return; }
          client.keys.add(code);
        } else if (!down && client.keys.delete(code)) desktop.keyUp(code);
        break;
      case 'button':
        if (down && !client.buttons.has(code)) {
          desktop.pointerDown(code);
          client.buttons.add(code);
        } else if (!down && client.buttons.delete(code)) desktop.pointerUp(code);
        break;
      case 'scroll':
        if (Number.isFinite(msg.dy) && Number.isFinite(msg.dx)) desktop.scroll(msg.dy, msg.dx);
        break;
      case 'copy':
      case 'paste': {
        const copy = msg.type === 'copy';
        client.copy = copy ? { until: Date.now() + 2000 } : undefined;
        if (!copy && (typeof msg.text !== 'string' || !desktop.writeClipboard(msg.text))) return;
        const modifiers = [...client.keys].filter(k => /^(Control|Shift|Alt|Meta)/.test(k));
        for (const k of modifiers) desktop.keyUp(k);
        const keys = win.appId === 'foot' ? ['ControlLeft', 'ShiftLeft'] : ['ControlLeft'];
        desktop.press(...keys, copy ? 'KeyC' : 'KeyV');
        for (const k of modifiers) desktop.keyDown(k);
        break;
      }
    }
  }

  function connect(ws) {
    const client = { ws, sent: new Map(), pending: new Set(), keys: new Set(), buttons: new Set() };
    clients.add(client);
    ws.on('message', (data, binary) => {
      if (binary) return ws.close(1003);
      try { receive(client, JSON.parse(data.toString())); }
      catch { ws.close(1008); }
    });
    ws.once('close', () => {
      pause(client);
      clients.delete(client);
    });
  }
  return { connect, event, changed };
}
