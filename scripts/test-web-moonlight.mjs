// Full guest test. Supply a local computer-use.wasm and FFmpeg. No external
// streaming services, network access or host display are needed at runtime.
import assert from 'node:assert/strict';
import { execFile, execFileSync } from 'node:child_process';
import { once } from 'node:events';
import { mkdtemp, rm } from 'node:fs/promises';
import { createRequire } from 'node:module';
import { createServer } from 'node:net';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { test } from 'node:test';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';

const WebSocket = createRequire(new URL('../guest/unkernel/package.json', import.meta.url))('ws');
const image = process.env.VIRLAND_TEST_MOONLIGHT;
const cli = process.env.VIRLAND_CLI || fileURLToPath(new URL('./virland', import.meta.url));
const run = promisify(execFile);

test('bundled Moonlight Web controls XFCE, streams H.264 and reconnects after hibernation', {
  skip: !image, timeout: 480_000,
}, async t => {
  const root = await mkdtemp(join(tmpdir(), 'virland-moonlight-'));
  const command = async (verb, ...args) => (await run(cli, [verb, 'desk', ...args], {
    env: { ...process.env, VIRLAND_STATE_DIR: root }, timeout: 120_000,
  })).stdout;
  const guest = script => command('exec', '--', 'bash', '-ec', 'export DISPLAY=:99; ' + script);
  let tab;
  t.after(async () => {
    tab?.terminate();
    await command('stop');
    await rm(root, { recursive: true, force: true });
  });

  const probe = createServer();
  probe.listen(0, '127.0.0.1');
  await once(probe, 'listening');
  const { port } = probe.address();
  await new Promise(resolve => probe.close(resolve));
  const runtime = process.env.VIRLAND_TEST_RUNTIME;
  await command('create', ...(runtime ? ['--runtime', runtime] : []), '--wasm-image', image, '--headless', '--web-port', String(port));
  await command('start', '--on-demand');
  const origin = 'http://127.0.0.1:' + port;
  assert.equal((await fetch(origin + '/desktop', { method: 'HEAD' })).status, 200);
  assert.equal(JSON.parse(await command('inspect')).state, 'waiting');

  async function connect() {
    const page = await fetch(origin + '/desktop');
    assert.match(await page.text(), /stream\.js/);
    const params = new URL(page.url).searchParams;
    for (const path of ['/api/authenticate', '/api/role', '/config.js', '/stream.js']) {
      const res = await fetch(origin + path);
      assert.ok(res.ok, path);
      await res.arrayBuffer();
    }
    tab = new WebSocket(origin.replace('http:', 'ws:') + '/api/host/stream/web_socket', { origin });
    const frames = [];
    tab.on('message', (packet, binary) => {
      // Moonlight Web v3 video channel, flags and 32-bit timestamp precede Annex B.
      if (binary && packet[0] === 1) frames.push(packet.subarray(6));
    });
    await once(tab, 'open');
    tab.send(JSON.stringify({ Request: {
      host_id: Number(params.get('hostId')), app_id: Number(params.get('appId')),
      width: 1280, height: 800, fps: Number(params.get('fps')), bitrate: Number(params.get('bitrate')),
      hdr: false, local_audio_play_mode: false, supported_codecs: 1, preferred_codecs: 1,
    } }));
    // Sunshine probes software encoders again when the client connects.
    await t.waitFor(() => assert.ok(frames.length >= 10, 'received ' + frames.length + ' frames'), { timeout: 90_000 });
    // On cold boot Xwayland can present black frames while XFCE is loading.
    await t.waitFor(() => {
      const pixels = execFileSync('ffmpeg', [
        '-v', 'error', '-f', 'h264', '-i', '-', '-vf', 'scale=64:40',
        '-pix_fmt', 'rgb24', '-f', 'rawvideo', '-',
      ], { input: Buffer.concat(frames), maxBuffer: 16 << 20 }).subarray(-64 * 40 * 3);
      assert.equal(pixels.length, 64 * 40 * 3);
      assert.ok(Math.max(...pixels) - Math.min(...pixels) > 40, 'waiting for XFCE to render');
    }, { interval: 1000, timeout: 45_000 });
  }

  await connect();
  await assert.rejects(command('hibernate'), /active commands or connections/);
  // Use a private test window to observe real XTest events in this guest.
  const observer = guest(`
    /nix/store/*-xev-*/bin/xev -name virland-test -event keyboard >/tmp/events 2>&1 </dev/null &
    xev=$!
    trap 'kill "$xev" 2>/dev/null || true' EXIT
    /nix/store/*-xdotool-*/bin/xdotool search --sync --name virland-test windowfocus
    touch /tmp/input-ready
    for i in {1..100}; do grep -q KeyRelease /tmp/events && break; sleep .1; done
    cat /tmp/events
  `);
  t.after(() => observer.catch(() => {}));
  await guest('for i in {1..100}; do [[ -e /tmp/input-ready ]] && exit 0; sleep .1; done; exit 1');
  // Moonlight Web v3 channel 0, input data 0x0206. Move to (300,200),
  // then press and release virtual key A.
  tab.send(Buffer.from('00060212000000000e05000000012c00c8000005000320', 'hex'));
  for (const action of [3, 4]) {
    tab.send(Buffer.from([0, 6, 2, 14, 0, 0, 0, 0, 10, action, 0, 0, 0, 0, 65, 0, 0, 0, 0]));
  }
  assert.match(await observer, /KeyPress[\s\S]*keysym 0x61, a[\s\S]*KeyRelease/);
  const location = await guest('/nix/store/*-xdotool-*/bin/xdotool getmouselocation');
  assert.match(location, /x:(299|300) y:(199|200)/);
  tab.terminate();
  await t.waitFor(async () => {
    await guest('! nc -z 127.0.0.1 47989 && ! nc -z 127.0.0.1 18883 && ! compgen -G "/tmp/virland-*"');
  }, { timeout: 10_000 });
  await command('hibernate');
  assert.equal(JSON.parse(await command('inspect')).state, 'sleeping');
  await connect();
  tab.terminate();
});
