package main

// recordings.go - the second page of the UI: the SD card's recordings, split out
// of the live view because the list grows without bound (48 clips after a night
// of testing) and buried the camera controls it used to sit next to.
//
// Everything it needs already existed: /api/record lists segments and toggles
// the recorder, /record/<name>.mp4 muxes a raw Annex-B segment into something a
// browser can decode (no browser plays the .h264 the camera writes).

const recordingsHTML = `<!doctype html>
<html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>eufy C220 - recordings</title>
<style>` + uiCSS + `</style></head><body>
<header><h1>eufy Indoor Cam C220 &mdash; recordings</h1>
 <nav><a href="/">Live</a><a href="/recordings" class="on">Recordings</a></nav>
</header>
<main>
 <div class="card">
  <div class="row">
   <button id="toggle">recording: ?</button>
   <button id="refresh">refresh</button>
   <span class="muted" id="sum"></span>
   <span class="muted" id="space"></span>
  </div>
  <p class="muted" style="margin:0">Segments are raw H.264 on the SD card, split when the recorder
   restarts. <b>play</b> muxes the one you pick into MP4 on the camera the first time
   (a few seconds for a long segment), so a click can feel slow; <b>download</b> is the
   same file. <b>delete</b> removes the clip from the card for good. The recorder keeps
   the newest clips and deletes the oldest on its own.</p>
  <p class="muted" id="err"></p>
 </div>

 <div class="card">
  <video id="player" controls playsinline style="display:none"></video>
  <div id="list" class="clips muted">loading&hellip;</div>
 </div>
</main>
<script>
const $ = s => document.querySelector(s);

function human(n) {
  if (n > 1e9) return (n / 1e9).toFixed(1) + ' GB';
  if (n > 1e6) return (n / 1e6).toFixed(1) + ' MB';
  return Math.round(n / 1e3) + ' kB';
}

let recording = false;

function render(j) {
  recording = j.enabled;
  $('#toggle').textContent = 'recording: ' + (recording ? 'on' : 'off');
  $('#toggle').className = recording ? 'live' : '';
  const segs = j.segments || [];
  let total = 0;
  segs.forEach(s => total += s.size);
  $('#sum').textContent = segs.length
    ? segs.length + ' clips, ' + human(total) + ', newest ' + new Date(segs[segs.length - 1].time).toLocaleString()
    : 'nothing recorded yet';

  // What is left on the card, not just what the clips weigh: the recorder prunes
  // by clip count, and the card also carries the binaries, the logs and the mp4
  // cache.
  const space = $('#space');
  if (j.total > 0) {
    const pct = Math.round(100 * (j.total - j.free) / j.total);
    space.textContent = human(j.free) + ' free of ' + human(j.total) + ' (' + pct + '% used)';
    space.className = j.free < 1e9 ? 'warn' : 'muted';
    space.title = j.free < 1e9 ? 'under 1 GB left' : '';
  } else {
    space.textContent = '';
  }

  const list = $('#list');
  if (!segs.length) {
    list.className = 'clips muted';
    list.textContent = recording ? 'nothing yet - the recorder writes a segment every few minutes'
                                : 'recording is off';
    return;
  }
  list.className = 'clips';
  list.innerHTML = '';
  // Newest first. Capped so a card with thousands of segments cannot stall the
  // page; the count above still tells the truth about what is on the card.
  segs.slice(-300).reverse().forEach(s => {
    const row = document.createElement('div');
    row.className = 'clip';

    const when = document.createElement('span');
    when.className = 'when';
    when.textContent = new Date(s.time).toLocaleString();

    const size = document.createElement('span');
    size.className = 'size';
    size.textContent = human(s.size);

    const mp4 = s.name.replace(/\.h264$/, '.mp4');
    const play = document.createElement('button');
    play.textContent = 'play';
    play.onclick = () => {
      const v = $('#player');
      v.src = '/record/' + mp4;
      v.style.display = 'block';
      v.play().catch(e => { $('#err').textContent = 'play blocked: ' + e.message; });
    };

    const dl = document.createElement('a');
    dl.className = 'btn';
    dl.href = '/record/' + mp4;
    dl.download = mp4;
    dl.textContent = 'download';

    const del = document.createElement('button');
    del.className = 'danger';
    del.textContent = 'delete';
    del.title = 'delete ' + s.name + ' from the card';
    del.onclick = () => {
      if (!confirm('Delete ' + s.name + ' (' + human(s.size) + ')?\n\nThis removes the clip from the SD card.')) return;
      del.disabled = true;
      fetch('/record/' + s.name, {method: 'DELETE'})
        .then(r => r.ok ? load() : r.text().then(t => { throw new Error(t.trim()); }))
        .catch(e => { del.disabled = false; $('#err').textContent = 'delete failed: ' + e.message; });
    };

    row.append(when, size, play, dl, del);
    list.append(row);
  });
  if (segs.length > 300)
    list.insertAdjacentHTML('beforeend', '<p class="muted">showing the newest 300 of ' + segs.length + '</p>');
}

function load(setOn) {
  const q = setOn === undefined ? '' : '?on=' + setOn;
  $('#err').textContent = '';
  return fetch('/api/record' + q)
    .then(r => r.ok ? r.json() : r.text().then(t => { throw new Error(t); }))
    .then(render)
    .catch(e => { $('#err').textContent = 'list failed: ' + e.message; });
}

$('#toggle').onclick = () => load(recording ? '0' : '1');
$('#refresh').onclick = () => load();
load();
</script></body></html>`
