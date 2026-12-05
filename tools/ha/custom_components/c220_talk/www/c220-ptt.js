/* Push-to-talk for the eufy C220.
 *
 * Hold the button, the microphone streams to the camera's speaker. The audio
 * never leaves Home Assistant's origin: it is POSTed to /api/c220_talk/stream,
 * which the integration relays to the camera. That is deliberate - a page served
 * over https cannot post to http://<camera>, and the camera's own certificate is
 * self-signed, so talking to it directly would need a cert exception on every
 * device.
 *
 * The camera wants G.711 mu-law at 8 kHz. The browser hands us float PCM at
 * 44.1/48 kHz, so this does the downsample (box filter, same as the camera does
 * for WAV) and the mu-law encode here, and sends 200 ms pieces.
 */

const SR = 8000;
const CHUNK = 1600; // 200 ms of mu-law at 8 kHz

function muLaw(samples) {
  const out = new Uint8Array(samples.length);
  const BIAS = 0x84, CLIP = 32635;
  for (let i = 0; i < samples.length; i++) {
    let s = Math.round(samples[i]);
    let sign = 0;
    if (s < 0) { s = -s; sign = 0x80; }
    if (s > CLIP) s = CLIP;
    s += BIAS;
    let exp = 7;
    for (let mask = 0x4000; exp > 0 && (s & mask) === 0; mask >>= 1) exp--;
    out[i] = ~(sign | (exp << 4) | ((s >> (exp + 3)) & 0x0f)) & 0xff;
  }
  return out;
}

/* Box-filter downsample to 8 kHz. Linear interpolation would point-sample a
 * 48 kHz stream and fold everything above 4 kHz back into the voice band. */
class Resampler {
  constructor(inRate) { this.step = inRate / SR; this.pos = 0; this.prev = 0; }
  process(input) {
    const out = [];
    let pos = this.pos;
    while (pos < input.length) {
      const i0 = Math.floor(pos);
      let sum = 0, n = 0;
      const end = Math.min(input.length, Math.floor(pos + this.step));
      for (let i = i0; i < end; i++) { sum += input[i]; n++; }
      out.push(n ? (sum / n) * 32767 : 0);
      pos += this.step;
    }
    this.pos = pos - input.length;
    return Float32Array.from(out);
  }
}

class C220PushToTalk extends HTMLElement {
  setConfig(config) { this._config = config || {}; }

  set hass(hass) {
    this._hass = hass;
    if (this._ready) this._render();
  }

  connectedCallback() { this._ready = true; this._render(); }
  disconnectedCallback() { this._shutdown(); }

  getCardSize() { return 3; }

  static getStubConfig() { return {}; }

  // ---- UI ------------------------------------------------------------
  _render() {
    if (!this._root) {
      this._root = this.attachShadow({ mode: "open" });
      this._root.innerHTML = `
        <style>
          :host { display:block; }
          ha-card { padding:14px; }
          .title { font-weight:600; margin-bottom:10px; color:var(--primary-text-color); }
          button.talk {
            width:100%; padding:22px 12px; border-radius:12px; border:1px solid var(--divider-color);
            background:var(--card-background-color); color:var(--primary-text-color);
            font:inherit; font-size:16px; font-weight:600; cursor:pointer;
            touch-action:none; -webkit-user-select:none; user-select:none;
          }
          button.talk.live { background:var(--error-color,#b23f3f); color:#fff; border-color:transparent; }
          button.talk:disabled { opacity:.5; cursor:not-allowed; }
          .bar { height:6px; margin-top:10px; border-radius:3px; background:var(--divider-color); overflow:hidden; }
          .bar > div { height:100%; width:0%; background:var(--primary-color); transition:width .08s linear; }
          .status { margin-top:8px; font-size:13px; color:var(--secondary-text-color); }
        </style>
        <ha-card>
          <div class="title">${this._config.title || "Talk through the camera"}</div>
          <button class="talk" id="btn">Hold to talk</button>
          <div class="bar"><div id="level"></div></div>
          <div class="status" id="status">idle</div>
        </ha-card>`;
      const btn = this._root.getElementById("btn");
      const down = (e) => { e.preventDefault(); this._start(); };
      const up = (e) => { e.preventDefault(); this._stop(); };
      btn.addEventListener("pointerdown", down);
      btn.addEventListener("pointerup", up);
      btn.addEventListener("pointercancel", up);
      btn.addEventListener("pointerleave", up);
      btn.addEventListener("keydown", (e) => { if (e.code === "Space" && !e.repeat) { e.preventDefault(); this._start(); } });
      btn.addEventListener("keyup", (e) => { if (e.code === "Space") { e.preventDefault(); this._stop(); } });
      this._btn = btn;
      this._statusEl = this._root.getElementById("status");
      this._levelEl = this._root.getElementById("level");
    }
  }

  _status(text) { if (this._statusEl) this._statusEl.textContent = text; }

  // ---- audio ---------------------------------------------------------
  async _start() {
    if (this._talking) return;
    this._talking = true;
    this._btn.classList.add("live");
    this._btn.textContent = "Talking - release to stop";
    this._status("requesting microphone");
    try {
      this._stream = await navigator.mediaDevices.getUserMedia({
        audio: { echoCancellation: true, noiseSuppression: true, autoGainControl: true, channelCount: 1 },
      });
    } catch (err) {
      this._fail(`microphone unavailable: ${err.message || err}`);
      return;
    }

    this._ctx = new (window.AudioContext || window.webkitAudioContext)();
    // Autoplay policy: a context created without a trusted gesture stays
    // suspended and no audio callbacks ever fire, which looks exactly like a
    // dead button. Not awaited: resume() can stay pending indefinitely when the
    // page has not been interacted with, and the button must still report.
    if (this._ctx.state === "suspended") { this._ctx.resume().catch(() => {}); }
    const src = this._ctx.createMediaStreamSource(this._stream);
    this._src = src;

    const worklet = await this._startWorklet(src);
    if (!worklet) {
      // Older webview: ScriptProcessor. Works, but on the main thread, so a busy
      // dashboard turns into late, bursty buffers - and the camera plays exactly
      // what it is handed.
      const proc = this._ctx.createScriptProcessor(4096, 1, 1);
      this._rs = new Resampler(this._ctx.sampleRate);
      this._pending = new Uint8Array(0);
      proc.onaudioprocess = (ev) => this._onAudio(ev.inputBuffer.getChannelData(0));
      src.connect(proc);
      proc.connect(this._ctx.destination); // silent: the node needs a sink to run
      this._proc = proc;
    }

    this._openSender();
    this._status("live");
  }

  /* The audio thread does the resample and the mu-law encode, so the frames do
   * not depend on how busy the page is. Returns false when the webview has no
   * AudioWorklet and the caller should fall back. */
  async _startWorklet(src) {
    if (!this._ctx.audioWorklet) return false;
    let url;
    try {
      const u = new URL("c220-ptt-worklet.js", import.meta.url);
      url = u.pathname + u.search; // keep the ?v= that the module was loaded with
    } catch (e) {
      url = "/c220_talk/c220-ptt-worklet.js";
    }
    try {
      await this._ctx.audioWorklet.addModule(url);
      const node = new AudioWorkletNode(this._ctx, "c220-ptt", { numberOfOutputs: 1, outputChannelCount: [1] });
      node.port.onmessage = (ev) => { this._queue(new Uint8Array(ev.data)); };
      node.port.postMessage("start");
      src.connect(node);
      node.connect(this._ctx.destination); // the node emits silence; it needs a sink to run
      this._node = node;
      return true;
    } catch (err) {
      this._status(`worklet unavailable (${err.message || err}), using the main thread`);
      return false;
    }
  }

  _onAudio(input) {
    if (!this._talking) return;
    let peak = 0;
    for (let i = 0; i < input.length; i++) peak = Math.max(peak, Math.abs(input[i]));
    if (this._levelEl) this._levelEl.style.width = `${Math.min(100, peak * 140)}%`;

    const pcm = this._rs.process(input);
    const enc = muLaw(pcm);
    const merged = new Uint8Array(this._pending.length + enc.length);
    merged.set(this._pending, 0);
    merged.set(enc, this._pending.length);
    let off = 0;
    while (merged.length - off >= CHUNK) {
      this._queue(merged.slice(off, off + CHUNK));
      off += CHUNK;
    }
    this._pending = merged.slice(off);
  }

  _queue(bytes) { this._sendQueue = this._sendQueue.then(() => this._send(bytes)).catch(() => {}); }

  /* A websocket, not a POST per chunk. Measured: one request per 200 ms forces a
   * full round trip between pieces, and every gap drains the camera's FIFO -
   * audible as chopped, clipped words. Over the socket the frames flow as the
   * microphone produces them and Home Assistant keeps ONE request to the camera
   * open, so the codec's drain rate is the only clock. */
  _token() {
    try {
      if (this._hass && this._hass.auth && this._hass.auth.data && this._hass.auth.data.access_token) {
        return this._hass.auth.data.access_token;
      }
      const raw = localStorage.getItem("hassTokens");
      if (raw) return JSON.parse(raw).access_token || "";
    } catch (e) { /* fall through */ }
    return "";
  }

  _openSender() {
    const scheme = location.protocol === "https:" ? "wss:" : "ws:";
    let url = `${scheme}//${location.host}/api/c220_talk/ws`;
    const tok = this._token();
    if (tok) url += `?access_token=${encodeURIComponent(tok)}`;

    this._sendQueue = Promise.resolve();
    this._wsReady = false;
    this._early = [];
    try {
      this._ws = new WebSocket(url);
    } catch (err) {
      this._fail(`cannot open the audio channel: ${err.message || err}`);
      return;
    }
    this._ws.binaryType = "arraybuffer";
    this._ws.onopen = () => {
      this._wsReady = true;
      for (const chunk of this._early) { try { this._ws.send(chunk); } catch (e) {} }
      this._early = [];
    };
    this._ws.onclose = () => {
      this._wsReady = false;
      if (this._talking) this._fail("audio channel closed");
    };
    this._ws.onerror = () => { if (this._talking) this._status("audio channel error"); };
  }

  _send(bytes) {
    if (this._ws && this._wsReady) {
      try { this._ws.send(bytes); } catch (e) { this._early.push(bytes); }
      return Promise.resolve();
    }
    if (this._talking) {
      // Audio produced before the socket finished opening (a few hundred ms).
      if (this._early.length < 40) this._early.push(bytes);
    }
    return Promise.resolve();
  }

  _fail(msg) {
    this._status(msg);
    this._stop();
  }

  _stop() {
    if (!this._talking) return;
    this._talking = false;
    this._btn.classList.remove("live");
    this._btn.textContent = "Hold to talk";
    if (this._levelEl) this._levelEl.style.width = "0%";

    this._shutdown();
    this._status("idle");
  }

  _shutdown() {
    if (this._node) {
      try { this._node.port.postMessage("stop"); } catch (e) {}
      try { this._node.disconnect(); } catch (e) {}
      this._node = null;
    }
    if (this._proc) { try { this._proc.disconnect(); } catch (e) {} this._proc = null; }
    if (this._src) { try { this._src.disconnect(); } catch (e) {} this._src = null; }
    if (this._ctx) { try { this._ctx.close(); } catch (e) {} this._ctx = null; }
    if (this._stream) { this._stream.getTracks().forEach((t) => t.stop()); this._stream = null; }
    if (this._ws) {
      try { this._ws.onclose = null; this._ws.close(); } catch (e) {}
      this._ws = null;
      this._wsReady = false;
    }
    this._early = [];
    this._pending = new Uint8Array(0);
  }
}

customElements.define("c220-push-to-talk", C220PushToTalk);

window.customCards = window.customCards || [];
window.customCards.push({
  type: "c220-push-to-talk",
  name: "eufy C220 push-to-talk",
  description: "Hold to speak through the camera's speaker.",
});
