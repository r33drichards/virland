// A terminal program can capture the mouse. Defer an unmodified left
// press in foot until we know whether the user is clicking or selecting.
export function pointerInput(win, foreground, send) {
  const { content, scene, id } = win;
  const coords = e => {
    const rect = scene.getBoundingClientRect();
    return { window: id, x: (e.clientX - rect.x) * win.data.width / rect.width,
      y: (e.clientY - rect.y) * win.data.height / rect.height };
  };
  const shift = down => send('key', { window: id, code: 'ShiftLeft', down });
  let drag;
  function startSelection(e) {
    if (drag.selecting || Math.hypot(e.clientX - drag.x, e.clientY - drag.y) < 3) return;
    drag.selecting = true;
    shift(true);
    send('button', { ...drag.start, code: 272, down: true });
  }

  content.oncontextmenu = e => e.preventDefault();
  content.onpointermove = e => {
    if (drag?.pointerId === e.pointerId) {
      startSelection(e);
      if (!drag.selecting) return;
    }
    send('move', coords(e));
  };
  content.onpointerleave = () => send('leave', { window: id });
  const reset = () => { drag = undefined; };
  const cancel = () => {
    reset();
    send('blur');
  };
  content.onpointercancel = cancel;
  content.onlostpointercapture = e => {
    if (drag?.pointerId === e.pointerId) cancel();
  };
  content.onpointerdown = content.onpointerup = e => {
    const down = e.type === 'pointerdown';
    e.preventDefault();
    if (down) {
      foreground(win);
      content.setPointerCapture(e.pointerId);
      if (win.data.appId === 'foot' && e.button === 0 && e.isPrimary &&
          !e.shiftKey && !e.ctrlKey && !e.altKey && !e.metaKey) {
        drag = { pointerId: e.pointerId, x: e.clientX, y: e.clientY, start: coords(e), selecting: false };
        return;
      }
    } else if (drag?.pointerId === e.pointerId) {
      startSelection(e);
      if (!drag.selecting) send('button', { ...drag.start, code: 272, down: true });
      const end = drag.selecting ? coords(e) : drag.start;
      send('button', { ...end, code: 272, down: false });
      if (drag.selecting) shift(false);
      reset();
      return;
    }
    send('button', { ...coords(e), code: [272, 274, 273][e.button], down });
  };
  content.onwheel = e => {
    e.preventDefault();
    const unit = [100, 3, 1][e.deltaMode] || 100;
    send('scroll', { ...coords(e), dx: e.deltaX / unit, dy: e.deltaY / unit });
  };
  return reset;
}
