package main

// ui.go - the single-page control surface served at "/".
//
// Video+audio arrive over WebRTC (one POST of an SDP offer to /api/offer), so the
// page needs no plugins and works on a phone on the same LAN. Controls are plain
// query-string calls to /api/controls, /api/ptz, /api/daynight and /api/record.
//
// Talk-back renegotiates: pressing Talk connects again with the microphone
// attached, which is simpler and more reliable than renegotiating a live session
// with pion on the other end.

// uiCSS is shared by every page this server serves (ui.go, recordings.go), so
// the two cannot drift apart in look or in the auth/header conventions.
const uiCSS = `
 body{font:15px/1.4 system-ui,sans-serif;margin:0;background:#0f1113;color:#e6e6e6}
 header{padding:14px 18px;background:#171a1d;border-bottom:1px solid #262b2f;display:flex;align-items:center;gap:18px}
 h1{font-size:16px;margin:0;font-weight:600}
 nav{display:flex;gap:6px;margin-left:auto}
 nav a{padding:6px 12px;border-radius:7px;border:1px solid transparent;color:#9aa4ad;text-decoration:none;font-size:14px}
 nav a:hover{background:#22282d;color:#e6e6e6}
 nav a.on{background:#2a3138;border-color:#39424b;color:#e6e6e6}
 main{max-width:1100px;margin:0 auto;padding:18px;display:grid;gap:18px;grid-template-columns:minmax(0,1fr)}
 @media(min-width:900px){main.wide{grid-template-columns:minmax(0,2fr) minmax(0,1fr)}}
 .card{background:#171a1d;border:1px solid #262b2f;border-radius:10px;padding:14px}
 video{width:100%;border-radius:8px;background:#000;aspect-ratio:16/9}
 button{background:#2a3138;color:#e6e6e6;border:1px solid #39424b;border-radius:7px;padding:7px 12px;cursor:pointer;font:inherit}
 button:hover{background:#333c45}
 button.primary{background:#2f6f4f;border-color:#3f8b63}
 button.live{background:#8b2f2f;border-color:#b23f3f}
 button:disabled{opacity:.45;cursor:not-allowed}
 .row{display:flex;gap:10px;align-items:center;margin:8px 0;flex-wrap:wrap}
 .muted{color:#9aa4ad;font-size:13px}
 .warn{color:#e0a040;font-size:13px}
 label{min-width:118px;color:#9aa4ad;font-size:13px}
 input[type=range]{flex:1;min-width:120px}
 select{flex:1;background:#2a3138;color:#e6e6e6;border:1px solid #39424b;border-radius:7px;padding:6px}
 .pad{display:grid;grid-template-columns:repeat(3,54px);gap:6px;justify-content:center}
 .pad button{padding:10px 0}
 code{color:#8ec07c}
 a{color:#8ec07c}
 a.btn{padding:6px 12px;border-radius:7px;border:1px solid #39424b;background:#2a3138;color:#e6e6e6;text-decoration:none;font-size:14px}
 a.btn:hover{background:#333c45}
 #status{font-size:13px;color:#9aa4ad}
 .clip{display:flex;gap:10px;align-items:center;padding:8px 0;border-bottom:1px solid #22282d;flex-wrap:wrap}
 .clip:last-child{border-bottom:0}
 .clip .when{flex:1 1 auto;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;font-size:14px}
 .clip .size{width:70px;text-align:right;color:#9aa4ad;font-size:13px}
 /* On a phone the row cannot hold a timestamp and four buttons: the timestamp
  * takes its own line instead of being squeezed to an ellipsis. */
 @media(max-width:560px){
  .clip .when{flex:1 0 100%}
  .clip .size{flex:1;width:auto;text-align:left}
 }
 button.danger{background:#4a2020;border-color:#6d3030}
 button.danger:hover{background:#5c2727}
 .clips{max-height:60vh;overflow-y:auto;overflow-x:hidden}
`

const uiHTML = `<!doctype html>
<html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>eufy C220 - own stack</title>
<style>` + uiCSS + `</style></head><body>
<header><h1>eufy Indoor Cam C220 &mdash; own stack</h1>
 <nav><a href="/" class="on">Live</a><a href="/recordings">Recordings</a></nav>
</header>
<main class="wide">
 <div class="card">
  <video id="v" autoplay playsinline controls></video>
  <div class="row">
   <button id="start" class="primary">Start stream</button>
   <button id="talk">Talk</button>
   <button id="mute">Mute</button>
   <input id="vol" type="range" min="0" max="100" value="100" title="playback volume">
  </div>
  <div class="row">
   <a id="snap" href="/snapshot.jpg" target="_blank">snapshot (JPEG)</a>
   <span class="muted" id="state">not connected</span>
  </div>
  <p class="muted">RTSP stream: <code id="rtsp"></code></p>
 </div>

 <div class="card">
  <div class="row"><b>Microphone</b></div>
  <div class="row"><label>digital volume</label><input id="micvol" type="range" min="0" max="255" value="225"></div>
  <div class="row"><label>ALC</label><input id="micalc" type="range" min="0" max="31" value="20"></div>
  <div class="row"><label>mic gain</label><input id="micgain" type="range" min="0" max="3" value="2"></div>

  <div class="row" style="margin-top:16px"><b>Night mode</b></div>
  <div class="row"><label>IR-cut filter</label>
    <select id="dn">
      <option value="auto">auto (light level)</option><option value="day">day (filter in)</option><option value="night">night (IR on)</option>
    </select></div>

  <div class="row" style="margin-top:16px"><b>Speaker</b></div>
  <div class="row"><label>lineout volume</label><input id="spkvol" type="range" min="0" max="25" value="25"></div>

  <div class="row" style="margin-top:16px"><b>Pan / tilt</b></div>
  <div class="pad">
   <span></span><button data-ptz="up">&#9650;</button><span></span>
   <button data-ptz="left">&#9664;</button><button data-ptz="stop">&#9632;</button><button data-ptz="right">&#9654;</button>
   <span></span><button data-ptz="down">&#9660;</button><span></span>
  </div>
  <div class="row" style="justify-content:center"><button data-ptz="home" data-axis="2">&#8962; home both</button><button data-ptz="pos">read position</button></div>
  <p class="muted" id="ptznote">Homing drives the axis past zero and needs the mechanism to stall at the stop; on a stripped camera it never completes and blocks that axis until the module is reloaded.</p>
  <p class="muted" id="status">loading status&hellip;</p>
 </div>
</main>
<script>
const $ = s => document.querySelector(s);
$('#rtsp').textContent = 'rtsp://' + location.hostname + ':8554/cam0';

let pc = null, audioEl = null, micStream = null, talking = false;

async function connect(withMic) {
  if (pc) { pc.close(); pc = null; }
  $('#state').textContent = withMic ? 'connecting (mic attached)...' : 'connecting...';
  pc = new RTCPeerConnection({iceServers: []});
  pc.onconnectionstatechange = () => { $('#state').textContent = pc.connectionState + (talking ? ' (talk)' : ''); };
  pc.ontrack = ev => {
    if (ev.track.kind === 'video') {
      const v = $('#v'); v.srcObject = ev.streams[0]; v.muted = true;
      v.play().catch(e => { $('#state').textContent = 'play blocked: ' + e.message; });
    } else {
      if (!audioEl) { audioEl = new Audio(); audioEl.autoplay = true; }
      audioEl.srcObject = ev.streams[0];
      audioEl.volume = $('#vol').value / 100;
      audioEl.play().catch(e => { $('#state').textContent = 'audio blocked: ' + e.message; });
    }
  };
  pc.addTransceiver('video', {direction: 'recvonly'});
  pc.addTransceiver('audio', {direction: 'recvonly'});
  const tx = pc.addTransceiver('audio', {direction: 'sendrecv'});
  if (withMic && micStream) await tx.sender.replaceTrack(micStream.getAudioTracks()[0]);
  const offer = await pc.createOffer();
  await pc.setLocalDescription(offer);
  const res = await fetch('/api/offer', {method:'POST', body: offer.sdp});
  if (!res.ok) { $('#state').textContent = 'offer failed: ' + await res.text(); return; }
  await pc.setRemoteDescription({type:'answer', sdp: await res.text()});
  $('#start').disabled = true;
  talking = withMic;
  $('#talk').classList.toggle('live', withMic);
  $('#talk').textContent = withMic ? 'Stop talk' : 'Talk';
}

$('#start').onclick = () => connect(false);
$('#talk').onclick = async () => {
  if (talking) {
    if (micStream) micStream.getTracks().forEach(t => t.stop());
    micStream = null;
    await connect(false);
    return;
  }
  try {
    // No echo cancellation / noise suppression: the camera runs half-duplex and
    // mutes its uplink while it plays, so there is nothing to cancel. Worse, the
    // talk-back path has a few hundred ms of latency, which is far more than the
    // browser's AEC can align with - it then treats the user's own voice as echo
    // and guts it, which is heard as "garbled, I cannot hear myself".
    micStream = await navigator.mediaDevices.getUserMedia({audio: {
      echoCancellation: false, noiseSuppression: false, autoGainControl: false,
      channelCount: 1
    }});
  } catch (e) { $('#state').textContent = 'mic denied: ' + e.message; return; }
  await connect(true);
};
$('#mute').onclick = () => {
  if (!audioEl) return;
  audioEl.muted = !audioEl.muted;
  $('#mute').textContent = audioEl.muted ? 'Unmute' : 'Mute';
};
$('#vol').oninput = e => { if (audioEl) audioEl.volume = e.target.value / 100; };

let t = null;
const push = (params) => fetch('/api/controls?' + new URLSearchParams(params))
  .then(r => r.ok ? r.text() : r.text().then(t => { throw new Error(t) }))
  .catch(e => $('#status').textContent = 'control failed: ' + e.message);
const slider = (id, param) => {
  $('#' + id).oninput = e => {
    clearTimeout(t);
    t = setTimeout(() => { $('#status').textContent = param + ' = ' + e.target.value; push({[param]: e.target.value}); }, 120);
  };
};
slider('micvol','mic.vol'); slider('micalc','mic.alc'); slider('micgain','mic.gain'); slider('spkvol','spk.vol');

$('#dn').onchange = e => fetch('/api/daynight?mode=' + e.target.value)
  .then(r => r.ok ? r.text() : r.text().then(t => { throw new Error(t) }))
  .then(() => $('#status').textContent = 'night mode: ' + e.target.value)
  .catch(err => $('#status').textContent = err.message);

document.querySelectorAll('[data-ptz]').forEach(b => b.onclick = () => {
  fetch('/api/ptz?cmd=' + b.dataset.ptz + (b.dataset.axis ? '&axis=' + b.dataset.axis : ''))
    .then(r => r.ok ? r.text() : r.text().then(t => { throw new Error(t) }))
    .then(t => $('#ptznote').textContent = 'sent ' + b.dataset.ptz + ' -> ' + t.slice(0, 160))
    .catch(e => $('#ptznote').textContent = e.message);
});

setInterval(() => fetch('/api/status').then(r => r.json()).then(s => {
  if (s.daynight) $('#dn').value = s.daynight;
  $('#status').textContent = s.state + ' | video ' + s.access_units + ' AUs, audio ' + s.audio_packets +
    ' pkts | night ' + s.daynight + ' | rec ' + (s.recording ? 'on' : 'off') +
    ' | uptime ' + s.uptime_s + 's';
}).catch(() => {}), 3000);
</script></body></html>`
