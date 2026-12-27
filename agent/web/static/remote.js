/* The remote control page (/remote/<n>). A button sends its press when touched, repeats it while held (as a TV
remote does) and its release when let go: remote/key, one request after another so a release never overtakes its
press. The TV's buttons go to remote/tv. What is on the screen is fetched every 3 seconds. */
(function () {
var rc = document.getElementById('rc');
if (!rc) return;
var n = rc.dataset.n, csrf = rc.dataset.csrf, msg = document.getElementById('rc-msg');
var queue = Promise.resolve(), pending = 0, held = null, repeat = null;
function say(t) { msg.textContent = t || ''; }
function post(path, data) {
  var body = 'csrf=' + encodeURIComponent(csrf);
  for (var k in data) body += '&' + k + '=' + encodeURIComponent(data[k]);
  return fetch(path, {method: 'POST', credentials: 'same-origin', body: body,
                      headers: {'Content-Type': 'application/x-www-form-urlencoded'}})
    .then(function (r) {
      if (r.redirected || !/json/.test(r.headers.get('Content-Type') || '')) throw new Error('signed out');
      return r.json().then(function (d) { if (!r.ok) throw new Error(d.error || 'failed'); return d; });
    })
    .catch(function (e) {
      say(e.message === 'signed out' ? 'Signed out: reload the page.' : 'Not sent: ' + e.message);
      throw e;
    });
}
function key(code, down, skippable) {
  if (skippable && pending > 1) return; /* a slow network: drop repeats, never presses or releases */
  pending++;
  queue = queue.then(function () { return post('remote/key', {n: n, code: code, down: down ? 1 : 0}); })
    .catch(function () {}).then(function () { pending--; });
}
function letGo() {
  if (!held) return;
  held.classList.remove('down');
  clearInterval(repeat);
  key(held.dataset.key, false);
  held = null;
}
rc.addEventListener('pointerdown', function (e) {
  var b = e.target.closest('[data-key],[data-tv]');
  if (!b) return;
  e.preventDefault();
  if (navigator.vibrate) navigator.vibrate(8);
  say('');
  if (b.dataset.tv) {
    b.classList.add('down');
    setTimeout(function () { b.classList.remove('down'); }, 140);
    var cmd = b.dataset.tv;
    if (cmd === 'power') cmd = b.classList.contains('rc-on') ? 'power-off' : 'power-on';
    post('remote/tv', {n: n, cmd: cmd}).then(function () {
      if (cmd.indexOf('power') === 0) b.classList.toggle('rc-on', cmd === 'power-on');
    }).catch(function () {});
    return;
  }
  letGo();
  held = b;
  b.classList.add('down');
  try { b.setPointerCapture(e.pointerId); } catch (x) { /* (old browsers) */ }
  key(b.dataset.key, true);
  repeat = setInterval(function () { key(b.dataset.key, true, true); }, 350);
});
['pointerup', 'pointercancel', 'lostpointercapture'].forEach(function (t) { rc.addEventListener(t, letGo); });
window.addEventListener('blur', letGo);
document.addEventListener('visibilitychange', function () { if (document.hidden) letGo(); });
rc.addEventListener('contextmenu', function (e) { e.preventDefault(); });

/* Full screen: the button where the browser can (not needed once added to the home screen). */
var full = document.getElementById('rc-full'), root = document.documentElement;
var standalone = window.matchMedia('(display-mode: fullscreen), (display-mode: standalone)').matches ||
  navigator.standalone;
if (!root.requestFullscreen || standalone) full.hidden = true;
full.addEventListener('click', function () {
  if (document.fullscreenElement) document.exitFullscreen();
  else root.requestFullscreen({navigationUI: 'hide'}).catch(function () {});
});

var source = document.getElementById('rc-source'), to = document.getElementById('rc-to'),
  power = document.getElementById('rc-power');
function poll() {
  if (document.hidden) return;
  fetch('remote/' + n + '/state', {credentials: 'same-origin'})
    .then(function (r) { return r.ok && /json/.test(r.headers.get('Content-Type') || '') ? r.json() : null; })
    .then(function (d) {
      if (!d) { say('Signed out: reload the page.'); return; }
      if (d.error) { say(d.error); return; }
      source.textContent = d.source || 'Nothing playing';
      to.textContent = d.to ? 'Buttons go to ' + d.to : '';
      power.classList.toggle('rc-on', d.power !== 'off');
    }).catch(function () {});
}
setInterval(poll, 3000);
})();
