/* Microphone -> 8 kHz mu-law, on the audio render thread.
 *
 * This exists because ScriptProcessorNode runs on the main thread: on a phone
 * the WebView is busy (rendering a dashboard), buffers arrive late and in
 * bursts, and the camera plays exactly what it is handed - which is heard as
 * choppy audio with correct-sounding words in between. An AudioWorklet runs at
 * real-time priority in the audio thread, so one 128-frame block every 2.7 ms is
 * the only schedule the audio ever sees.
 *
 * Output: one 1600-byte mu-law message (200 ms at 8 kHz) per postMessage.
 */

const SR = 8000;
const CHUNK = 1600;

function muLawSample(v) {
  let s = Math.round(v);
  let sign = 0;
  if (s < 0) { s = -s; sign = 0x80; }
  if (s > 32635) s = 32635;
  s += 0x84;
  let exp = 7;
  for (let mask = 0x4000; exp > 0 && (s & mask) === 0; mask >>= 1) exp--;
  return ~(sign | (exp << 4) | ((s >> (exp + 3)) & 0x0f)) & 0xff;
}

class PttProcessor extends AudioWorkletProcessor {
  constructor() {
    super();
    this.step = sampleRate / SR;
    this.pos = 0;
    this.out = new Uint8Array(CHUNK);
    this.n = 0;
    this.running = false;
    this.port.onmessage = (ev) => {
      if (ev.data === "start") this.running = true;
      else if (ev.data === "stop") { this.running = false; this.n = 0; }
    };
  }

  process(inputs) {
    const ch = inputs[0] && inputs[0][0];
    if (!ch || !this.running) return true;

    // Box-filter downsample: average every input sample belonging to one output
    // sample. Point-sampling 48 kHz folds everything above 4 kHz back into the
    // voice band and sounds metallic.
    while (this.pos < ch.length) {
      const start = Math.floor(this.pos);
      const end = Math.min(ch.length, Math.floor(this.pos + this.step));
      let sum = 0;
      let count = 0;
      for (let i = start; i < end; i++) { sum += ch[i]; count++; }
      const sample = count ? Math.max(-1, Math.min(1, sum / count)) * 32767 : 0;
      this.out[this.n++] = muLawSample(sample);
      if (this.n === CHUNK) {
        const copy = this.out;
        this.out = new Uint8Array(CHUNK);
        this.n = 0;
        this.port.postMessage(copy.buffer, [copy.buffer]);
      }
      this.pos += this.step;
    }
    this.pos -= ch.length;
    return true;
  }
}

registerProcessor("c220-ptt", PttProcessor);
