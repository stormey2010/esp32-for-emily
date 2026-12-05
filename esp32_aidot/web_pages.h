// The web UI. Everything is inline so the ESP32 serves it with no filesystem.
#pragma once

#include <Arduino.h>

static const char PAGE_STYLE[] PROGMEM = R"CSS(
:root{--bg:#f4f4f1;--card:#fff;--ink:#1d1d1b;--mute:#76766f;--line:#e2e2dc;--accent:#f2a93b;--accent-ink:#3b2a0c;--bad:#c2412d}
@media (prefers-color-scheme:dark){:root{--bg:#141413;--card:#1f1f1d;--ink:#ecebe6;--mute:#9a9992;--line:#2f2f2c;--accent:#f2b24f;--accent-ink:#2a1d06;--bad:#ef7a66}}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--ink);font:16px/1.4 system-ui,-apple-system,"Segoe UI",Roboto,sans-serif}
main{max-width:520px;margin:0 auto;padding:20px 16px 40px}
h1{font-size:22px;margin:4px 0 16px}
.card{background:var(--card);border:1px solid var(--line);border-radius:14px;padding:14px 16px;margin-bottom:12px}
.row{display:flex;align-items:center;gap:12px}
.name{flex:1;font-weight:600;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.dot{width:10px;height:10px;border-radius:50%;background:var(--line);flex:none}
.lit .dot{background:var(--accent);box-shadow:0 0 10px var(--accent)}
.off{opacity:.55}
button,.btn{font:inherit;border:1px solid var(--line);background:var(--card);color:var(--ink);border-radius:10px;padding:9px 14px;cursor:pointer;text-decoration:none;display:inline-block}
button:disabled{cursor:default;opacity:.6}
.tgl{min-width:84px;font-weight:600}
.lit .tgl{background:var(--accent);border-color:var(--accent);color:var(--accent-ink)}
input[type=range]{flex:1;accent-color:var(--accent);height:28px;margin:10px 0 0}
.pct{width:44px;text-align:right;color:var(--mute);margin-top:10px;font-variant-numeric:tabular-nums}
.bar{display:flex;gap:8px;margin-bottom:14px}.bar button{flex:1}
.msg{background:var(--card);border:1px solid var(--bad);color:var(--bad);border-radius:10px;padding:10px 12px;margin-bottom:12px}
.empty{color:var(--mute)}
footer{display:flex;gap:8px;flex-wrap:wrap;margin-top:22px}
label{display:block;font-size:14px;color:var(--mute);margin:14px 0 4px}
input[type=text],input[type=email],input[type=password],select{width:100%;font:inherit;padding:10px 12px;border-radius:10px;border:1px solid var(--line);background:var(--card);color:var(--ink)}
.primary{background:var(--accent);border-color:var(--accent);color:var(--accent-ink);font-weight:600;width:100%;margin-top:20px;padding:12px}
.hint{font-size:13px;color:var(--mute);margin:4px 0 0}
.danger{color:var(--bad)}
)CSS";

static const char PAGE_MAIN[] PROGMEM = R"HTML(<!doctype html><html><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>AiDot Lights</title><link rel="stylesheet" href="/style.css"></head><body><main>
<h1>Lights</h1>
<div id="msg" class="msg" hidden></div>
<div class="bar"><button onclick="all(1)">All on</button><button onclick="all(0)">All off</button></div>
<div id="list"><p class="empty">Loading…</p></div>
<p class="hint" id="kn"></p>
<footer><button id="rf" onclick="refresh()">Re-sync bulbs from AiDot</button><a class="btn" href="/knob">Knob</a><a class="btn" href="/setup">Settings</a></footer>
</main><script>
const $=s=>document.querySelector(s),list=$('#list');let bulbs=[];const pend={},busy={};
const api=p=>fetch(p,{method:'POST'}).then(r=>r.json()).catch(()=>({ok:false}));
async function poll(){try{render(await (await fetch('/api/state')).json())}catch(e){show('Lost connection to the ESP32…')}}
function show(t){$('#msg').textContent=t||'';$('#msg').hidden=!t}
function render(s){show(s.status);$('#kn').textContent=s.knob&&s.bulbs.length?'Knob controls: '+s.knob:'';
 if(!s.bulbs.length){list.innerHTML='<p class="empty">No bulbs yet. Check Settings, or press “Re-sync bulbs”.</p>';bulbs=[];return}
 if(bulbs.length!==s.bulbs.length||!list.querySelector('.card'))build(s.bulbs);
 s.bulbs.forEach(update);bulbs=s.bulbs}
function build(bs){list.innerHTML=bs.map((b,i)=>`<div class="card" id="c${i}"><div class="row"><span class="dot"></span><span class="name"></span><button class="tgl" onclick="toggle(${i})"></button></div><div class="row"><input type="range" min="1" max="100" oninput="slide(${i},this.value)"><span class="pct"></span></div></div>`).join('')}
function update(b,i){const c=$('#c'+i);c.querySelector('.name').textContent=b.name;c.classList.toggle('off',!b.online);c.classList.toggle('lit',b.online&&b.on);
 const t=c.querySelector('.tgl');t.textContent=b.online?(b.on?'On':'Off'):'Offline';t.disabled=!b.online;
 const r=c.querySelector('input');r.disabled=!b.online;if(!busy[i]){r.value=b.bri;c.querySelector('.pct').textContent=b.bri+'%'}}
function toggle(i){const on=bulbs[i].on?0:1;bulbs[i].on=!!on;update(bulbs[i],i);api(`/api/set?i=${i}&on=${on}`).then(poll)}
function all(on){api('/api/set?i=all&on='+on).then(poll)}
function slide(i,v){$('#c'+i+' .pct').textContent=v+'%';pend[i]=v;if(!busy[i])flush(i)}
function flush(i){if(pend[i]==null){busy[i]=0;return}const v=pend[i];pend[i]=null;busy[i]=1;api(`/api/set?i=${i}&bri=${v}`);setTimeout(()=>flush(i),250)}
async function refresh(){const b=$('#rf');b.disabled=true;b.textContent='Syncing…';const r=await api('/api/refresh');b.disabled=false;b.textContent='Re-sync bulbs from AiDot';bulbs=[];poll()}
poll();setInterval(poll,2000);
</script></body></html>)HTML";

static String htmlEscape(const String& s) {
  String o;
  o.reserve(s.length() + 8);
  for (char c : s) {
    switch (c) {
      case '&': o += F("&amp;"); break;
      case '<': o += F("&lt;"); break;
      case '>': o += F("&gt;"); break;
      case '"': o += F("&quot;"); break;
      case '\'': o += F("&#39;"); break;
      default: o += c;
    }
  }
  return o;
}

static String pageHead(const char* title) {
  String h = F("<!doctype html><html><head><meta charset=\"utf-8\">"
               "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>");
  h += title;
  h += F("</title><link rel=\"stylesheet\" href=\"/style.css\"></head><body><main>");
  return h;
}
