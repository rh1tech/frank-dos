'use strict';
const { invoke, Channel } = window.__TAURI__.core;
const { listen } = window.__TAURI__.event;
const $ = (id) => document.getElementById(id);
const el = (tag, cls, text) => {
  const e = document.createElement(tag);
  if (cls) e.className = cls;
  if (text !== undefined) e.textContent = text;
  return e;
};

const ua = navigator.userAgent;
document.documentElement.classList.add(/Mac/.test(ua) ? 'mac' : /Windows/.test(ua) ? 'win' : 'linux');

let place = null;       // what is open
let program = null;     // the one chosen in it
let playing = false;
let started = 0;
const argsOf = {};      // the arguments typed, by program

// ------------------------------------------------------------------ the list

async function openPlace(path, choose) {
  try {
    place = await invoke('open_place', { path });
  } catch (e) {
    say(String(e));
    return;
  }
  say(place.name, 'ready');
  $('search').value = '';
  drawList();
  const want = choose || place.preset;
  const hit = want && place.programs.find((p) => p.path.toLowerCase() === want.toLowerCase());
  select(hit || (place.programs.length === 1 ? place.programs[0] : null));
}

function say(text, cls = '') {
  $('state').className = 'device ' + cls;
  $('state-text').textContent = text;
}

function drawList() {
  const nav = $('list');
  nav.replaceChildren();
  if (!place) return;
  const q = $('search').value.trim().toLowerCase();
  const hits = place.programs.filter((p) => p.path.toLowerCase().includes(q));
  if (!hits.length) {
    nav.append(el('div', 'list-note', place.programs.length ? 'Nothing found.' : 'No DOS programs here.'));
    return;
  }
  let dir = null;
  for (const p of hits) {
    const cut = p.path.lastIndexOf('/');
    const d = cut < 0 ? place.name : p.path.slice(0, cut);
    if (d !== dir) {
      nav.append(el('div', 'list-section', d.replaceAll('/', '\\')));
      dir = d;
    }
    const b = el('button', 'item' + (program && program.path === p.path ? ' sel' : ''));
    b.append(el('span', 'name', p.path.slice(cut + 1)));
    if (p.sidecar) {
      const m = el('span', 'mark' + (p.sidecar.current ? '' : ' old'), 'FRK');
      m.title = p.sidecar.current ? 'Has a sidecar' : 'Its sidecar is for other firmware';
      b.append(m);
    }
    b.onclick = () => { if (!playing) select(p); };
    nav.append(b);
  }
}

function select(p) {
  program = p;
  drawList();
  $('intro').hidden = !!p;
  $('detail').hidden = !p;
  $('prog-error').textContent = '';
  if (!p) return;
  const name = p.path.split('/').pop();
  $('toolbar-title').textContent = name;
  $('prog-name').textContent = name;
  $('prog-meta').textContent = `${place.image ? 'C:\\' : ''}${p.path.replaceAll('/', '\\')} · ${kb(p.size)}`;
  $('prog-sidecar').textContent = !p.sidecar ? 'none yet'
    : `${p.sidecar.blocks.toLocaleString()} blocks, ${kb(p.sidecar.bytes)}`
      + (p.sidecar.current ? '' : ' (made for other firmware: record it again)');
  $('args').value = argsOf[p.path] || '';
}
const kb = (n) => `${Math.ceil(n / 1024).toLocaleString()} KB`;

$('search').oninput = drawList;
$('open-folder').onclick = () => pick(true);
$('open-file').onclick = () => pick(false);
async function pick(folder) {
  if (playing) return;
  const f = await invoke('choose', { folder });
  if (f) openPlace(f);
}
$('args').oninput = () => { argsOf[program.path] = $('args').value; };
$('args').onkeydown = (e) => { if (e.key === 'Enter') play(); };

// ------------------------------------------------------------------ the game

const canvas = $('screen');
const ctx = canvas.getContext('2d', { alpha: false });
let image = ctx.createImageData(720, 480);
const LUT = new Uint32Array(65536);
for (let v = 0; v < 65536; v++) {
  const r = (v >> 11) * 255 / 31, g = (v >> 5 & 63) * 255 / 63, b = (v & 31) * 255 / 31;
  LUT[v] = 0xff000000 | Math.round(b) << 16 | Math.round(g) << 8 | Math.round(r);
}

function picture(buf) {
  const size = new Uint16Array(buf, 0, 2);
  if (image.width !== size[0] || image.height !== size[1]) {
    canvas.width = size[0];
    canvas.height = size[1];
    image = ctx.createImageData(size[0], size[1]);
  }
  const src = new Uint16Array(buf, 4, size[0] * size[1]);
  const dst = new Uint32Array(image.data.buffer);
  for (let i = 0; i < dst.length; i++) dst[i] = LUT[src[i]];
  ctx.putImageData(image, 0, 0);
}

let audio = null, playAt = 0;
function sound(buf, bytes) {
  if (!audio || $('mute').checked) return;
  const s = new Int16Array(buf, 0, bytes >> 1), n = s.length >> 1;
  if (!n) return;
  const b = audio.createBuffer(2, n, 44100), l = b.getChannelData(0), r = b.getChannelData(1);
  for (let i = 0; i < n; i++) {
    l[i] = s[2 * i] / 32768;
    r[i] = s[2 * i + 1] / 32768;
  }
  const now = audio.currentTime;
  if (playAt < now) playAt = now + 0.08;        // (it ran dry: a little ahead again)
  if (playAt > now + 0.5) return;               // (too far ahead: this piece is dropped)
  const src = audio.createBufferSource();
  src.buffer = b;
  src.connect(audio.destination);
  src.start(playAt);
  playAt += n / 44100;
}

$('play').onclick = play;
async function play() {
  if (playing || !program) return;
  const media = new Channel();
  media.onmessage = (m) => {
    const buf = m instanceof ArrayBuffer ? m : new Uint8Array(m).buffer;
    const t = new Uint8Array(buf, buf.byteLength - 1, 1)[0];
    if (t === 0x46) picture(buf);
    else if (t === 0x41) sound(buf, buf.byteLength - 1);
  };
  $('play').disabled = true;
  $('prog-error').textContent = 'Copying the game…';
  try {
    await invoke('start', { place: place.path, program: program.path, args: $('args').value, media });
  } catch (e) {
    $('prog-error').textContent = String(e);
    return;
  } finally {
    $('play').disabled = false;
  }
  $('prog-error').textContent = '';
  try {
    audio = audio || new AudioContext({ sampleRate: 44100 });
    await audio.resume();
  } catch { audio = null; }
  playing = true;
  started = Date.now();
  $('detail').hidden = true;
  $('game').hidden = false;
  $('done').disabled = false;
  $('rec').className = '';
  $('rec-text').textContent = 'Starting DOS…';
  canvas.focus();
}

function leave() {
  playing = false;
  held.clear();
  if (audio) audio.suspend();
  $('game').hidden = true;
  $('detail').hidden = false;
}

listen('status', ({ payload: s }) => {
  if (!playing) return;
  $('rec').className = s.running ? 'on' : '';
  const t = Math.floor((Date.now() - started) / 1000);
  $('rec-text').textContent = s.running
    ? `Recording · ${Math.floor(t / 60)}:${String(t % 60).padStart(2, '0')} · ${s.blocks.toLocaleString()} blocks of code`
    : 'Starting DOS…';
});

listen('done', ({ payload: d }) => {
  if (!playing) return;
  leave();
  const ok = !!d.sidecar;
  $('result-title').textContent = ok ? 'Sidecar recorded' : 'No sidecar';
  $('result-text').className = ok ? 'secondary' : 'error-text';
  $('result-text').textContent = ok
    ? `${d.sidecar.blocks.toLocaleString()} blocks of code, ${kb(d.sidecar.bytes)}.`
      + (d.sidecar.bytes > 1534 * 1024 ? ' That is more than the board holds (1,534 KB): it loads the code that ran most.' : '')
    : d.error;
  $('result-save').hidden = $('result-as').hidden = !ok;
  $('result-save').textContent = place.image ? 'Save into the Disk Image' : 'Save beside the Game';
  $('result-close').textContent = 'Close';
  $('result').hidden = false;
});

$('done').onclick = () => {
  $('done').disabled = true;
  $('rec-text').textContent = 'Writing the sidecar…';
  invoke('finish');
};
$('stop').onclick = () => { invoke('cancel'); leave(); };

async function save(elsewhere) {
  try {
    const at = await invoke('save', { elsewhere });
    if (!at) return;
    $('result-title').textContent = 'Saved';
    $('result-text').className = 'secondary';
    $('result-text').textContent = at;
    $('result-save').hidden = $('result-as').hidden = true;
    $('result-close').textContent = 'Done';
    openPlace(place.path, program.path);
  } catch (e) {
    $('result-text').className = 'error-text';
    $('result-text').textContent = String(e);
  }
}
$('result-save').onclick = () => save(false);
$('result-as').onclick = () => save(true);
$('result-close').onclick = () => { $('result').hidden = true; };

// ------------------------------------------------------------------ its input

const held = new Set();
const send = (code, down) => invoke('key', { code, down });
window.addEventListener('keydown', (e) => {
  if (!playing || e.metaKey) return;
  const k = KEYS[e.code];
  if (!k) return;
  e.preventDefault();
  held.add(k);
  send(k, true);
}, true);
window.addEventListener('keyup', (e) => {
  const k = KEYS[e.code];
  if (!playing || !k || !held.delete(k)) return;
  e.preventDefault();
  send(k, false);
}, true);
window.addEventListener('blur', () => {
  for (const k of held) send(k, false);
  held.clear();
});

let buttons = 0, mx = 0, my = 0, queued = false;
function mouse(e) {
  const r = canvas.getBoundingClientRect();
  mx += e.movementX * 640 / r.width;
  my += e.movementY * 400 / r.height;
  buttons = e.buttons & 7;
  if (queued) return;
  queued = true;
  requestAnimationFrame(() => {
    queued = false;
    const dx = Math.trunc(mx), dy = Math.trunc(my);
    mx -= dx;
    my -= dy;
    if (playing) invoke('mouse', { dx, dy, buttons });
  });
}
for (const t of ['mousemove', 'mousedown', 'mouseup']) canvas.addEventListener(t, mouse);
canvas.addEventListener('contextmenu', (e) => e.preventDefault());

// ------------------------------------------------------------------ dropping

listen('tauri://drag-enter', () => { if (!playing) $('drop').hidden = false; });
listen('tauri://drag-leave', () => { $('drop').hidden = true; });
listen('tauri://drag-drop', ({ payload }) => {
  $('drop').hidden = true;
  if (!playing && payload.paths.length) openPlace(payload.paths[0]);
});

invoke('about').then((v) => { if (!place) say(v); });

// the self-test build's script (app/selftest.sh); null in every other
invoke('selftest').then((t) => {
  if (!t) return;
  const { path, program, args, keys, seconds } = JSON.parse(t);
  const put = (name, text) => invoke('selftest_put', { name, text });
  const wait = (s) => new Promise((r) => setTimeout(r, s * 1000));
  window.addEventListener('error', (e) => put('error', `${e.message} ${e.filename}:${e.lineno}`));
  (async () => {
    await openPlace(path, program);
    await put('list', document.getElementById('list').innerText);
    $('args').value = args || '';
    let frames = 0, heard = 0;
    const p0 = ctx.putImageData.bind(ctx);
    ctx.putImageData = (...a) => { frames++; p0(...a); };
    const t0 = Date.now();
    await play();
    for (const [at, code] of keys) {
      await wait(at - (Date.now() - t0) / 1000);
      for (const type of ['keydown', 'keyup']) {
        window.dispatchEvent(new KeyboardEvent(type, { code, cancelable: true }));
        await wait(0.08);
      }
    }
    await wait(seconds - (Date.now() - t0) / 1000);
    heard = audio ? audio.state + ' ' + playAt.toFixed(1) : 'no audio';
    await put('picture', canvas.toDataURL('image/png'));
    await put('play', `${$('rec-text').textContent}\nframes ${frames}, sound ${heard}, canvas ${canvas.clientWidth}x${canvas.clientHeight}`);
    $('done').click();
    while ($('result').hidden) await wait(0.2);
    await put('result', $('result-title').textContent + '\n' + $('result-text').textContent);
    await save(false);
    await put('saved', $('result-title').textContent + '\n' + $('result-text').textContent);
    await wait(1);
    await put('list2', document.getElementById('list').innerText);
    put('end', '');
  })().catch((e) => put('error', String(e)).then(() => put('end', '')));
});
