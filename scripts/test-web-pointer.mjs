import assert from 'node:assert/strict';
import { test } from 'node:test';
import { pointerInput } from '../guest/unkernel/public/pointer.mjs';

function viewer(appId = 'foot') {
  const messages = [];
  const content = { setPointerCapture() {} };
  const scene = { getBoundingClientRect: () => ({ x: 10, y: 30, width: 400, height: 300 }) };
  const win = { id: 'c1s3', content, scene, data: { appId, width: 800, height: 600 } };
  const reset = pointerInput(win, () => {}, (type, fields) => messages.push({ type, ...fields }));
  function fire(type, x, extra) {
    content['on' + type]({
      type, pointerId: 1, isPrimary: true, button: 0, clientX: x, clientY: 40, preventDefault() {}, ...extra,
    });
  }
  return { fire, messages, reset };
}

const shift = down => ({ type: 'key', window: 'c1s3', code: 'ShiftLeft', down });
const button = (x, down, code = 272) => ({ type: 'button', window: 'c1s3', x, y: 20, code, down });

test('a plain terminal drag selects from the original press, including in a scaled view', () => {
  const { fire, messages } = viewer();
  fire('pointerdown', 20);
  fire('pointermove', 21);
  assert.deepEqual(messages, []);
  fire('pointermove', 25);
  fire('pointermove', 30);
  fire('pointerup', 35);
  fire('lostpointercapture', 35);
  assert.deepEqual(messages, [
    shift(true), button(20, true),
    { type: 'move', window: 'c1s3', x: 30, y: 20 },
    { type: 'move', window: 'c1s3', x: 40, y: 20 },
    button(50, false), shift(false),
  ]);
});

test('a click with slight pointer jitter and a wheel event reach the terminal unmodified', () => {
  const { fire, messages } = viewer();
  fire('pointerdown', 20);
  fire('pointermove', 21);
  fire('pointerup', 21);
  fire('wheel', 20, { deltaMode: 0, deltaX: 0, deltaY: -100 });
  assert.deepEqual(messages, [
    button(20, true), button(20, false),
    { type: 'scroll', window: 'c1s3', x: 20, y: 20, dx: 0, dy: -1 },
  ]);
});

test('other apps, non-primary buttons and modified terminal drags keep their original input', () => {
  for (const [app, extra, code] of [
    ['chromium-browser', {}, 272], ['foot', { button: 2 }, 273], ['foot', { button: 1 }, 274],
    ['foot', { shiftKey: true }, 272], ['foot', { altKey: true }, 272], ['foot', { ctrlKey: true }, 272],
  ]) {
    const { fire, messages } = viewer(app);
    fire('pointerdown', 20, extra);
    assert.deepEqual(messages, [button(20, true, code)]);
    fire('pointerup', 30, extra);
    assert.deepEqual(messages, [button(20, true, code), button(40, false, code)]);
  }
});

test('cancelling a selection releases the seat and the next click has no synthetic modifier', () => {
  for (const cancel of ['pointercancel', 'lostpointercapture']) {
    const { fire, messages } = viewer();
    fire('pointerdown', 20);
    fire('pointermove', 60);
    fire(cancel, 60);
    assert.deepEqual(messages.at(-1), { type: 'blur' });
    fire('pointerdown', 30);
    fire('pointerup', 30);
    assert.deepEqual(messages.slice(-2), [button(40, true), button(40, false)]);
  }
});

test('a tab losing focus discards a pending press before pointer movement resumes', () => {
  const { fire, messages, reset } = viewer();
  fire('pointerdown', 20);
  reset();
  fire('pointermove', 30);
  assert.deepEqual(messages, [{ type: 'move', window: 'c1s3', x: 40, y: 20 }]);
});
