
function store(k,v){try{if(v==null)sessionStorage.removeItem(k);else sessionStorage.setItem(k,v);}catch(e){}}
function stored(k){try{return sessionStorage.getItem(k);}catch(e){return null;}}
function showTab(t){var el=t&&!document.querySelector('nav.tabs a[data-tab="'+t+'"]')&&document.getElementById(t);
if(el&&el.closest('[data-pane]')){t=el.closest('[data-pane]').dataset.pane;setTimeout(function(){el.scrollIntoView();});}
if(!document.querySelector('nav.tabs a[data-tab="'+t+'"]'))t='overview';
document.querySelectorAll('nav.tabs a').forEach(function(a){a.classList.toggle('on',a.dataset.tab===t);});
document.querySelectorAll('[data-pane]').forEach(function(s){s.hidden=s.dataset.pane!==t;});store('tab',t);}
if(document.querySelector('nav.tabs')){showTab(location.hash.slice(1)||stored('tab')||'overview');
window.addEventListener('hashchange',function(){if(location.hash.length>1)showTab(location.hash.slice(1));});
document.querySelector('nav.tabs').addEventListener('click',function(e){var a=e.target.closest('a[data-tab]');
if(!a)return;e.preventDefault();showTab(a.dataset.tab);history.replaceState(null,'','#'+a.dataset.tab);});}
/* Settings sections stay open across a save (the page comes back from the redirect). */
document.querySelectorAll('details[id]').forEach(function(d){if(stored('open:'+d.id))d.open=true;
d.addEventListener('toggle',function(){store('open:'+d.id,d.open?'1':null);});});
function sync(){var s=document.getElementById('mode-static');if(!s)return;
document.getElementById('static-fields').style.display=s.checked?'block':'none';}
function codecs(){document.querySelectorAll('select[name=codec]').forEach(function(s){
s.form.querySelectorAll('.rtp-only').forEach(function(el){el.hidden=s.value!=='rtp';});
s.form.querySelectorAll('.srt-only').forEach(function(el){el.hidden=s.value!=='srt';});
s.form.querySelectorAll('.h264-only').forEach(function(el){el.hidden=s.value!=='rtp'&&s.value!=='srt';});
s.form.querySelectorAll('.ndi-only').forEach(function(el){el.hidden=s.value==='rtp'||s.value==='srt';});});}
document.addEventListener('change',function(e){if(e.target.name==='mode')sync();if(e.target.name==='codec')codecs();});
function poll(){fetch('api/status',{credentials:'same-origin'}).then(function(r){return r.ok?r.json():null})
.then(function(d){if(!d)return;document.querySelectorAll('[data-k]').forEach(function(el){
var k=el.dataset.k;if(!(k in d))return;var v=d[k];el.textContent=v||'-';
if(/(state|\.rec)$/.test(k))el.className='state'+(/ON AIR/.test(v||'')?' onair':/^(playing|sending|recording)/.test(v||'')?' playing':'');
if(k==='power')el.className=v==='OK'?'':'warn';});
var c=document.getElementById('countdown');if(c&&d.rollback!=null)c.textContent=d.rollback;}).catch(function(){});}
sync();codecs();if(document.querySelector('[data-k]'))setInterval(poll,3000);
/* Remote buttons (HDMI-CEC): Learn waits for the next button the player receives (out<n>.cec_seq). Meanwhile the
player keeps that button for it (cec-learn): it doesn't act on it or pass it to the source. */
function cecRows(f){var x=f.querySelector('.cec-none');if(x)x.hidden=!!f.querySelector('.cec-row');}
function cecLearn(b){var row=b.closest('.cec-row'),f=b.closest('form'),n=f.dataset.cec,lab=row.querySelector('.cec-key'),
key=row.querySelector('input[name^=key_]'),t0=Date.now(),seq=null,old=lab.textContent;
function busy(on){f.querySelectorAll('[data-cec-learn]').forEach(function(x){x.disabled=on;});}
function hold(on){var c=f.querySelector('input[name=csrf]');return fetch('cec-learn',{method:'POST',credentials:'same-origin',
headers:{'Content-Type':'application/x-www-form-urlencoded'},
body:'csrf='+encodeURIComponent(c?c.value:'')+'&n='+encodeURIComponent(n)+'&on='+(on?1:0)}).catch(function(){});}
function done(t){lab.textContent=t;busy(false);hold(false);}
busy(true);hold(true);(function tick(){fetch('api/status',{credentials:'same-origin'}).then(function(r){
if(!r.ok||r.redirected||!/json/.test(r.headers.get('Content-Type')||''))throw new Error('signed out');return r.json();})
.then(function(d){var s=d['out'+n+'.cec_seq'],k=d['out'+n+'.cec_key'];
if(s==null){done(old);alert('The TV remote is not on for this screen yet: tick it in the settings above and save first.');return;}
if(seq!==null&&s!==seq&&k){var dup=false;f.querySelectorAll('input[name^=key_]').forEach(function(o){
if(o!==key&&o.value===k)dup=true;});if(dup){done(old);alert(d['out'+n+'.cec_name']+' is already mapped.');return;}
key.value=k;done(d['out'+n+'.cec_name']);return;}
if(seq===null)seq=s;var left=20-Math.floor((Date.now()-t0)/1000);
if(left<=0){done(key.value?old:'Nothing received (the TV may keep that button)');return;}
lab.textContent='Press a button on the remote… '+left;setTimeout(tick,400);})
.catch(function(){done(old);alert('This page is signed out (the device restarted, or the session ended): reload the page and try again.');});})();}
document.addEventListener('click',function(e){var b=e.target.closest('[data-cec-learn],[data-cec-remove],[data-cec-add]');
if(!b)return;var f=b.closest('form');if(b.hasAttribute('data-cec-learn'))return cecLearn(b);
if(b.hasAttribute('data-cec-remove')){b.closest('.cec-row').remove();return cecRows(f);}
var i=f.querySelectorAll('.cec-row').length;while(f.querySelector('[name=key_'+i+']'))i++;
var d=document.createElement('div');d.innerHTML=document.getElementById('cec-row-'+f.dataset.cec).innerHTML.replace(/__i__/g,i);
var row=d.firstChild;f.querySelector('.cec-rows').appendChild(row);cecRows(f);cecLearn(row.querySelector('[data-cec-learn]'));});
document.addEventListener('change',function(e){if(!e.target.matches('.cec-row select'))return;
e.target.closest('.cec-row').querySelectorAll('.cec-src').forEach(function(i){i.hidden=e.target.value!=='source';});});
/* Previews on view only (not on another tab, not an input's that is switched off). */
function thumbs(){document.querySelectorAll('img[data-thumb]').forEach(function(i){
if(document.hidden||!i.offsetParent)return;var n=new Image();n.onload=function(){i.src=n.src;i.classList.remove('none');};
n.onerror=function(){i.classList.add('none');};n.src='thumb/'+i.dataset.thumb+'.jpg?'+Date.now();});}
thumbs();setInterval(thumbs,2000);
/* An input's preview: per browser, off until switched on. */
function kept(k){try{return localStorage.getItem(k);}catch(e){return null;}}
function keep(k,v){try{if(v)localStorage.setItem(k,'1');else localStorage.removeItem(k);}catch(e){}}
document.querySelectorAll('input[data-preview]').forEach(function(c){var p=document.getElementById('pv-'+c.dataset.preview);
c.checked=!!kept('preview:'+c.dataset.preview);p.hidden=!c.checked;c.addEventListener('change',function(){
p.hidden=!c.checked;keep('preview:'+c.dataset.preview,c.checked);if(c.checked)thumbs();});});
document.querySelector('nav.tabs')&&document.querySelector('nav.tabs').addEventListener('click',function(){setTimeout(thumbs);});
document.addEventListener('submit',function(e){var m=e.target.dataset.confirm;if(m&&!confirm(m))e.preventDefault();});
var uf=document.getElementById('update-file');if(uf)uf.addEventListener('change',function(){
var f=uf.files[0],b=document.getElementById('update-button');b.disabled=true;if(!f)return;
var r=new FileReader();r.onload=function(){document.getElementById('update-data').value=r.result;b.disabled=false;};
r.readAsDataURL(f);});
var ul=document.getElementById('update-log');if(ul)setInterval(function(){fetch('update/log',{credentials:'same-origin'})
.then(function(r){return r.ok?r.json():null}).then(function(d){if(!d)return;var end=ul.scrollTop+ul.clientHeight>=ul.scrollHeight-20;
ul.textContent=d.log;if(end)ul.scrollTop=ul.scrollHeight;var t={running:'Installing… do not switch the device off.',
failed:'The update failed; the previous version is still running. See the log.',done:'Installed. The device is rebooting.'};
var st=document.querySelector('[data-k=update_state]');if(st&&t[d.state])st.textContent=t[d.state];}).catch(function(){});},2000);
var rf=document.getElementById('restore-file');if(rf)rf.addEventListener('change',function(){
var f=rf.files[0],b=document.getElementById('restore-button');b.disabled=true;if(!f)return;
var r=new FileReader();r.onload=function(){document.getElementById('restore-data').value=r.result;b.disabled=false;};
r.readAsText(f);});
/* The mixer's keys: the key pressed in a field is its value (named as keyName in mixer.js does). */
document.addEventListener('keydown',function(e){if(!e.target.matches||!e.target.matches('input[data-key]')||e.ctrlKey||e.altKey||e.metaKey||
/^(Tab|Shift|Control|Alt|Meta|CapsLock|NumLock)/.test(e.code))return;e.preventDefault();
var k=e.code.replace(/^(Key|Digit)/,'').replace(/^Numpad(\d|Enter)$/,'$1').toLowerCase();
e.target.value=k==='backspace'||k==='delete'?'':k.charAt(0).toUpperCase()+k.slice(1);});
/* The TVs' remote buttons of an input: the kind of device only for a Bluetooth remote; the Try buttons send one
 * through the sender, the way a TV's button goes (remote/test). */
document.addEventListener('change',function(e){if(!e.target.matches('select[data-remote]'))return;
var b=e.target.closest('form').querySelector('[data-remote-bt]');if(b)b.hidden=e.target.value!=='bluetooth';});
document.addEventListener('click',function(e){var b=e.target.closest('[data-remote-key]');if(!b)return;
var pad=b.closest('[data-remote-slot]'),said=pad.querySelector('[data-remote-said]'),c=document.querySelector('input[name=csrf]');
var f=new URLSearchParams({csrf:c?c.value:'',slot:pad.dataset.remoteSlot,key:b.dataset.remoteKey});
fetch('remote/test',{method:'POST',credentials:'same-origin',body:f}).then(function(r){
if(r.redirected){location.reload();return null;}return r.json();}).then(function(d){if(!d)return;
said.textContent=d.ok?'sent: '+b.title:(d.error||'not sent');}).catch(function(){said.textContent='no answer from the device';});});
