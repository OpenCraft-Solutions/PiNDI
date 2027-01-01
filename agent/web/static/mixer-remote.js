/* The mixer's console (/remote/mixer), like a switcher's control surface: a program bus above a preview bus, the
transition and function keys below or to the right. layout() tries the function buttons below the sources (in two rows or one) and
beside them, and every number of columns, and keeps what gives the largest source buttons: with both buses
if their keys are then still large enough to hit, else with one bus. Presses go to mixer/set one after another,
so that a quick PREVIEW then CUT arrives in order; the state is fetched every second. */
(function () {
var mc = document.getElementById('mc');
if (!mc) return;
var byId = function (id) { return document.getElementById(id); };
var desk = byId('mc-desk'), banks = byId('mc-banks'), fns = byId('mc-fns'), tap = byId('mc-tap'), msg = byId('mc-msg'),
  off = byId('mc-off'), full = byId('mc-full'), root = document.documentElement;
var GAP = 8, KEY_W = 60, KEY_H = 48; /* the smallest key (px) for two buses */
var FNS = [['cut', 'CUT'], ['auto', 'AUTO'], ['overlay', 'OVERLAY'], ['blank', 'BLANK'], ['freeze', 'FREEZE']];
var state = JSON.parse(mc.dataset.state), target = 'preview', built = '', error = '', lost = false, hold = false;
var queue = Promise.resolve(), pending = 0, sent = 0;

function clamp(v, lo, hi) { return Math.max(lo, Math.min(hi, v)); }

/* The columns that make n keys largest in w x h, and the keys' size: roughly square, as on a switcher. */
function fit(n, w, h) {
  var best = null;
  for (var c = 1; c <= n; c++) {
    var r = Math.ceil(n / c), cw = (w - GAP * (c - 1)) / c, ch = (h - GAP * (r - 1)) / r;
    var score = Math.min(cw, ch * 1.25);
    if (!best || score > best.score) {
      best = {cols: c, w: Math.floor(Math.min(cw, ch * 1.7)), h: Math.floor(Math.min(ch, cw * 1.35)), score: score};
    }
  }
  return best;
}

function plan(n, extra, w, h, two) {
  var best = null;
  function consider(place, sw, sh, size) {
    sw -= 12; /* the buses' padding */
    sh -= 12;
    if (sw <= 0 || sh <= 0) return;
    /* each of two banks has a heading (16 + 4) */
    var f = fit(n, sw, two ? (sh - GAP) / 2 - 20 : sh);
    if (!best || f.score > best.fit.score) best = {place: place, fit: f, size: size, two: two};
  }
  var rows = clamp(h * 0.26, 104, 240), row = clamp(h * 0.15, 52, 130), side = clamp(w * 0.28, 150, 340);
  consider('rows', w, h - rows - 10, rows);
  if (w >= 110 * (2 + extra)) consider('row', w, h - row - 10, row);
  if (w >= 440) consider('side', w - side - 10, h, side);
  return best;
}

function button(cls, label) {
  var b = document.createElement('button');
  b.type = 'button';
  b.className = cls;
  if (label) b.textContent = label;
  return b;
}

function bank(bus, key) {
  var box = document.createElement('section'), grid = document.createElement('div');
  box.className = 'mc-bank';
  if (bus) {
    var h = document.createElement('h2');
    h.textContent = bus;
    box.appendChild(h);
  }
  grid.className = 'mc-grid';
  grid.style.gridTemplateColumns = 'repeat(' + key.cols + ',' + key.w + 'px)';
  grid.style.gridAutoRows = Math.max(44, key.h) + 'px';
  state.sources.forEach(function (s) {
    var b = button('mc-src'), num = document.createElement('i'), name = document.createElement('b');
    b.dataset.src = s.source;
    b.dataset.bus = bus;
    num.textContent = s.source;
    name.textContent = s.label;
    b.append(num, name, document.createElement('small'));
    grid.appendChild(b);
  });
  box.appendChild(grid);
  return box;
}

function tapTo(bus) {
  target = bus;
  tap.querySelectorAll('button').forEach(function (t) {
    t.setAttribute('aria-pressed', t.dataset.tap === bus ? 'true' : 'false');
  });
}

function layout() {
  desk.hidden = !state.on;
  off.hidden = !!state.on;
  if (!state.on) { /* without its keys: their sources may be gone */
    tap.hidden = true;
    built = '';
    banks.replaceChildren();
    fns.replaceChildren();
    return;
  }
  var w = desk.clientWidth, h = desk.clientHeight, n = state.sources.length;
  if (!w || !h) return;
  var list = FNS.filter(function (f) { return f[0] !== 'overlay' || state.overlay_stream; }), extra = list.length - 2;
  var p = plan(n, extra, w, h, true);
  if (!p || p.fit.w < KEY_W || p.fit.h < KEY_H) p = plan(n, extra, w, h, false);
  /* Made again only when something changed: a press must not lose its button to a poll. */
  var key = JSON.stringify([w, h, p, state.overlay_stream, state.sources.map(function (s) { return [s.source, s.label]; })]);
  if (key === built) return;
  built = key;
  tap.hidden = p.two;
  tapTo('preview'); /* never left on program while the keys move */
  banks.replaceChildren.apply(banks, p.two ? [bank('program', p.fit), bank('preview', p.fit)] :
    [bank('', p.fit)]);
  banks.style.setProperty('--mc-font', clamp(Math.min(p.fit.w / 6.5, p.fit.h / 3.6), 12, 32) + 'px');
  banks.classList.toggle('mc-short', p.fit.h < 72);
  desk.classList.toggle('mc-side', p.place === 'side');
  fns.style.width = p.place === 'side' ? p.size + 'px' : '';
  fns.style.height = p.place === 'side' ? '' : p.size + 'px';
  /* In one row all alike; else CUT and AUTO share the first row (or, beside the sources, have one each). */
  var units = p.place === 'rows' ? 2 * extra : 1;
  fns.style.gridTemplateColumns = 'repeat(' + (p.place === 'row' ? list.length : units) + ',minmax(0,1fr))';
  fns.style.gridTemplateRows = p.place === 'rows' ? '3fr 2fr' : p.place === 'side' ?
    '3fr 3fr repeat(' + extra + ',2fr)' : '1fr';
  fns.replaceChildren.apply(fns, list.map(function (f, i) {
    var b = button('mc-fn mc-' + f[0], f[1]);
    b.dataset.fn = f[0];
    if (p.place === 'rows') b.style.gridColumn = 'span ' + (i < 2 ? extra : 2);
    return b;
  }));
}

function say() {
  msg.textContent = lost ? 'No answer from the device' : error || (!state.player ? 'The player is not running' :
    state.behind ? 'The device is behind: preview slowed down' : '');
  mc.classList.toggle('mc-lost', lost);
}

function show(d) {
  for (var k in d) state[k] = d[k];
  layout();
  var states = {};
  state.sources.forEach(function (s) { states[s.source] = s; });
  banks.querySelectorAll('.mc-src').forEach(function (b) {
    var n = +b.dataset.src, bus = b.dataset.bus, pgm = n === state.program && bus !== 'preview',
      pvw = n === state.preview && bus !== 'program', s = states[n];
    b.classList.toggle('pgm', pgm);
    b.classList.toggle('pvw', pvw);
    b.classList.toggle('bad', s.state !== 'live');
    b.lastChild.textContent = s.state === 'live' ? '' : s.state;
    b.setAttribute('aria-label', (bus ? bus[0].toUpperCase() + bus.slice(1) + ': ' : '') + s.label +
      (pgm ? ', on program' : '') + (pvw ? ', on preview' : '') +
      (s.state === 'live' ? '' : ', ' + s.state));
  });
  fns.querySelectorAll('.mc-fn').forEach(function (b) {
    if (/cut|auto/.test(b.dataset.fn)) return;
    b.setAttribute('aria-pressed', state[b.dataset.fn] ? 'true' : 'false');
  });
  say();
}

function signIn() { location.href = 'login?next=/remote/mixer'; }

/* A request that gets no answer in 4 s counts as lost: a switcher must not look up to date when it isn't. */
function get(path, opts) {
  var stop = new AbortController(), timer = setTimeout(function () { stop.abort(); }, 4000);
  opts.credentials = 'same-origin';
  opts.signal = stop.signal;
  return fetch(path, opts).then(function (r) {
    if (r.redirected || r.status === 401) { signIn(); return null; }
    return r.json().then(function (d) { return {ok: r.ok, data: d}; });
  }).finally(function () { clearTimeout(timer); });
}

function send(p) {
  if (lost || hold) return; /* not queued up to go on air later */
  if (navigator.vibrate) navigator.vibrate(8);
  pending++;
  sent++;
  queue = queue.then(function () {
    if (lost || hold) return null;
    var body = new URLSearchParams(p);
    body.set('csrf', mc.dataset.csrf);
    return get('mixer/set', {method: 'POST', body: body}).then(function (r) {
      if (!r) return;
      error = r.ok ? '' : r.data.error || 'Not done';
      /* Refused (a source removed meanwhile): the presses after it, a CUT say, were meant for what it would have
      done. They are dropped, and none is taken until the state has been fetched. */
      hold = !r.ok;
      if (r.ok) show(r.data); else say();
    });
  }).catch(function () { lost = true; say(); }).then(function () {
    pending--;
    if (hold) poll();
  });
}

var polling = false;
function poll() {
  if (document.hidden || polling || pending) return;
  var before = sent;
  polling = true;
  get('mixer/state', {}).then(function (r) {
    if (!r) return;
    if (!r.ok) throw new Error('state');
    if (before !== sent) return; /* older than a press made meanwhile, and than how that went */
    lost = hold = false;
    show(r.data);
  }).catch(function () {
    if (before === sent) { lost = true; say(); } /* likewise: a newer press finds out for itself */
  }).then(function () { polling = false; });
}

mc.addEventListener('click', function (e) {
  var b = e.target.closest('button');
  if (!b) return;
  var p = {};
  if (b.dataset.src) {
    p[b.dataset.bus || target] = b.dataset.src;
    send(p);
  } else if (b.dataset.fn) {
    p[b.dataset.fn] = /cut|auto/.test(b.dataset.fn) ? '1' : 'toggle';
    send(p);
  } else if (b.dataset.tap) {
    tapTo(b.dataset.tap);
  }
});
mc.addEventListener('contextmenu', function (e) { e.preventDefault(); });

/* Full screen: the button where the browser can (not needed once added to the home screen). */
if (!root.requestFullscreen || navigator.standalone ||
    window.matchMedia('(display-mode: fullscreen), (display-mode: standalone)').matches) full.hidden = true;
full.addEventListener('click', function () {
  if (document.fullscreenElement) document.exitFullscreen();
  else root.requestFullscreen({navigationUI: 'hide'}).catch(function () {});
});

/* The screen stays on while the console is open (where the browser can); the lock ends when the page is hidden. */
function awake() {
  if (navigator.wakeLock && !document.hidden) navigator.wakeLock.request('screen').catch(function () {});
}
document.addEventListener('visibilitychange', function () { awake(); poll(); });
awake();
new ResizeObserver(function () { show({}); }).observe(mc);
show({});
setInterval(poll, 1000);
})();
