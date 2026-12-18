
(function(){var root=document.getElementById('mixer');if(!root)return;var csrf=root.dataset.csrf,busy=false,
msg=document.getElementById('mix-msg'),cut=document.getElementById('mix-cut'),ovl=document.getElementById('mix-ovl'),
auto=document.getElementById('mix-auto'),blank=document.getElementById('mix-blank'),
frz=document.getElementById('mix-freeze'),behind=document.getElementById('mix-behind'),
keys=JSON.parse(root.dataset.keys),press={cut:cut,auto:auto,overlay:ovl,blank:blank,freeze:frz};
function show(d){if(!d||d.program==null)return;root.querySelectorAll('.mix-src').forEach(function(b){var k=+b.dataset.src;
b.classList.toggle('on',b.dataset.bus==='program'?k===d.program:k===d.preview);});
ovl.classList.toggle('on',!!d.overlay);ovl.setAttribute('aria-pressed',d.overlay?'true':'false');
blank.classList.toggle('on',!!d.blank);blank.setAttribute('aria-pressed',d.blank?'true':'false');
frz.classList.toggle('on',!!d.freeze);frz.setAttribute('aria-pressed',d.freeze?'true':'false');
frz.textContent=d.freeze?'FROZEN':'FREEZE';behind.hidden=!d.behind;
(d.sources||[]).forEach(function(s){root.querySelectorAll('[data-state="'+s.source+'"]').forEach(function(el){
el.textContent=s.state;el.className='mix-state'+(s.state==='live'?' live':'');});});}
/* A key's name in the settings (MIXER_KEYS in mixer.py); the number pad's digits and Enter are the main ones. */
function keyName(c){return c.replace(/^(Key|Digit)/,'').replace(/^Numpad(\d|Enter)$/,'$1').toLowerCase();}
function say(t){msg.textContent=t||'';}
function send(p){if(busy)return;busy=true;var f=new URLSearchParams(p);f.set('csrf',csrf);
fetch('/mixer/set',{method:'POST',credentials:'same-origin',body:f}).then(function(r){
if(r.redirected||r.status===401){location.href='/login?next=/mixer';return null;}
return r.json().then(function(d){if(!r.ok){say(d.error||('Error '+r.status));return null;}say('');return d;});})
.then(function(d){if(d)show(d);}).catch(function(){say('No answer from the device.');})
.then(function(){busy=false;});}
function poll(){if(document.hidden)return;fetch('/mixer/state',{credentials:'same-origin'}).then(function(r){
if(r.status===401){location.href='/login?next=/mixer';return null;}return r.ok?r.json():null;})
.then(function(d){if(d&&!busy)show(d);}).catch(function(){});}
root.addEventListener('click',function(e){var b=e.target.closest('.mix-src');if(b){var p={};p[b.dataset.bus]=b.dataset.src;send(p);}});
cut.addEventListener('click',function(){send({cut:'1'});});
ovl.addEventListener('click',function(){send({overlay:'toggle'});});
auto.addEventListener('click',function(){send({auto:'1'});});
blank.addEventListener('click',function(){send({blank:'toggle'});});
frz.addEventListener('click',function(){send({freeze:'toggle'});});
document.addEventListener('keydown',function(e){if(e.ctrlKey||e.altKey||e.metaKey||/^(INPUT|SELECT|TEXTAREA)$/.test(e.target.tagName))return;
var k=keyName(e.code),a=keys[k]||(k==='enter'?'cut':''),m=/^src([0-9]+)$/.exec(a);if(!a)return;e.preventDefault();if(e.repeat)return;
if(m){var p={};p[e.shiftKey?'program':'preview']=m[1];send(p);}else if(!press[a].disabled)press[a].click();});
poll();setInterval(poll,1000);document.addEventListener('visibilitychange',poll);})();
