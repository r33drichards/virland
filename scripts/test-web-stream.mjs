// Exercise the wire format without booting a guest or opening a browser.
import assert from 'node:assert/strict';
import { EventEmitter } from 'node:events';
import { test } from 'node:test';
import { createWebStream } from '../guest/unkernel/web-stream.mjs';

class Tab extends EventEmitter {
  readyState = 1;
  bufferedAmount = 0;
  windows = [];
  frames = [];
  clipboard = [];

  send(message) {
    if (typeof message === 'string') {
      const event = JSON.parse(message);
      if (event.type === 'scene') this.windows = event.windows;
      if (event.type === 'clipboard') this.clipboard.push(event.text);
      return;
    }
    const bytes = Buffer.from(message);
    const offset = 4 + bytes.readUInt32LE(0);
    const header = JSON.parse(bytes.toString('utf8', 4, offset));
    this.frames.push({ ...header, pixels: bytes.subarray(offset) });
  }

  request(type, data) {
    this.emit('message', Buffer.from(JSON.stringify({ type, ...data })), false);
  }

  close() {
    if (this.readyState !== 1) return;
    this.readyState = 3;
    this.emit('close');
  }
}

function session(t) {
  // Both toplevels belong to one app. Filtering just by conn would leak
  // the other window's contents into the pop-out.
  const surface = (id, root = id) => ({
    key: `c1s${id}`, conn: 1, surface: id, root, role: id === root ? 1 : 4,
    x: 0, y: 0, width: 64, height: 48, logicalWidth: 64, logicalHeight: 48, commits: 1,
  });
  const surfaces = [surface(3), surface(4, 3), surface(5)];
  const windows = surfaces.filter(s => s.role === 1).map(s => ({
    ...s, appId: 'foot', title: s.key, originX: 0, originY: 0, focused: s.surface === 3,
  }));
  const pixels = new Map(surfaces.map(s => [s.surface, Buffer.alloc(s.width * s.height * 4, s.surface)]));
  const keys = [], closed = [], resized = [];
  const desktop = {
    windows: () => windows,
    window: id => windows.find(w => w.key === id),
    surfaces: () => surfaces,
    surfacePixels: (conn, id) => ({ width: 64, height: 48, data: Buffer.from(pixels.get(id)) }),
    focused: () => windows.find(w => w.focused),
    raise: id => windows.forEach(w => { w.focused = w.key === id; }),
    keyDown: code => keys.push(['down', code]),
    keyUp: code => keys.push(['up', code]),
    pointerMove() {},
    resize: (win, width, height) => resized.push([win.key, width, height]),
    close: id => closed.push(id),
  };
  const display = { desktop, prefix: '' };
  const stream = createWebStream({
    name: 'test', displays: new Map([['', display]]),
    findWindow(id) {
      const window = desktop.window(id);
      if (window) return { display, window };
    },
    launch: async () => {},
  });
  for (const layer of surfaces) {
    stream.event(display, {
      type: 'commit', ...layer, format: 'rgba', damage: Int32Array.of(0, 0, 64, 48), pixels: pixels.get(layer.surface),
    });
  }
  function open(window = null) {
    const tab = new Tab();
    t.after(() => tab.close());
    stream.connect(tab);
    tab.request('subscribe', { window });
    return tab;
  }
  function paint(id, value) {
    const target = surfaces.find(s => s.surface === id);
    const offset = (target.width * 2 + 1) * 4;
    const patch = new Uint8Array(4).fill(value);
    pixels.get(id).set(patch, offset);
    stream.event(display, {
      type: 'commit', ...target, format: 'rgba', damage: Int32Array.of(1, 2, 1, 1), pixels: patch,
    });
    patch.fill(0); // wland can reuse commit memory immediately after dispatch.
  }
  return { open, paint, keys, closed, resized, windows, stream, display };
}

test('desktop and pop-out share a window and its popup, with scoped damage and full replay on resume', async t => {
  const { open, paint, windows, stream } = session(t);
  const desktop = open();
  const popout = open('c1s3');
  await t.waitFor(() => assert.equal(desktop.frames.length + popout.frames.length, 5));
  assert.deepEqual(desktop.windows.map(w => w.id).sort(), ['c1s3', 'c1s5']);
  assert.deepEqual(popout.windows.map(w => w.id), ['c1s3']);
  assert.deepEqual(popout.windows[0].layers.map(s => s.id), ['c1s3', 'c1s4']);
  assert.deepEqual(popout.frames.map(f => f.id).sort(), ['c1s3', 'c1s4']);
  for (const frame of popout.frames) {
    assert.deepEqual(frame.damage, [0, 0, 64, 48]);
    assert.equal(frame.pixels.length, 64 * 48 * 4);
  }
  desktop.frames.length = popout.frames.length = 0;
  paint(5, 11);
  paint(4, 22);
  await t.waitFor(() => assert.equal(desktop.frames.length, 2));
  assert.equal(popout.frames.length, 1);
  assert.equal(popout.frames[0].id, 'c1s4');
  assert.deepEqual(popout.frames[0].damage, [1, 2, 1, 1]);
  assert.deepEqual(popout.frames[0].pixels, Buffer.alloc(4, 22));
  assert.deepEqual(desktop.frames.find(f => f.id === 'c1s4'), popout.frames[0]);
  assert.deepEqual(desktop.frames.find(f => f.id === 'c1s5').pixels, Buffer.alloc(4, 11));

  popout.request('pause');
  popout.frames.length = 0;
  paint(3, 33);
  await t.waitFor(() => assert.equal(desktop.frames.length, 3));
  assert.equal(popout.frames.length, 0);
  popout.request('subscribe', { window: 'c1s3' });
  await t.waitFor(() => assert.equal(popout.frames.length, 2));
  const frame = popout.frames.find(f => f.id === 'c1s3');
  assert.deepEqual(frame.damage, [0, 0, 64, 48]);
  assert.equal(frame.pixels[(64 * 2 + 1) * 4], 33);

  windows.shift();
  stream.changed();
  await t.waitFor(() => assert.equal(popout.windows.length, 0));
  assert.deepEqual(desktop.windows.map(w => w.id), ['c1s5']);
});

test('losing or closing a tab releases held keys and leaves the guest window open', async t => {
  const { open, keys, closed } = session(t);
  const popout = open('c1s3');
  await t.waitFor(() => assert.equal(popout.windows.length, 1));
  popout.request('close', { window: 'c1s5' });
  const press = code => popout.request('key', { window: 'c1s3', code, down: true });
  press('KeyA');
  popout.request('blur');
  press('KeyB');
  popout.close();
  assert.deepEqual(keys, [['down', 'KeyA'], ['up', 'KeyA'], ['down', 'KeyB'], ['up', 'KeyB']]);
  assert.deepEqual(closed, []);
});

test('terminal copy replies only to the requesting view and paste uses the terminal shortcut', async t => {
  const { open, stream, display } = session(t);
  const desktop = open();
  const popout = open('c1s3');
  const actions = [];
  display.desktop.press = (...keys) => actions.push(keys);
  display.desktop.readClipboard = async () => 'selected text';
  display.desktop.writeClipboard = text => { actions.push(text); return true; };
  const select = () => stream.event(display, { type: 'selection', conn: 1, mimes: ['text/plain'] });
  popout.request('copy', { window: 'c1s3' });
  select();
  select();
  await t.waitFor(() => assert.equal(popout.clipboard.length, 1));
  assert.deepEqual(popout.clipboard, ['selected text']);
  assert.deepEqual(desktop.clipboard, []);
  desktop.request('paste', { window: 'c1s5', text: popout.clipboard[0] });
  assert.deepEqual(actions, [
    ['ControlLeft', 'ShiftLeft', 'KeyC'], 'selected text', ['ControlLeft', 'ShiftLeft', 'KeyV'],
  ]);
});

test('a delayed clipboard read is discarded when the user switches windows', async t => {
  const { open, stream, display } = session(t);
  const desktop = open();
  const pending = Promise.withResolvers();
  display.desktop.press = () => {};
  display.desktop.readClipboard = () => pending.promise;
  desktop.request('copy', { window: 'c1s3' });
  stream.event(display, { type: 'selection', conn: 1, mimes: ['text/plain'] });
  desktop.request('focus', { window: 'c1s5' });
  pending.resolve('old selection');
  await pending.promise;
  assert.deepEqual(desktop.clipboard, []);
});

test('the visible pop-out controls resolution until closed or paused', t => {
  const { open, resized } = session(t);
  const desktop = open();
  const popout = open('c1s3');
  const resize = (tab, width) => tab.request('resize', { window: 'c1s3', width, height: 480 });
  resize(desktop, 640);
  resize(popout, 800);
  assert.deepEqual(resized, [['c1s3', 800, 480]]);
  popout.request('pause');
  resize(desktop, 960);
  popout.request('subscribe', { window: 'c1s3' });
  resize(popout, 840);
  popout.close();
  resize(desktop, 1024);
  assert.deepEqual(resized, [
    ['c1s3', 800, 480], ['c1s3', 640, 480], ['c1s3', 960, 480],
    ['c1s3', 840, 480], ['c1s3', 64, 48], ['c1s3', 1024, 480],
  ]);
});

test('minimizing on the desktop stops only its updates, and restoring repairs the pixels', async t => {
  const { open, paint } = session(t);
  const desktop = open();
  const popout = open('c1s3');
  await t.waitFor(() => assert.equal(desktop.frames.length + popout.frames.length, 5));
  desktop.request('hide', { window: 'c1s3' });
  paint(3, 111);
  await t.waitFor(() => assert.equal(popout.frames.length, 3));
  assert.equal(desktop.frames.length, 3);
  desktop.request('show', { window: 'c1s3' });
  await t.waitFor(() => assert.equal(desktop.frames.length, 5));
  assert.equal(desktop.frames[3].pixels[(64 * 2 + 1) * 4], 111);
});

test('a blocked pop-out catches up from a full surface without slowing the desktop', async t => {
  const { open, paint } = session(t);
  const desktop = open();
  const popout = open('c1s3');
  await t.waitFor(() => assert.equal(desktop.frames.length + popout.frames.length, 5));
  popout.bufferedAmount = 16 * 1024 * 1024;
  paint(3, 99);
  await t.waitFor(() => assert.equal(desktop.frames.length, 4));
  assert.deepEqual(desktop.frames.at(-1).damage, [1, 2, 1, 1]);
  assert.equal(popout.frames.length, 2);
  popout.bufferedAmount = 0;
  await t.waitFor(() => assert.equal(popout.frames.length, 3));
  const frame = popout.frames.at(-1);
  assert.deepEqual(frame.damage, [0, 0, 64, 48]);
  assert.equal(frame.pixels[(64 * 2 + 1) * 4], 99);
});

test('a busy first surface cannot starve later windows when only one update fits', async t => {
  const { open, paint } = session(t);
  const tab = open();
  const record = tab.send.bind(tab);
  tab.send = message => {
    record(message);
    if (typeof message !== 'string') tab.bufferedAmount = 8 * 1024 * 1024;
  };
  for (let n = 1; n <= 3; n++) {
    await t.waitFor(() => assert.equal(tab.frames.length, n));
    tab.bufferedAmount = 0;
    paint(3, n);
  }
  assert.deepEqual(tab.frames.map(frame => frame.id), ['c1s3', 'c1s4', 'c1s5']);
});
