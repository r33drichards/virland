import { setTimeout as delay } from 'node:timers/promises';
import { encodePng, runOperations, validate } from './node_modules/.virland-desktop.mjs';

const port = 1025;
const maxRequestBytes = 4 * 1024 * 1024;
const maxImageBytes = 32 * 1024 * 1024;
const buttonCodes = { LEFT: 272, RIGHT: 273, MIDDLE: 274 };
// Desktop tool key names mapped to Linux evdev codes.
const rows = (names, first) => names.split(' ').map((name, index) => [name, first + index]);
const keyCodes = {
  ...Object.fromEntries([
    ...rows('Num1 Num2 Num3 Num4 Num5 Num6 Num7 Num8 Num9 Num0', 2),
    ...rows('Q W E R T Y U I O P', 16),
    ...rows('A S D F G H J K L', 30),
    ...rows('Z X C V B N M', 44),
    ...rows('F1 F2 F3 F4 F5 F6 F7 F8 F9 F10', 59),
    ...rows('F13 F14 F15 F16 F17 F18 F19 F20 F21 F22 F23 F24', 183),
  ]),
  Escape: 1, Minus: 12, Equal: 13, Backspace: 14, Tab: 15,
  LeftBracket: 26, RightBracket: 27, Return: 28, LeftControl: 29,
  Semicolon: 39, Quote: 40, Grave: 41, LeftShift: 42, Backslash: 43,
  Comma: 51, Period: 52, Slash: 53, RightShift: 54, Multiply: 55, LeftAlt: 56,
  Space: 57, CapsLock: 58, NumLock: 69, ScrollLock: 70,
  NumPad7: 71, NumPad8: 72, NumPad9: 73, Subtract: 74,
  NumPad4: 75, NumPad5: 76, NumPad6: 77, Add: 78,
  NumPad1: 79, NumPad2: 80, NumPad3: 81, NumPad0: 82, Decimal: 83,
  F11: 87, F12: 88, Enter: 96, RightControl: 97, Divide: 98, Print: 99, RightAlt: 100,
  Home: 102, Up: 103, PageUp: 104, Left: 105, Right: 106, End: 107,
  Down: 108, PageDown: 109, Insert: 110, Delete: 111,
  AudioMute: 113, AudioVolDown: 114, AudioVolUp: 115, NumPadEqual: 117, Pause: 119,
  LeftMeta: 125, LeftSuper: 125, LeftWin: 125, LeftCmd: 125,
  RightMeta: 126, RightSuper: 126, RightWin: 126, RightCmd: 126, Menu: 127,
  AudioNext: 163, AudioPrev: 165, AudioStop: 166, AudioRewind: 168,
  AudioPlay: 200, AudioPause: 201, AudioForward: 208,
  Clear: 0x163, Fn: 0x1d0, AudioRandom: 0x19a, AudioRepeat: 0x1b7,
};

// The compositor's screenshot contains app pixels. Draw the pointer in the
// returned copy so its hotspot uses the same coordinates as mouse operations.
const arrow = [
  'X', 'XX', 'X.X', 'X..X', 'X...X', 'X....X', 'X.....X', 'X......X',
  'X.......X', 'X........X', 'X.....XXXXX', 'X..X..X', 'X.X X..X', 'XX  X..X',
  'X    X..X', '     X..X', '      XX',
];

function drawPointer(image, point) {
  if (!point) return;
  const left = Math.floor(point.x), top = Math.floor(point.y);
  for (const [dy, row] of arrow.entries()) {
    const y = top + dy;
    if (y < 0 || y >= image.height) continue;
    for (let dx = 0; dx < row.length; dx++) {
      const x = left + dx;
      if (row[dx] === ' ' || x < 0 || x >= image.width) continue;
      const offset = (y * image.width + x) * 4;
      const color = row[dx] === 'X' ? 20 : 255;
      image.data.set([color, color, color, 255], offset);
    }
  }
}

function crop(image, { left, top, width, height }) {
  if (left + width > image.width || top + height > image.height) {
    throw new Error('The window resized before the region could be captured');
  }
  const data = Buffer.alloc(width * height * 4);
  for (let y = 0; y < height; y++) {
    const start = ((top + y) * image.width + left) * 4;
    data.set(image.data.subarray(start, start + width * 4), y * width * 4);
  }
  return { width, height, data };
}

function driver({ findWindow, windowList, compositionBounds, isFrameSize, getPointer, setPointer }, id, signal) {
  const pressedKeys = new Map();
  const pressedButtons = new Map();
  const mouseConfig = {}, keyboardConfig = {};
  const wait = ms => delay(ms, undefined, { signal });
  const geometry = ({ desktop }, window) => compositionBounds(desktop, window);
  const position = bounds => getPointer(id) ?? { x: Math.floor(bounds.width / 2), y: Math.floor(bounds.height / 2) };

  function target() {
    signal.throwIfAborted();
    const route = findWindow(id);
    if (!route) throw new Error('The guest window is closed');
    const { display, window } = route;
    const bounds = geometry(display, window);
    if (!isFrameSize(bounds.width, bounds.height)) throw new Error('The window has no supported frame size');
    return { desktop: display.desktop, window, bounds };
  }

  function focusedTarget() {
    const ctx = target();
    if (ctx.desktop.focused()?.key !== ctx.window.key) ctx.desktop.focus(ctx.window.key);
    return ctx;
  }

  function capture(withPointer = false, region) {
    const { desktop, window } = target();
    const image = desktop.screenshot({ window, scale: 1 });
    if (withPointer) drawPointer(image, getPointer(id));
    const area = region ? crop(image, region) : image;
    return { ...area, byteWidth: area.width * 4, channels: 4, colorMode: 'rgba' };
  }

  function place(point, hitRequired = false) {
    const { desktop, window, bounds } = target();
    if (point.x < 0 || point.y < 0 || point.x >= bounds.width || point.y >= bounds.height) {
      throw new Error('The pointer is outside the selected window');
    }
    const x = window.originX + bounds.x + point.x;
    const y = window.originY + bounds.y + point.y;
    desktop.raise(window.key);
    const hit = desktop.surfaceAt(x, y);
    const inWindow = hit?.conn === window.conn && hit.root === window.surface;
    if (hitRequired && !inWindow) {
      throw new Error('There is no input surface at that point in the selected window');
    }
    if (inWindow || pressedButtons.size) desktop.pointerMove(x, y);
    else desktop.pointerMove(-1, -1);
    setPointer(id, point);
    return desktop;
  }

  async function move(point) {
    const from = position(target().bounds);
    const time = Math.hypot(point.x - from.x, point.y - from.y) * 1000 / mouseConfig.mouseSpeed;
    const steps = Math.max(1, Math.min(24, Math.ceil(time / 32)));
    for (let step = 1; step <= steps; step++) {
      place({ x: from.x + (point.x - from.x) * step / steps, y: from.y + (point.y - from.y) * step / steps });
      if (step < steps) await wait(time / steps);
    }
  }

  function pressButton(button) {
    const desktop = place(position(target().bounds), true);
    pressedButtons.set(button, desktop);
    desktop.pointerDown(button);
  }

  function releaseButton(button) {
    pressedButtons.get(button)?.pointerUp(button);
    pressedButtons.delete(button);
  }

  function releaseKey(code) {
    pressedKeys.get(code)?.keyUp(code);
    pressedKeys.delete(code);
  }

  function click(button) {
    pressButton(button);
    releaseButton(button);
  }

  function scroll(y, x) {
    place(position(target().bounds), true).scroll(y, x);
  }

  const windows = () => windowList().map(record => {
    const { display, window } = findWindow(record.id);
    const { width, height } = geometry(display, window);
    return { ...record, region: { left: 0, top: 0, width, height } };
  });

  return {
    Button: buttonCodes,
    Key: keyCodes,
    Point: class { constructor(x, y) { this.x = x; this.y = y; } },
    Region: class { constructor(left, top, width, height) { Object.assign(this, { left, top, width, height }); } },
    ColorMode: { BGR: 'bgr' },
    straightTo: point => point,
    sleep: wait,
    getWindows: windows,
    getActiveWindow: () => windows().find(record => record.id === id),
    screen: {
      grab: () => capture(true),
      grabRegion: region => capture(true, region),
      colorAt: ({ x, y }) => {
        const { data: [R, G, B] } = capture(false, { left: x, top: y, width: 1, height: 1 });
        return { R, G, B };
      },
    },
    mouse: {
      config: mouseConfig,
      setPosition: async point => { await wait(mouseConfig.autoDelayMs); place(point); },
      move: async point => { await wait(mouseConfig.autoDelayMs); await move(point); },
      getPosition: () => position(target().bounds),
      click: async button => { await wait(mouseConfig.autoDelayMs); click(button); },
      doubleClick: async button => { await wait(mouseConfig.autoDelayMs); click(button); await wait(50); click(button); },
      drag: async point => { pressButton(buttonCodes.LEFT); try { await move(point); } finally { releaseButton(buttonCodes.LEFT); } },
      pressButton: async button => pressButton(button),
      releaseButton: async button => releaseButton(button),
      scrollUp: async amount => scroll(-amount, 0),
      scrollDown: async amount => scroll(amount, 0),
      scrollLeft: async amount => scroll(0, -amount),
      scrollRight: async amount => scroll(0, amount),
    },
    keyboard: {
      config: keyboardConfig,
      type: async text => {
        await wait(keyboardConfig.autoDelayMs);
        const { desktop } = focusedTarget();
        if (typeof text === 'string') desktop.type(text);
        else desktop.press(text);
      },
      pressKey: async (...keys) => {
        for (const code of keys) {
          await wait(keyboardConfig.autoDelayMs);
          const { desktop } = focusedTarget();
          pressedKeys.set(code, desktop);
          desktop.keyDown(code);
        }
      },
      releaseKey: async (...keys) => keys.toReversed().forEach(releaseKey),
    },
    clipboard: {
      setContent(text) {
        if (!focusedTarget().desktop.writeClipboard(text)) throw new Error('This display cannot set the clipboard');
      },
      async getContent() {
        return await target().desktop.readClipboard({ timeout: 5000 }) ?? '';
      },
    },
    size: () => target().bounds,
    cleanup() {
      [...pressedKeys.keys()].reverse().forEach(releaseKey);
      for (const button of pressedButtons.keys()) releaseButton(button);
    },
  };
}

async function readRequest(stream) {
  const reader = stream.getReader();
  const chunks = [];
  let length = 0;
  try {
    for (;;) {
      const { value, done } = await reader.read();
      if (done) throw new Error('The request ended before its final newline');
      const newline = value.indexOf(10);
      const chunk = newline < 0 ? value : value.subarray(0, newline);
      length += chunk.byteLength;
      if (length > maxRequestBytes) throw new Error('The desktop request is too large');
      chunks.push(chunk);
      if (newline >= 0) return JSON.parse(Buffer.concat(chunks, length).toString('utf8'));
    }
  } finally {
    reader.releaseLock();
  }
}

async function execute(args, context, signal) {
  const invalid = validate(args);
  if (invalid) throw new Error(invalid);
  const windows = context.windowList();
  const id = args.windowId ?? (windows.find(w => w.focused && w.attached) ??
    windows.find(w => w.focused) ?? windows[0])?.id;
  if (id !== undefined && !context.findWindow(id)) throw new Error('No guest window with that ID');
  const usesWindow = args.operations.some(({ type }) => type !== 'getWindows' && type !== 'sleep');
  if (!id && usesWindow) {
    throw new Error('There are no open guest windows');
  }
  const nut = driver(context, id, signal);
  let imageBytes = 0;
  try {
    const size = usesWindow ? nut.size() : { width: 0, height: 0 };
    return await runOperations(nut, args, {
      size: { width: size.width, height: size.height },
      describeWindow: record => record ?? null,
      png: image => {
        const buffer = encodePng(image);
        imageBytes += buffer.length;
        if (imageBytes > maxImageBytes) throw new Error('The combined screenshots are too large');
        return buffer;
      },
    });
  } finally {
    nut.cleanup();
  }
}

export function startDesktopBridge(vsock, context, shutdown) {
  // Both regular and detached displays are reachable through the same
  // guest-to-host vsock listener. Serialize calls sharing a guest input seat.
  let tail = Promise.resolve();
  const listener = vsock.listen(port, connection => {
    const signal = AbortSignal.any([shutdown, AbortSignal.timeout(120_000)]);
    const close = () => connection.close();
    signal.addEventListener('abort', close, { once: true });
    void (async () => {
      try {
        let reply;
        try {
          const request = await readRequest(connection.readable);
          const run = tail.then(() => {
            signal.throwIfAborted();
            return execute(request, context, signal);
          });
          tail = run.catch(() => {});
          reply = await run;
        } catch (error) {
          reply = { error: error.message };
        }
        signal.throwIfAborted();
        const writer = connection.writable.getWriter();
        await writer.write(JSON.stringify(reply));
        await writer.close();
      } catch {
        // A caller can time out or disconnect while a response is in flight.
      } finally {
        signal.removeEventListener('abort', close);
        close();
      }
    })();
  });
  return () => listener.close();
}
