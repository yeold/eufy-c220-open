package main

// webrtc.go - browser playback (video + audio) and the control API.
//
// Why WebRTC and not HLS: our audio is G.711 mu-law (PCMU), which browsers speak
// natively *only* in WebRTC - HLS/MP4 would need an AAC encoder in the path.
// WebRTC also gives sub-second latency, which is the point of a camera UI.
//
// Video samples are Annex-B access units straight from the MPEG-TS demuxer, so
// SPS+PPS are prepended to every keyframe: the browser needs them in-band unless
// the SDP carries sprop-parameter-sets, and our VENC only emits them at the head
// of the stream.

import (
	"encoding/json"
	"fmt"
	"io"
	"log"
	"net/http"
	"os"
	"os/exec"
	"strconv"
	"sync"
	"time"

	"github.com/pion/webrtc/v4"
	"github.com/pion/webrtc/v4/pkg/media"
)

type hub struct {
	spk    *speaker
	mu     sync.Mutex
	videos []*webrtc.TrackLocalStaticSample
	audios []*webrtc.TrackLocalStaticSample
	sps    []byte
	pps    []byte
	seq    uint64
}

func newHub(spk *speaker) *hub { return &hub{spk: spk} }

func (h *hub) viewers() int {
	h.mu.Lock()
	n := len(h.videos)
	h.mu.Unlock()
	return n
}

func (h *hub) setParams(sps, pps []byte) {
	h.mu.Lock()
	h.sps, h.pps = append([]byte(nil), sps...), append([]byte(nil), pps...)
	h.mu.Unlock()
}

// isKeyframe reports whether an Annex-B AU carries an IDR slice.
func isKeyframe(au []byte) bool {
	for i := 0; i+3 < len(au); i++ {
		if au[i] == 0 && au[i+1] == 0 && au[i+2] == 1 && (au[i+3]&0x1F) == 5 {
			return true
		}
	}
	return false
}

func annexB(nals ...[]byte) []byte {
	out := make([]byte, 0, 64)
	for _, n := range nals {
		if len(n) == 0 {
			continue
		}
		out = append(out, 0, 0, 0, 1)
		out = append(out, n...)
	}
	return out
}

func (h *hub) broadcastVideo(au []byte, dur time.Duration) {
	h.mu.Lock()
	tracks := h.videos
	sps, pps := h.sps, h.pps
	h.mu.Unlock()
	if len(tracks) == 0 {
		return
	}
	sample := au
	if isKeyframe(au) && len(sps) > 0 && len(pps) > 0 {
		sample = append(annexB(sps, pps), au...)
	}
	h.seq++
	for _, t := range tracks {
		if err := t.WriteSample(media.Sample{Data: sample, Duration: dur}); err != nil {
			log.Printf("webrtc video error: %v", err)
		}
	}
	if h.seq%30 == 0 {
		log.Printf("webrtc video: %d samples broadcast, last=%d bytes, viewers=%d", h.seq, len(sample), len(tracks))
	}
}

func (h *hub) broadcastAudio(mu []byte) {
	h.mu.Lock()
	tracks := h.audios
	h.mu.Unlock()
	for _, t := range tracks {
		if err := t.WriteSample(media.Sample{Data: mu, Duration: 20 * time.Millisecond}); err != nil {
			log.Printf("webrtc audio: %v", err)
		}
	}
}

func (h *hub) closeVideo(t *webrtc.TrackLocalStaticSample) {
	h.mu.Lock()
	for i, x := range h.videos {
		if x == t {
			h.videos = append(h.videos[:i], h.videos[i+1:]...)
			break
		}
	}
	h.mu.Unlock()
}

func (h *hub) closeAudio(t *webrtc.TrackLocalStaticSample) {
	h.mu.Lock()
	for i, x := range h.audios {
		if x == t {
			h.audios = append(h.audios[:i], h.audios[i+1:]...)
			break
		}
	}
	h.mu.Unlock()
}

// handleOffer performs the SDP exchange for one viewer and registers its tracks.
func (h *hub) handleOffer(w http.ResponseWriter, r *http.Request) {
	body, err := io.ReadAll(io.LimitReader(r.Body, 1<<20))
	if err != nil {
		http.Error(w, "read", 400)
		return
	}
	// One H264 codec, explicitly: a default pion answer echoes every H264 variant
	// from the browser's offer with no fmtp of its own, and the video m-line then
	// never binds to our track (audio did, video never arrived). Constrained
	// Baseline + packetization-mode 1 is what the encoder is configured for.
	me := &webrtc.MediaEngine{}
	if err := me.RegisterCodec(webrtc.RTPCodecParameters{
		RTPCodecCapability: webrtc.RTPCodecCapability{
			MimeType:    webrtc.MimeTypeH264,
			ClockRate:   90000,
			SDPFmtpLine: "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f",
		},
		PayloadType: 102,
	}, webrtc.RTPCodecTypeVideo); err != nil {
		http.Error(w, err.Error(), 500)
		return
	}
	if err := me.RegisterCodec(webrtc.RTPCodecParameters{
		RTPCodecCapability: webrtc.RTPCodecCapability{
			MimeType: webrtc.MimeTypePCMU, ClockRate: 8000, Channels: 1,
		},
		PayloadType: 0,
	}, webrtc.RTPCodecTypeAudio); err != nil {
		http.Error(w, err.Error(), 500)
		return
	}
	api := webrtc.NewAPI(webrtc.WithMediaEngine(me))
	pc, err := api.NewPeerConnection(webrtc.Configuration{})
	if err != nil {
		http.Error(w, err.Error(), 500)
		return
	}

	video, err := webrtc.NewTrackLocalStaticSample(webrtc.RTPCodecCapability{
		MimeType:    webrtc.MimeTypeH264,
		ClockRate:   90000,
		SDPFmtpLine: "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f",
	}, "video", "c220")
	if err != nil {
		http.Error(w, err.Error(), 500)
		return
	}
	audio, err := webrtc.NewTrackLocalStaticSample(webrtc.RTPCodecCapability{
		MimeType: webrtc.MimeTypePCMU, ClockRate: 8000, Channels: 1,
	}, "audio", "c220")
	if err != nil {
		http.Error(w, err.Error(), 500)
		return
	}
	if _, err := pc.AddTrack(video); err != nil {
		http.Error(w, err.Error(), 500)
		return
	}
	if _, err := pc.AddTrack(audio); err != nil {
		http.Error(w, err.Error(), 500)
		return
	}
	// third m-line: the browser's microphone, played out of the camera speaker
	if err := attachTalkback(pc, h.spk); err != nil {
		http.Error(w, err.Error(), 500)
		return
	}

	pc.OnConnectionStateChange(func(s webrtc.PeerConnectionState) {
		log.Printf("webrtc viewer: %s", s)
		if s == webrtc.PeerConnectionStateFailed || s == webrtc.PeerConnectionStateClosed {
			h.closeVideo(video)
			h.closeAudio(audio)
		}
	})

	if err := pc.SetRemoteDescription(webrtc.SessionDescription{
		Type: webrtc.SDPTypeOffer, SDP: string(body),
	}); err != nil {
		http.Error(w, err.Error(), 400)
		return
	}
	answer, err := pc.CreateAnswer(nil)
	if err != nil {
		http.Error(w, err.Error(), 500)
		return
	}
	gather := webrtc.GatheringCompletePromise(pc)
	if err := pc.SetLocalDescription(answer); err != nil {
		http.Error(w, err.Error(), 500)
		return
	}
	<-gather

	h.mu.Lock()
	h.videos = append(h.videos, video)
	h.audios = append(h.audios, audio)
	h.mu.Unlock()
	log.Printf("webrtc viewer attached (%d video, %d audio tracks)", len(h.videos), len(h.audios))

	w.Header().Set("Content-Type", "application/sdp")
	_, _ = io.WriteString(w, pc.LocalDescription().SDP)
}

// ---- controls ----------------------------------------------------------

// ctl runs the on-card ALSA control helper; nil error means it accepted the write.
func ctl(args ...string) (string, error) {
	out, err := exec.Command("/mnt/sdcard/ctl_probe", args...).CombinedOutput()
	return string(out), err
}

func apiControls(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()
	var applied []string
	fail := func(what string, err error) {
		http.Error(w, fmt.Sprintf("%s: %v", what, err), 500)
	}
	for _, a := range []struct{ param, numid string }{
		{"mic.gain", "37"}, // ADC MIC gain, 0..3
		{"mic.alc", "38"},  // ADC ALC volume, 0..31
		{"mic.vol", "39"},  // ADC digital volume, 0..255
		{"spk.vol", "50"},  // DAC LINEOUT volume
		{"spk.mix", "51"},  // DAC HPMIX volume
	} {
		v := q.Get(a.param)
		if v == "" {
			continue
		}
		if _, err := ctl("set", a.numid, v); err != nil {
			fail(a.param, err)
			return
		}
		// Keep the last applied value so Home Assistant can show it and so a
		// number entity starts at something truthful instead of 0.
		switch a.param {
		case "mic.vol":
			if n, err := strconv.Atoi(v); err == nil {
				setVolume(&micVol, n)
			}
		case "spk.vol":
			if n, err := strconv.Atoi(v); err == nil {
				setVolume(&spkVol, n)
			}
		}
		applied = append(applied, a.param+"="+v)
	}
	if m := q.Get("mic.switch"); m != "" { // 49: 0 = live mic on this board
		if _, err := ctl("set", "49", m); err != nil {
			fail("mic.switch", err)
			return
		}
		applied = append(applied, "mic.switch="+m)
	}
	if b := q.Get("mic.bias"); b != "" {
		if _, err := ctl("set", "48", b); err != nil {
			fail("mic.bias", err)
			return
		}
		applied = append(applied, "mic.bias="+b)
	}
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(map[string]any{"ok": true, "applied": applied})
}

// Position unit of the motor driver: 11.377 steps per degree (tl_motor.json
// stepsPerDegree 11377 is milli-steps), so 352 deg = 4004 and 75 deg = 853.
const (
	hLimit = 4004
	vLimit = 853
)

// numArg parses a query argument as a plain non-negative integer, falling back to
// def for anything empty, signed or non-numeric (the value is passed straight to
// ptz_bin, so no surprises from the URL).
func numArg(s string, def int) int {
	if s == "" {
		return def
	}
	n := 0
	for i := 0; i < len(s); i++ {
		if s[i] < '0' || s[i] > '9' {
			return def
		}
		n = n*10 + int(s[i]-'0')
		if n > 1000000 {
			return def
		}
	}
	if n == 0 {
		return def
	}
	return n
}

func itoa(n int) string { return fmt.Sprintf("%d", n) }

// apiPTZ drives the pan/tilt stepper through ptz_bin.
//
// Enabled with -ptz: the driver has no limit switches (four coil GPIOs per axis,
// software angle limits), but its *homing* command (ioctl subcmd 6) drives the
// axis past zero and only clears the "reset process" flag when the mechanism
// stalls at the stop. On a disassembled camera a homing pass therefore never
// finishes, and GO on that axis returns EBUSY until the module is reloaded.
//
// rot180 inverts both axes. The camera is mounted upside down and vid_probe
// rotates the picture 180 degrees (-rot180 here, "r" there); a 180-degree mount
// swaps both the image's up and its left, so a pad press that moves the picture
// the wrong way has to be negated or the controls fight the operator. The sign
// is flipped at the single place that talks to the motor, so the UI, the HTTP
// API and Home Assistant all get the same, correct directions.
//
// ptzDo runs one PTZ command through ptz_bin and returns its output. Kept
// separate from the HTTP handler because Home Assistant drives the same motions
// over MQTT: one implementation means the two control paths cannot disagree.
func ptzDo(rot180 bool, cmd string, steps, speed int, axis string) (string, error) {
	// Steps are relative micro-steps and the position unit is 11.377 steps per
	// degree (4004 = 352 deg, 853 = 75 deg), so 300 is a ~26 deg press.
	if steps < 1 {
		steps = 1
	}
	// speed is a percentage of INIT maxPpsHz (800) and the driver hard-caps
	// at 200 pps; above ~80-100 pps this mechanism jitters or stalls
	// (measured on the bench), so default to 10 = 80 pps.
	if speed < 1 {
		speed = 1
	}
	if speed > 100 {
		speed = 100
	}
	// A 180-degree mount turns "up" into "down" and "left" into "right", so the
	// sign of every pad press is negated when rot180 is set. Kept as one
	// multiplier here rather than a second set of cases, so the two mount
	// orientations cannot drift apart in the code.
	dir := 1
	if rot180 {
		dir = -1
	}
	var args []string
	switch cmd {
	case "up", "down":
		// direction is the sign of the target, exactly as for left/right
		if steps > vLimit {
			steps = vLimit
		}
		n := steps
		if cmd == "down" {
			n = -steps
		}
		args = []string{"go", "1", itoa(dir * n), itoa(speed)}
	case "left", "right":
		if steps > hLimit {
			steps = hLimit
		}
		n := steps
		if cmd == "left" {
			n = -steps
		}
		args = []string{"go", "0", itoa(dir * n), itoa(speed)}
	case "stop":
		args = []string{"stop"}
	case "home":
		args = []string{"home", axis}
		if axis == "" {
			args = []string{"home", "2"}
		}
	case "pos":
		args = []string{"pos"}
	case "savepark":
		// Remember this view as the rest position used after homing at startup.
		out, err := ptzExec("pos")
		if err != nil {
			return out, err
		}
		h, v, ok := parsePos(out)
		if !ok {
			return out, fmt.Errorf("cannot read position from %q", out)
		}
		if err := saveParkTarget(h, v); err != nil {
			return out, err
		}
		return fmt.Sprintf("park target saved: h=%d v=%d", h, v), nil
	default:
		return "", fmt.Errorf("cmd must be up/down/left/right/stop/home/pos/savepark")
	}
	out, err := exec.Command("/mnt/sdcard/bin/ptz_bin", args...).CombinedOutput()
	return string(out), err
}

func apiPTZ(ptzEnabled, rot180 bool) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		if !ptzEnabled {
			http.Error(w, "PTZ disabled (start c220rtsp with -ptz)", 501)
			return
		}
		q := r.URL.Query()
		cmd := q.Get("cmd")
		out, err := ptzDo(rot180, cmd, numArg(q.Get("steps"), 300), numArg(q.Get("speed"), 10), q.Get("axis"))
		w.Header().Set("Content-Type", "application/json")
		resp := map[string]any{"ok": err == nil, "cmd": cmd, "out": out}
		if err != nil {
			resp["error"] = err.Error()
		}
		_ = json.NewEncoder(w).Encode(resp)
	}
}

// setDayNight writes the mode file the producer polls. Shared by the HTTP API,
// the UI and Home Assistant.
func setDayNight(mode string) error {
	switch mode {
	case "auto", "day", "night":
	default:
		return fmt.Errorf("mode must be auto, day or night")
	}
	return os.WriteFile("/mnt/sdcard/daynight", []byte(mode+"\n"), 0644)
}

// apiDayNight switches the IR-cut filter: "auto" (the rule in vid_probe's
// dn_logic.h: day-mode luma to night, an IR-off probe to day), or a forced
// "day"/"night" for testing. The producer polls /mnt/sdcard/daynight, so this
// needs no IPC - just the file.
func apiDayNight(w http.ResponseWriter, r *http.Request) {
	mode := r.URL.Query().Get("mode")
	if err := setDayNight(mode); err != nil {
		http.Error(w, err.Error(), 400)
		return
	}
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(map[string]any{"ok": true, "mode": mode})
}

func currentDayNight() string {
	b, err := os.ReadFile("/mnt/sdcard/daynight")
	if err != nil || len(b) == 0 {
		return "auto"
	}
	s := string(b)
	if i := len(s) - 1; s[i] == '\n' {
		s = s[:i]
	}
	switch s {
	case "day", "night", "auto":
		return s
	}
	return "auto"
}
