package main

// extras.go - talk-back audio, snapshots, recording and HTTP auth.
//
// All of it is driven from the same server that already owns the RTSP/WebRTC
// stream, so nothing new has to run on the camera beyond two small helpers:
//   /mnt/sdcard/bin/spk_alsa  stream | play   (S16LE 16 kHz mono to the codec)
//   vid_probe                writes snap.nv12 when snap.req appears

import (
	"bytes"
	"crypto/rand"
	"crypto/rsa"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/json"
	"encoding/pem"
	"errors"
	"fmt"
	"image"
	"image/jpeg"
	"io"
	"log"
	"math/big"
	"net"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"syscall"
	"time"

	"github.com/pion/webrtc/v4"
)

// ---- G.711 mu-law -> S16LE ------------------------------------------------

var muLawTab [256]int16

func init() {
	for i := 0; i < 256; i++ {
		u := ^uint8(i)
		t := ((int(u) & 0x0F) << 3) + 0x84
		t <<= (u & 0x70) >> 4
		v := t - 0x84
		if u&0x80 != 0 {
			v = -v
		}
		muLawTab[i] = int16(v)
	}
}

// ---- speaker (talk-back) --------------------------------------------------

// talkOutRate is the rate the codec actually consumes. The 16 kHz stream fed to a
// DAC running at 8 kHz plays an octave high, so this is settable (TALK_RATE) and
// must match the rate mic_udp opens its playback stream with.
var talkOutRate = func() float64 {
	if v := os.Getenv("TALK_RATE"); v != "" {
		var n float64
		if _, err := fmt.Sscanf(v, "%f", &n); err == nil && n >= 8000 && n <= 48000 {
			log.Printf("talk: output rate %0.f Hz", n)
			return n
		}
	}
	return 16000
}()

// talkLeadMS is how much audio is held before the FIFO is opened. Sender and
// codec run at the same rate, so without a lead the FIFO sits empty and every
// late frame underruns the player - the "regular chop, words sound right"
// symptom. 400 ms absorbs LAN/webview jitter and is still intercom-acceptable.
const talkLeadMS = 400

type speaker struct {
	mu        sync.Mutex
	f         *os.File
	used      time.Time
	errLogged bool
	// rate adaptation: G.711 is one byte per sample, so the byte rate *is* the
	// sender's sample rate. We measure it and resample to the codec's 16 kHz,
	// because assuming 8 kHz made a 16 kHz sender play an octave high.
	inRate   float64
	phase    float64
	lastSamp [1]float64
	winBytes int
	winStart time.Time
	// busyUntil is when the audio we have already queued should have finished
	// playing. It drives /tmp/talk.flag, the half-duplex mute for the uplink: the
	// camera's mic hears its own speaker, so while we talk the capture process
	// sends silence instead. Derived from the audio length at the codec's real
	// rate (not from "when did we last write"), because ALSA's doubled-rate
	// accounting accepts a burst far faster than the DAC drains it.
	busyUntil time.Time
	flagOn    bool

	// audio held back until there is enough for a lead (see talkLeadMS)
	pending []byte

	// gap telemetry, active while /mnt/sdcard/talk.debug exists
	dbg       bool
	lastWrite time.Time
	maxGap    time.Duration
	gaps150   int
	gaps400   int
	writes    int
}

func newSpeaker() *speaker {
	// The input rate must exist before the first write: /api/talk (raw G.711) and
	// the WebRTC audio track both default to an 8 kHz codec clock, and only the
	// WebRTC path sets inRate explicitly. A zero rate makes the resampler's
	// capacity len(mu)*outRate/inRate infinite, so the handler panicked with
	// "makeslice: cap out of range" and the POST got an empty reply.
	return &speaker{inRate: 8000}
}

// write pushes S16LE into /tmp/spk, the FIFO that mic_udp plays on the playback
// stream it already owns. Two processes cannot hold pcmC0D0p (the capture tool
// keeps it open to clock the DAI), and a second open blocks forever - that is
// exactly why spk_alsa hung.
func (s *speaker) write(mu []byte) {
	if len(mu) == 0 {
		return
	}

	// Input-gap telemetry, printed only while /mnt/sdcard/talk.debug exists.
	// "Choppy but the words sound right" cannot be diagnosed from a 5 s average:
	// what matters is whether the writes arrive with holes in them (the audio is
	// late) or steadily (the audio is fine and the gaps are downstream, in the
	// FIFO or the player).
	s.mu.Lock()
	if now := time.Now(); !s.lastWrite.IsZero() && s.dbg {
		gap := now.Sub(s.lastWrite)
		if gap > s.maxGap {
			s.maxGap = gap
		}
		if gap > 150*time.Millisecond {
			s.gaps150++
		}
		if gap > 400*time.Millisecond {
			s.gaps400++
		}
	}
	s.lastWrite = time.Now()
	s.writes++
	s.mu.Unlock()

	// The input rate is the codec's clock rate (G.711 = 8000), NOT the measured
	// delivery rate: real-time senders jitter, and chasing the measured rate made
	// the pitch wobble with network jitter. This is logged only.
	s.mu.Lock()
	if s.winStart.IsZero() {
		s.winStart = time.Now()
	}
	s.winBytes += len(mu)
	if d := time.Since(s.winStart); d >= 5*time.Second {
		log.Printf("talk: %.0f B/s delivered (codec clock %.0f Hz, output %.0f Hz)",
			float64(s.winBytes)/d.Seconds(), s.inRate, talkOutRate)
		s.winBytes = 0
		s.winStart = time.Now()
	}
	inRate := s.inRate
	if inRate <= 0 {
		inRate = 8000
	}
	phase := s.phase
	s.mu.Unlock()

	// --- decode to samples, then resample inRate -> 16000 -----------------
	in := make([]float64, len(mu))
	for i, b := range mu {
		in[i] = float64(muLawTab[b])
	}
	outRate := talkOutRate
	step := inRate / outRate
	if step <= 0 {
		step = 0.5
	}
	nout := int(float64(len(mu))*outRate/inRate) + 2
	pcm := make([]byte, 0, nout*2)
	idx := phase
	for idx < float64(len(in)) {
		i0 := int(idx)
		frac := idx - float64(i0)
		v := in[i0]
		if i0+1 < len(in) {
			v = in[i0]*(1-frac) + in[i0+1]*frac
		}
		sample := int16(v)
		pcm = append(pcm, byte(uint16(sample)), byte(uint16(sample)>>8))
		idx += step
	}
	phase = idx - float64(len(in))

	// --- write ------------------------------------------------------------
	s.mu.Lock()
	defer s.mu.Unlock()
	s.phase = phase
	if s.f == nil {
		// Hold a lead before opening the FIFO. Sender and codec run at the same
		// rate, so writing as the audio arrives leaves the FIFO at zero bytes and
		// every late frame - a webview hiccup, a WiFi retry, a proxy - drains it
		// and the player underruns. Heard as a regular chop with the words in
		// between sounding right. Buffering 400 ms first turns those gaps into
		// latency instead of silence.
		s.pending = append(s.pending, pcm...)
		lead := int(talkOutRate*talkLeadMS/1000) * 2 // bytes of S16LE
		if len(s.pending) < lead {
			s.used = time.Now()
			return
		}
		pcm = s.pending
		s.pending = nil
		setSpeakerVolume("25")
		f, err := os.OpenFile("/tmp/spk", os.O_WRONLY, 0)
		if err != nil {
			if s.errLogged {
				return
			}
			log.Printf("talk: cannot open /tmp/spk: %v (mic_udp not running?)", err)
			s.errLogged = true
			return
		}
		s.f = f
		s.errLogged = false
		// Start the delivery-rate window with the session: leaving winStart from
		// the last session made the first average include the idle gap and report
		// 200 B/s for audio that was actually arriving at 8 kB/s.
		s.winBytes = 0
		s.winStart = time.Now()
		_, statErr := os.Stat("/mnt/sdcard/talk.debug")
		s.dbg = statErr == nil
		log.Printf("talk: fifo open")
	}
	if _, err := s.f.Write(pcm); err != nil {
		log.Printf("talk: write: %v", err)
		_ = s.f.Close()
		s.f = nil
		return
	}
	s.used = time.Now()
	// how long the audio just queued will take to play at the real codec rate
	if d := time.Duration(float64(len(pcm)/2) / outRate * float64(time.Second)); time.Now().Add(d).After(s.busyUntil) {
		s.busyUntil = time.Now().Add(d)
	}
}

// flagLoop owns /tmp/talk.flag: present while talk-back audio is still playing.
// The capture process (mic_udp) checks it and uploads mu-law silence instead of
// the speaker's echo, which is what stops the howl now that playback and capture
// live in separate processes and capture never sees the FIFO.
func (s *speaker) flagLoop() {
	const path = "/tmp/talk.flag"
	for range time.Tick(100 * time.Millisecond) {
		s.mu.Lock()
		busy := time.Now().Before(s.busyUntil)
		s.mu.Unlock()
		if busy && !s.flagOn {
			f, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0644)
			if err == nil {
				_ = f.Close()
				s.flagOn = true
				log.Printf("talk: half-duplex on")
			}
		} else if !busy && s.flagOn {
			_ = os.Remove(path)
			s.flagOn = false
			log.Printf("talk: half-duplex off")
		}
	}
}

func (s *speaker) stopLocked() {
	if s.f != nil {
		_ = s.f.Close()
		s.f = nil
	}
}

// stop drops queued audio at once: the FIFO is closed and the half-duplex
// deadline cleared, so the capture side stops sending silence on the next tick.
func (s *speaker) stop() {
	s.mu.Lock()
	s.stopLocked()
	s.pending = nil
	s.busyUntil = time.Time{}
	s.mu.Unlock()
}

// reap closes the speaker after a few seconds of silence so the codec is not
// left powered with a half-duplex stream open.
func (s *speaker) reap() {
	tick := 0
	for range time.Tick(time.Second) {
		tick++
		s.mu.Lock()
		if s.dbg && s.writes > 0 && tick%2 == 0 {
			log.Printf("talk: dbg %d writes, max gap %d ms, >150ms=%d, >400ms=%d",
				s.writes, s.maxGap.Milliseconds(), s.gaps150, s.gaps400)
			s.writes, s.maxGap, s.gaps150, s.gaps400 = 0, 0, 0, 0
		}
		if s.f == nil && len(s.pending) > 0 && time.Since(s.used) > 2*time.Second {
			s.pending = nil
		}
		if s.f != nil && time.Since(s.used) > 5*time.Second {
			log.Printf("talk: talk-back idle")
			s.stopLocked()
		}
		s.mu.Unlock()
	}
}

// ---- snapshots ------------------------------------------------------------

func setSpeakerVolume(vol string) {
	if vol == "" {
		return
	}
	_, _ = exec.Command("/mnt/sdcard/ctl_probe", "set", "50", vol).CombinedOutput()
	_, _ = exec.Command("/mnt/sdcard/ctl_probe", "set", "51", "1").CombinedOutput()
}

// handleSnapshot asks the producer for a frame (one file touch) and converts the
// NV12 it leaves behind into JPEG with the standard library.
//
// Two problems made this useless for Home Assistant, which fetches a still on a
// timer and can overlap requests from several dashboards:
//
//   - every request asked the producer for a new frame and then read the same
//     2.7 MB NV12 buffer while the next request was rewriting it, so overlapping
//     calls read half a frame ("snapshot buffer incomplete") or stalled;
//   - each call re-encoded 1280x720 in pure Go with float math, so a handful of
//     parallel requests saturated this CPU and starved the stream.
//
// So captures are serialised behind one mutex and the last JPEG is kept in
// memory: a request inside the freshness window is served from that copy, an
// older one triggers exactly one capture, and a failed capture falls back to the
// previous frame instead of answering 503 - HA would rather show a frame a few
// seconds old than mark the camera unavailable.
type snapshotter struct {
	mu     sync.Mutex
	jpg    []byte
	at     time.Time
	maxAge time.Duration
}

var snap = &snapshotter{maxAge: 5 * time.Second}

func handleSnapshot(w http.ResponseWriter, r *http.Request) {
	snap.serve(w, r)
}

func (s *snapshotter) serve(w http.ResponseWriter, r *http.Request) {
	// A HEAD must not cost a capture: some clients probe the URL before fetching.
	if r.Method == http.MethodHead {
		w.Header().Set("Content-Type", "image/jpeg")
		return
	}
	s.mu.Lock()
	defer s.mu.Unlock()

	if len(s.jpg) > 0 && time.Since(s.at) < s.maxAge {
		writeJPEG(w, s.jpg)
		return
	}
	if b, err := s.grab(); err == nil {
		s.jpg, s.at = b, time.Now()
		writeJPEG(w, b)
		return
	}
	if len(s.jpg) > 0 {
		writeJPEG(w, s.jpg)
		return
	}
	http.Error(w, "no snapshot (producer idle?)", 503)
}

func writeJPEG(w http.ResponseWriter, b []byte) {
	w.Header().Set("Content-Type", "image/jpeg")
	w.Header().Set("Content-Length", fmt.Sprint(len(b)))
	w.Header().Set("Cache-Control", "no-store")
	_, _ = w.Write(b)
}

// grab takes one frame from the producer and returns it as JPEG. Callers hold
// s.mu, so only one capture can be in flight.
func (s *snapshotter) grab() ([]byte, error) {
	const (
		req  = "/mnt/sdcard/snap.nv12"
		dimF = "/mnt/sdcard/snap.dim"
		done = "/mnt/sdcard/snap.done"
	)
	_ = os.Remove(done)
	f, err := os.Create("/mnt/sdcard/snap.req")
	if err != nil {
		return nil, fmt.Errorf("cannot request snapshot: %w", err)
	}
	_ = f.Close()
	deadline := time.Now().Add(5 * time.Second)
	for time.Now().Before(deadline) {
		if _, err := os.Stat(done); err == nil {
			break
		}
		time.Sleep(30 * time.Millisecond)
	}
	db, err := os.ReadFile(dimF)
	if err != nil {
		return nil, err
	}
	var width, height, stride int
	if _, err := fmt.Sscanf(strings.TrimSpace(string(db)), "%d %d %d", &width, &height, &stride); err != nil {
		return nil, fmt.Errorf("bad dims")
	}
	raw, err := os.ReadFile(req)
	if err != nil || len(raw) < stride*height*3/2 {
		return nil, fmt.Errorf("snapshot buffer incomplete")
	}
	img := image.NewRGBA(image.Rect(0, 0, width, height))
	for y := 0; y < height; y++ {
		row := raw[y*stride:]
		uv := raw[stride*height+(y/2)*(stride/2)*2:]
		for x := 0; x < width; x++ {
			Y := float64(row[x])
			U := float64(uv[(x/2)*2]) - 128
			V := float64(uv[(x/2)*2+1]) - 128
			R := Y + 1.402*V
			G := Y - 0.344136*U - 0.714136*V
			B := Y + 1.772*U
			i := img.PixOffset(x, y)
			img.Pix[i+0] = clamp8(R)
			img.Pix[i+1] = clamp8(G)
			img.Pix[i+2] = clamp8(B)
			img.Pix[i+3] = 255
		}
	}
	var buf bytes.Buffer
	if err := jpeg.Encode(&buf, img, &jpeg.Options{Quality: 85}); err != nil {
		return nil, err
	}
	return buf.Bytes(), nil
}

func clamp8(v float64) uint8 {
	if v < 0 {
		return 0
	}
	if v > 255 {
		return 255
	}
	return uint8(v)
}

// ---- recording ------------------------------------------------------------

type recorder struct {
	mu      sync.Mutex
	enabled bool
	dir     string
	f       *os.File
	size    int64
	seq     int
	maxSize int64
	keep    int
	waitKey bool // a fresh segment starts at the next keyframe, never mid-GOP
}

func newRecorder() *recorder {
	dir := recDir
	_ = os.MkdirAll(dir, 0755)
	r := &recorder{dir: dir, maxSize: 32 << 20, keep: 48, waitKey: true}
	// continue numbering after whatever survived a reboot
	if ents, err := os.ReadDir(dir); err == nil {
		for _, e := range ents {
			var n int
			if _, err := fmt.Sscanf(e.Name(), "seg-%05d.h264", &n); err == nil && n >= r.seq {
				r.seq = n + 1
			}
		}
	}
	return r
}

func (r *recorder) setEnabled(on bool) {
	r.mu.Lock()
	r.enabled = on
	if !on {
		r.closeLocked()
	}
	r.mu.Unlock()
}

func (r *recorder) closeLocked() {
	if r.f != nil {
		_ = r.f.Close()
		r.f, r.size = nil, 0
	}
	r.waitKey = true
}

// write appends one Annex-B access unit. Segments are plain .h264: every file
// starts with a keyframe (SPS/PPS are prepended to keyframes by the broadcaster),
// which is what made raw-TS segments unplayable - they began mid-GOP.
func (r *recorder) write(au []byte, key bool) {
	r.mu.Lock()
	defer r.mu.Unlock()
	if !r.enabled {
		return
	}
	if r.waitKey {
		if !key {
			return
		}
		r.waitKey = false
	}
	if r.f == nil || r.size >= r.maxSize {
		r.closeLocked()
		r.waitKey = false
		name := filepath.Join(r.dir, fmt.Sprintf("seg-%05d.h264", r.seq))
		f, err := os.Create(name)
		if err != nil {
			log.Printf("record: %v", err)
			r.waitKey = true
			return
		}
		r.f, r.seq = f, r.seq+1
		r.pruneLocked()
	}
	if _, err := r.f.Write(au); err != nil {
		log.Printf("record: write: %v", err)
		r.closeLocked()
		return
	}
	r.size += int64(len(au))
}

// pruneLocked keeps the newest `keep` segments.
func (r *recorder) pruneLocked() {
	ents, err := os.ReadDir(r.dir)
	if err != nil {
		return
	}
	names := make([]string, 0, len(ents))
	for _, e := range ents {
		if strings.HasPrefix(e.Name(), "seg-") && strings.HasSuffix(e.Name(), ".h264") {
			names = append(names, e.Name())
		}
	}
	if len(names) <= r.keep {
		return
	}
	sort.Strings(names)
	kept := make(map[string]bool, r.keep)
	for _, n := range names {
		kept[n] = true
	}
	for _, n := range names[:len(names)-r.keep] {
		_ = os.Remove(filepath.Join(r.dir, n))
		delete(kept, n)
	}
	// the playable copies are derived data: dropping them with their segment keeps
	// the card from holding two copies of everything that was ever recorded
	pruneMP4Cache(kept)
}

// isEnabled reports the recording switch alone. /api/status is polled every three
// seconds by an open UI, and list() reads the card directory; the status document
// only needs the boolean.
func (r *recorder) isEnabled() bool {
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.enabled
}

// segmentNameOK accepts exactly the names the recorder writes: seg-00042.h264.
// The DELETE endpoint takes a name from the caller, so this is the only thing
// standing between a request and the filesystem - no slashes, no dots, no
// suffixes, five digits.
func segmentNameOK(name string) bool {
	const pre, suf = "seg-", ".h264"
	if len(name) != len(pre)+5+len(suf) || !strings.HasPrefix(name, pre) ||
		!strings.HasSuffix(name, suf) {
		return false
	}
	for i := len(pre); i < len(pre)+5; i++ {
		if name[i] < '0' || name[i] > '9' {
			return false
		}
	}
	return true
}

var errSegmentInUse = errors.New("segment is still being recorded")

// delete removes one segment and its cached MP4, so a clip the user deletes does
// not live on as a muxed copy.
func (r *recorder) delete(name string) error {
	if !segmentNameOK(name) {
		return fmt.Errorf("%q is not a segment name", name)
	}
	r.mu.Lock()
	defer r.mu.Unlock()
	// The open segment is refused: unlinking a file the recorder is writing to
	// keeps the blocks until it closes and silently drops what is buffered.
	if r.f != nil && name == fmt.Sprintf("seg-%05d.h264", r.seq-1) {
		return errSegmentInUse
	}
	if err := os.Remove(filepath.Join(r.dir, name)); err != nil && !os.IsNotExist(err) {
		return err
	}
	_ = os.Remove(mp4Path(r.dir, name))
	return nil
}

// usage reports how much room is left on the card that holds the recordings.
// The recorder prunes by clip *count*, so the free-space figure is the only hint
// of how much recording time remains - and the card also carries the binaries,
// logs and mp4 cache, none of which appear in the clip list.
func (r *recorder) usage() (free, total uint64) {
	var st syscall.Statfs_t
	if err := syscall.Statfs(r.dir, &st); err != nil {
		return 0, 0
	}
	return uint64(st.Bavail) * uint64(st.Bsize), uint64(st.Blocks) * uint64(st.Bsize)
}

func (r *recorder) list() (bool, []map[string]any) {
	r.mu.Lock()
	enabled := r.enabled
	r.mu.Unlock()
	out := []map[string]any{}
	ents, err := os.ReadDir(r.dir)
	if err != nil {
		return enabled, out
	}
	for _, e := range ents {
		if strings.HasSuffix(e.Name(), ".h264") {
			info, err := e.Info()
			if err != nil {
				continue
			}
			out = append(out, map[string]any{
				"name": e.Name(),
				"size": info.Size(),
				"time": info.ModTime().Format(time.RFC3339),
			})
		}
	}
	sort.Slice(out, func(i, j int) bool { return out[i]["name"].(string) < out[j]["name"].(string) })
	return enabled, out
}

func apiRecord(rec *recorder) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		if v := r.URL.Query().Get("on"); v != "" {
			rec.setEnabled(v == "1" || v == "true")
		}
		enabled, segs := rec.list()
		free, total := rec.usage()
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(map[string]any{
			"enabled":  enabled,
			"segments": segs,
			"free":     free,
			"total":    total,
		})
	}
}

// ---- auth -----------------------------------------------------------------

// authToken is empty when /mnt/sdcard/auth.token does not exist: the camera then
// behaves as it always has (open on the LAN). Writing a token there turns on
// HTTP basic auth for the UI and every API endpoint.
func authToken() string {
	b, err := os.ReadFile("/mnt/sdcard/auth.token")
	if err != nil {
		return ""
	}
	return strings.TrimSpace(string(b))
}

func withAuth(next http.HandlerFunc) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		tok := authToken()
		if tok == "" {
			next(w, r)
			return
		}
		u, p, ok := r.BasicAuth()
		if !ok || u != "cam" || p != tok {
			w.Header().Set("WWW-Authenticate", `Basic realm="c220"`)
			http.Error(w, "auth required", http.StatusUnauthorized)
			return
		}
		next(w, r)
	}
}

// ---- talk-back wiring -----------------------------------------------------

// attachTalkback adds a recvonly audio transceiver and pipes whatever the browser
// sends (G.711 mu-law) into the codec.
func attachTalkback(pc *webrtc.PeerConnection, spk *speaker) error {
	if _, err := pc.AddTransceiverFromKind(webrtc.RTPCodecTypeAudio,
		webrtc.RTPTransceiverInit{Direction: webrtc.RTPTransceiverDirectionRecvonly}); err != nil {
		return err
	}
	pc.OnTrack(func(track *webrtc.TrackRemote, _ *webrtc.RTPReceiver) {
		if track.Kind() != webrtc.RTPCodecTypeAudio || track.Codec().MimeType != webrtc.MimeTypePCMU {
			return
		}
		log.Printf("talk: receiving %s clock=%dHz -> %0.f Hz", track.Codec().MimeType,
			track.Codec().ClockRate, talkOutRate)
		spk.mu.Lock()
		if track.Codec().ClockRate > 0 {
			spk.inRate = float64(track.Codec().ClockRate)
		}
		spk.mu.Unlock()
		// Measure what actually arrives: 8000 B/s means a real 8 kHz mu-law
		// stream (G.711 is one byte per sample), 16000 B/s means the sender
		// ignored the negotiated rate - which would make the x2 upsample in
		// speaker.write play everything an octave high.
		var winBytes int
		var winPkts int
		winStart := time.Now()
		for {
			pkt, _, err := track.ReadRTP()
			if err != nil {
				return
			}
			spk.write(pkt.Payload)
			winBytes += len(pkt.Payload)
			winPkts++
			if d := time.Since(winStart); d >= time.Second {
				log.Printf("talk: %d B/s in %d pkts (%d B/pkt)",
					int(float64(winBytes)/d.Seconds()), winPkts, winBytes/max(winPkts, 1))
				winBytes, winPkts = 0, 0
				winStart = time.Now()
			}
		}
	})
	return nil
}

// ---- HTTPS + talk upload --------------------------------------------------

// ensureCert makes a self-signed certificate on the card if there is none.
// getMediaDevices() only exists in a secure context, so the UI cannot capture a
// microphone over plain http://<lan-ip> - Chrome leaves navigator.mediaDevices
// undefined. Serving the same UI over TLS is the fix; the browser will warn once
// about the self-signed cert, which is expected on a box with no DNS name.
func ensureCert(dir string) (certFile, keyFile string, err error) {
	certFile = filepath.Join(dir, "ui.crt")
	keyFile = filepath.Join(dir, "ui.key")
	if _, e1 := os.Stat(certFile); e1 == nil {
		if _, e2 := os.Stat(keyFile); e2 == nil {
			return certFile, keyFile, nil
		}
	}
	priv, err := rsa.GenerateKey(rand.Reader, 2048)
	if err != nil {
		return "", "", err
	}
	tmpl := x509.Certificate{
		SerialNumber:          big.NewInt(time.Now().UnixNano()),
		Subject:               pkix.Name{CommonName: "c220-camera"},
		NotBefore:             time.Now().Add(-24 * time.Hour),
		NotAfter:              time.Now().AddDate(10, 0, 0),
		KeyUsage:              x509.KeyUsageKeyEncipherment | x509.KeyUsageDigitalSignature,
		ExtKeyUsage:           []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
		BasicConstraintsValid: true,
		DNSNames:              []string{"c220-camera", "localhost"},
		IPAddresses:           []net.IP{net.IPv4(127, 0, 0, 1)},
	}
	der, err := x509.CreateCertificate(rand.Reader, &tmpl, &tmpl, &priv.PublicKey, priv)
	if err != nil {
		return "", "", err
	}
	cf, err := os.Create(certFile)
	if err != nil {
		return "", "", err
	}
	if err := pem.Encode(cf, &pem.Block{Type: "CERTIFICATE", Bytes: der}); err != nil {
		_ = cf.Close()
		return "", "", err
	}
	_ = cf.Close()
	kf, err := os.Create(keyFile)
	if err != nil {
		return "", "", err
	}
	if err := pem.Encode(kf, &pem.Block{Type: "RSA PRIVATE KEY", Bytes: x509.MarshalPKCS1PrivateKey(priv)}); err != nil {
		_ = kf.Close()
		return "", "", err
	}
	_ = kf.Close()
	return certFile, keyFile, nil
}

// apiTalk accepts raw G.711 mu-law at 8 kHz in the body and plays it: a fallback
// for clients that cannot do WebRTC (and the way talk-back was verified on the
// bench with curl).
func apiTalk(spk *speaker) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		q := r.URL.Query()
		// media_player STOP: drop whatever is queued and let the half-duplex flag
		// fall, so the microphone comes back immediately.
		if q.Get("stop") != "" {
			spk.stop()
			w.Header().Set("Content-Type", "application/json")
			_ = json.NewEncoder(w).Encode(map[string]any{"ok": true, "stopped": true})
			return
		}
		if r.Method != http.MethodPost {
			http.Error(w, "POST raw G.711 mu-law or a WAV body (or ?url=...)", 405)
			return
		}
		var body []byte
		var err error
		if q.Get("stream") != "" {
			// Live mic: play as the bytes arrive instead of buffering the whole
			// body. spk.write blocks on the FIFO, so the codec's own drain rate
			// paces the upload - that is the backpressure a long push-to-talk
			// needs. 1600 bytes is 200 ms at 8 kHz, small enough that the first
			// syllable is not late, big enough to keep the FIFO fed.
			buf := make([]byte, 1600)
			total := 0
			for {
				n, rerr := io.ReadFull(r.Body, buf)
				if n > 0 {
					spk.write(buf[:n])
					total += n
				}
				if rerr != nil {
					break
				}
			}
			w.Header().Set("Content-Type", "application/json")
			_ = json.NewEncoder(w).Encode(map[string]any{
				"ok":     true,
				"bytes":  total,
				"format": "mulaw stream",
				"ms":     total * 1000 / 8000,
			})
			return
		}
		if u := q.Get("url"); u != "" {
			body, err = fetchURL(u)
		} else {
			body, err = io.ReadAll(io.LimitReader(r.Body, 8<<20))
		}
		if err != nil || len(body) == 0 {
			http.Error(w, fmt.Sprintf("no audio: %v", err), 400)
			return
		}
		mu, kind, err := toMuLaw(body)
		if err != nil {
			http.Error(w, "unsupported audio: "+err.Error(), 400)
			return
		}
		spk.write(mu)
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(map[string]any{
			"ok":     true,
			"bytes":  len(mu),
			"format": kind,
			"ms":     len(mu) * 1000 / 8000,
		})
	}
}
