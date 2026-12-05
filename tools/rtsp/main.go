// c220rtsp - RTSP + web UI for the eufy C220, reading the MPEG-TS the C producer
// already streams (tools/video/ts_mux.c) and republishing it over RTSP to a LAN
// client. M3 of own-stack-plan.md.
//
// Input: UDP MPEG-TS (PAT/PMT/PES, one H.264 stream, PID 0x0100).
// Output: rtsp://<cam>:8554/cam0 (TCP-interleaved and UDP), plus a small status
// page on :8080.
//
// Only the parts of the TS muxer's output that it actually emits are demuxed:
// one program, one video ES, Annex-B PES payloads, no discontinuities.
package main

import (
	"encoding/json"
	"errors"
	"flag"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"github.com/bluenviron/gortsplib/v4"
	"github.com/bluenviron/gortsplib/v4/pkg/base"
	"github.com/bluenviron/gortsplib/v4/pkg/description"
	"github.com/bluenviron/gortsplib/v4/pkg/format"
	"github.com/bluenviron/gortsplib/v4/pkg/format/rtph264"
	"github.com/pion/rtp"
)

type tsDemux struct {
	pmtPID   uint16
	videoPID uint16
	pes      []byte
	sps      []byte
	pps      []byte
	haveIDR  bool
}

func newDemux() *tsDemux { return &tsDemux{pmtPID: 0x1000, videoPID: 0x1000} }

// nalSplit returns the Annex-B NAL unit types present in au.
func nalTypes(au []byte) []int {
	var out []int
	for i := 0; i+3 < len(au); i++ {
		if au[i] == 0 && au[i+1] == 0 && au[i+2] == 1 {
			out = append(out, int(au[i+3]&0x1F))
			i += 2
		}
	}
	return out
}

// readPTS decodes the 33-bit PTS from a PES header's 5-byte stamp:
// '0011' + PTS[32:30] + marker, PTS[29:22], PTS[21:15] + marker,
// PTS[14:7], PTS[6:0] + marker. Units are 90 kHz.
func readPTS(b []byte) uint64 {
	return uint64((b[0]>>1)&0x07)<<30 |
		uint64(b[1])<<22 |
		uint64((b[2]>>1)&0x7F)<<15 |
		uint64(b[3])<<7 |
		uint64((b[4]>>1)&0x7F)
}

// feed consumes one 188-byte TS packet; it returns a complete access unit and
// its PTS (90 kHz) when one becomes complete.
func (d *tsDemux) feed(pkt []byte) ([]byte, uint64) {
	if len(pkt) < 188 || pkt[0] != 0x47 {
		return nil, 0
	}
	pid := uint16(pkt[1]&0x1F)<<8 | uint16(pkt[2])
	pusi := pkt[1]&0x40 != 0
	afc := (pkt[3] >> 4) & 0x3
	off := 4
	if afc&0x2 != 0 { // adaptation field present
		if off >= len(pkt) {
			return nil, 0
		}
		off = 4 + 1 + int(pkt[4])
	}
	if afc&0x1 == 0 || off >= len(pkt) { // no payload
		return nil, 0
	}
	payload := pkt[off:]

	switch pid {
	case 0x0000: // PAT: find the PMT PID, but our muxer always uses 0x1000
		return nil, 0
	case d.pmtPID: // PMT: find the H.264 ES PID
		if len(payload) > 12 && payload[0] == 0x00 {
			p := payload[1:]
			// section: table_id, len(2), prog(2), ver(1), sec(1), last(1), pcr(2), proglen(2)
			esStart := 12
			if len(p) > esStart+5 && p[0] == 0x02 {
				esLen := int(p[10]&0x0F)<<8 | int(p[11])
				if 12+esLen <= len(p) {
					for i := esStart; i+5 <= len(p) && i < esStart+5+esLen; {
						st := p[i]
						epid := uint16(p[i+1]&0x1F)<<8 | uint16(p[i+2])
						if st == 0x1B {
							d.videoPID = epid
						}
						esInfo := int(p[i+3]&0x0F)<<8 | int(p[i+4])
						i += 5 + esInfo
					}
				}
			}
		}
		return nil, 0
	}

	if pid != d.videoPID {
		return nil, 0
	}
	// PES: a new unit starts at PUSI; the previous one is complete there.
	var done []byte
	if pusi && len(d.pes) > 0 {
		done = d.pes
		d.pes = nil
	}
	d.pes = append(d.pes, payload...)
	if done == nil {
		return nil, 0
	}
	// strip the PES header
	if len(done) < 9 || done[0] != 0 || done[1] != 0 || done[2] != 1 {
		return nil, 0
	}
	hdrLen := 9 + int(done[8])
	if hdrLen >= len(done) {
		return nil, 0
	}
	// PTS from the PES header. ts_mux.c writes PTS+DTS ('0011'), so the stamp
	// sits at offset 9. This is the capture time in 90 kHz units and the only
	// honest pacing signal in the stream - arrival times are not.
	var pts uint64
	if done[7]&0x80 != 0 && hdrLen >= 14 {
		pts = readPTS(done[9:14])
	}
	au := done[hdrLen:]
	for _, t := range nalTypes(au) {
		if t == 7 {
			d.sps = extractNAL(au, 7)
		} else if t == 8 {
			d.pps = extractNAL(au, 8)
		} else if t == 5 {
			d.haveIDR = true
		}
	}
	return au, pts
}

// ptsClock turns the producer's 90 kHz PTS into a monotonic RTP timestamp plus
// the wall-clock time that belongs to it (for RTCP sender reports).
//
// vid_probe restarts its PTS at 0 when the supervisor restarts it, so a
// discontinuity continues from the last timestamp sent instead of jumping
// backwards - a backwards timestamp makes every player drop the session.
type ptsClock struct {
	base    uint64
	offset  uint64
	lastRaw uint64
	lastTS  uint64
	start   time.Time
	set     bool
}

func (c *ptsClock) stamp(pts uint64) (uint32, time.Time) {
	if !c.set {
		c.set = true
		c.base = pts
		c.start = time.Now()
	} else if pts < c.lastRaw || pts > c.lastRaw+90*5000 {
		// producer restarted (PTS back at 0) or a long stall: keep the RTP clock
		// monotonic and re-anchor the wall clock to now
		c.offset += c.lastTS + 90*66
		c.base = pts
		c.start = time.Now()
	}
	c.lastRaw = pts
	ts := pts - c.base + c.offset
	c.lastTS = ts
	return uint32(ts), c.start.Add(time.Duration(ts) * time.Second / 90000)
}

// extractNAL returns the payload of the first NAL of the wanted type: from just
// after its start code up to the NEXT start code of any type. The earlier version
// ran to the next NAL of the *same* type, so with a single SPS per access unit it
// swallowed the rest of the AU — the SDP then carried an SPS of hundreds of
// kilobytes and VLC's live555 refused the description ("connection error -115").
func extractNAL(au []byte, want int) []byte {
	start := -1
	for i := 0; i+3 < len(au); i++ {
		if au[i] == 0 && au[i+1] == 0 && au[i+2] == 1 {
			if start >= 0 {
				return au[start:i]
			}
			if int(au[i+3]&0x1F) == want {
				start = i + 3
			}
			i += 2
		}
	}
	if start >= 0 {
		return au[start:]
	}
	return nil
}

/* splitNALs turns an Annex-B access unit into bare NAL units: rtph264's
 * Encoder.Encode takes [][]byte of NAL payloads, not a start-code-prefixed AU. */
func splitNALs(au []byte) [][]byte {
	var out [][]byte
	last := -1
	for i := 0; i+3 < len(au); i++ {
		if au[i] == 0 && au[i+1] == 0 && au[i+2] == 1 {
			if last >= 0 {
				out = append(out, au[last:i])
			}
			last = i + 3
			i += 2
		}
	}
	if last >= 0 {
		out = append(out, au[last:])
	}
	return out
}

type handler struct {
	stream *gortsplib.ServerStream
}

func (h *handler) OnConnOpen(*gortsplib.ServerHandlerOnConnOpenCtx)   {}
func (h *handler) OnConnClose(*gortsplib.ServerHandlerOnConnCloseCtx) {}
func (h *handler) OnSessionOpen(*gortsplib.ServerHandlerOnSessionOpenCtx) {
}
func (h *handler) OnSessionClose(*gortsplib.ServerHandlerOnSessionCloseCtx) {
}

// v4's handler contract: Describe/Setup hand back the stream itself, Play only
// acknowledges. (Checked against the module's own server_test.go — the
// ServerResponseDescribe/Setup/Play names from older docs do not exist here.)
func (h *handler) OnDescribe(*gortsplib.ServerHandlerOnDescribeCtx) (*base.Response, *gortsplib.ServerStream, error) {
	if h.stream == nil {
		return &base.Response{StatusCode: base.StatusNotFound}, nil, nil
	}
	return &base.Response{StatusCode: base.StatusOK}, h.stream, nil
}
func (h *handler) OnSetup(*gortsplib.ServerHandlerOnSetupCtx) (*base.Response, *gortsplib.ServerStream, error) {
	return &base.Response{StatusCode: base.StatusOK}, h.stream, nil
}
func (h *handler) OnPlay(*gortsplib.ServerHandlerOnPlayCtx) (*base.Response, error) {
	return &base.Response{StatusCode: base.StatusOK}, nil
}

var (
	framesIn   atomic.Uint64
	framesOut  atomic.Uint64
	audioOut   atomic.Uint64
	lastFrame  atomic.Int64
	startedAt  = time.Now()
	readyMu    sync.Mutex
	readyH264  = false
	readySPS   []byte
	readyPPS   []byte
	readyState = "waiting for SPS/PPS from the producer"
)

func main() {
	tsAddr := flag.String("ts", ":5000", "UDP address the MPEG-TS producer streams to")
	audioAddr := flag.String("audio", ":5001", "UDP address the mic_udp G.711 stream arrives on")
	rtspAddr := flag.String("rtsp", ":8554", "RTSP listen address")
	httpAddr := flag.String("http", ":8080", "HTTP UI listen address")
	ptzOn := flag.Bool("ptz", false, "enable PTZ motion (ptz_bin go faults motor_drv on this board)")
	// Homing at startup gives the head a known origin and parks it in the middle
	// of its travel, so a boot after a power cut does not leave the camera looking
	// at the ceiling. Separate flag because it is slow and it drives the motors
	// against their stops - not something to do on a bench unit mid-measurement.
	ptzHome := flag.Bool("ptzhome", true, "with -ptz: home both axes at startup, then park at mid travel")
	// Recording is a deliberate act: see the comment at newRecorder's call site.
	recOn := flag.Bool("record", false, "start recording to /mnt/sdcard/rec on launch")
	// Home Assistant over MQTT is off unless this file exists; the flag exists so
	// the integration can be exercised on a bench host without /mnt/sdcard.
	mqttCfg := flag.String("mqtt", "/mnt/sdcard/mqtt.json", "MQTT/Home Assistant config file (absent = integration off)")
	// Must match what vid_probe is told: "r" there rotates the picture 180
	// degrees, and the same mount inverts both PTZ axes. stack.sh derives both
	// from one variable so they cannot disagree.
	rot180 := flag.Bool("rot180", false, "camera is mounted upside down: invert PTZ directions (matches vid_probe \"r\")")
	flag.Parse()

	demux := newDemux()
	video := &format.H264{
		PayloadTyp:        96,
		PacketizationMode: 1,
	}
	// G.711 mu-law at 8 kHz: 160-byte datagrams from tools/audio/mic_udp.c map
	// one-to-one onto RTP packets, 160 samples of timestamp each.
	audio := &format.G711{
		PayloadTyp:   0,
		MULaw:        true,
		SampleRate:   8000,
		ChannelCount: 1,
	}
	desc := &description.Session{
		Medias: []*description.Media{
			{
				Type:    description.MediaTypeVideo,
				Formats: []format.Format{video},
			},
			{
				Type:    description.MediaTypeAudio,
				Formats: []format.Format{audio},
			},
		},
	}

	h := &handler{}
	srv := &gortsplib.Server{
		Handler:           h,
		RTSPAddress:       *rtspAddr,
		UDPRTPAddress:     ":8000",
		UDPRTCPAddress:    ":8001",
		MulticastIPRange:  "224.1.0.0/16",
		MulticastRTPPort:  8002,
		MulticastRTCPPort: 8003,
	}
	if err := srv.Start(); err != nil {
		log.Fatalf("rtsp: %v", err)
	}
	log.Printf("rtsp://<camera>%s/cam0", *rtspAddr)

	// Off the streaming path on purpose: homing sweeps an axis into its stop and
	// the park is tens of seconds of slow travel, none of which may hold up RTSP
	// or the web UI. Progress goes to the log, which is where a "why is the
	// picture looking at the ceiling" question gets answered.
	if *ptzOn && *ptzHome {
		go ptzHomeAndPark()
	}

	// browser playback hub (WebRTC: H.264 + G.711 mu-law)
	spk := newSpeaker()
	// a talking flag left behind by a previous run would mute the uplink for good
	_ = os.Remove("/tmp/talk.flag")
	go spk.flagLoop()
	go spk.reap()
	web := newHub(spk)
	// Off unless asked for. Recording used to start on every boot, which filled
	// the card and made Home Assistant report the camera as recording when nobody
	// had asked it to. -record restores the old behaviour for headless setups.
	rec := newRecorder()
	rec.setEnabled(*recOn)

	var enc *rtph264.Encoder
	var stream *gortsplib.ServerStream

	udpAddr, err := net.ResolveUDPAddr("udp", *tsAddr)
	if err != nil {
		log.Fatal(err)
	}
	conn, err := net.ListenUDP("udp", udpAddr)
	if err != nil {
		log.Fatal(err)
	}

	var handleAU func([]byte, uint64)
	clock := &ptsClock{}
	// pacing diagnostics: how far the PTS-derived frame interval strays from the
	// nominal 66 ms, counted per report interval. A healthy stream has almost no
	// frames outside 20..200 ms.
	var pacingOut, pacingN atomic.Int64
	var lastPTS uint64

	go func() {
		buf := make([]byte, 2048)
		for {
			n, _, err := conn.ReadFromUDP(buf)
			if err != nil {
				return
			}
			// A UDP datagram carries several 188-byte TS packets: feeding the
			// whole datagram to the demuxer made it read only the first one and
			// throw the rest away, which is why AUs arrived fragmented and
			// players saw corrupt NAL units.
			for off := 0; off+188 <= n; off += 188 {
				au, pts := demux.feed(buf[off : off+188])
				if au == nil {
					continue
				}
				handleAU(au, pts)
			}
		}
	}()

	// ---- audio: one G.711 datagram = one RTP packet --------------------
	go func() {
		addr, err := net.ResolveUDPAddr("udp", *audioAddr)
		if err != nil {
			log.Printf("audio: %v", err)
			return
		}
		aconn, err := net.ListenUDP("udp", addr)
		if err != nil {
			log.Printf("audio listen: %v", err)
			return
		}
		log.Printf("audio on %s (G.711 mu-law 8k mono)", *audioAddr)
		buf := make([]byte, 512)
		var seq uint16
		var ats uint32
		for {
			n, _, err := aconn.ReadFromUDP(buf)
			if err != nil {
				return
			}
			if n <= 0 {
				continue
			}
			readyMu.Lock()
			st := h.stream
			readyMu.Unlock()
			if st == nil {
				continue
			}
			pkt := &rtp.Packet{
				Header: rtp.Header{
					Version:        2,
					PayloadType:    0,
					SequenceNumber: seq,
					Timestamp:      ats,
					SSRC:           0x1e0f2200,
					Marker:         true,
				},
				Payload: buf[:n],
			}
			if err := st.WritePacketRTP(desc.Medias[1], pkt); err == nil {
				audioOut.Add(1)
			}
			web.broadcastAudio(buf[:n])
			seq++
			ats += uint32(n) // 8 kHz mu-law: one sample per byte
		}
	}()

	handleAU = func(au []byte, pts uint64) {
		framesIn.Add(1)
		lastFrame.Store(time.Now().Unix())

		readyMu.Lock()
		if !readyH264 && len(demux.sps) > 0 && len(demux.pps) > 0 {
			video.SPS = demux.sps
			video.PPS = demux.pps
			st := &gortsplib.ServerStream{Server: srv, Desc: desc}
			e2 := st.Initialize()
			if e2 != nil {
				log.Printf("stream: %v", e2)
			} else if e, err := video.CreateEncoder(); err != nil {
				log.Printf("encoder: %v", err)
			} else {
				stream, enc = st, e
				h.stream = st
				readyH264 = true
				readySPS, readyPPS = demux.sps, demux.pps
				readyState = "streaming"
				log.Printf("started: SPS %d bytes, PPS %d bytes", len(readySPS), len(readyPPS))
			}
		}
		readyMu.Unlock()

		if enc != nil && stream != nil && demux.haveIDR {
			// Pacing comes from the PTS, not from arrival time. The encoder's own
			// timestamps are useless (rtph264 does not advance them between calls,
			// measured 601 AUs spanning 0.04 s), and arrival time is only as smooth
			// as the network path: a keyframe takes longer to encode and send, so an
			// arrival-stamped stream shows a short gap at every IDR and players
			// stutter there. The PTS in the PES header is the capture clock, so it
			// is smooth across keyframes and honest across a slow encode.
			dur := time.Duration(0)
			if lastPTS != 0 && pts > lastPTS && pts-lastPTS < 90*200 {
				dur = time.Duration(pts-lastPTS) * time.Second / 90000
			}
			if dur < 20*time.Millisecond || dur > 200*time.Millisecond {
				dur = 40 * time.Millisecond
				pacingOut.Add(1)
			}
			pacingN.Add(1)
			if pts != 0 {
				lastPTS = pts
			}
			rec.write(au, isKeyframe(au))
			web.broadcastVideo(au, dur)

			pkts, err := enc.Encode(splitNALs(au))
			if err != nil {
				return
			}
			// 90 kHz, same value for every packet of the AU. The NTP time that goes
			// with it is what RTCP sender reports use to map RTP to wall clock, so
			// audio and video stay in sync instead of drifting apart.
			ts, ntp := clock.stamp(pts)
			for _, p := range pkts {
				p.Timestamp = ts
				if err := stream.WritePacketRTPWithNTP(desc.Medias[0], p, ntp); err == nil {
					framesOut.Add(1)
				}
			}
		}
	}

	// pacing report: one line a minute, so a soak shows whether the PTS is as
	// smooth as it should be without watching a player.
	go func() {
		for range time.Tick(60 * time.Second) {
			n, out := pacingN.Load(), pacingOut.Load()
			if n > 0 {
				log.Printf("pacing: %d AUs, %d outside 20..200 ms (%.1f%%)",
					n, out, 100*float64(out)/float64(n))
			}
		}
	}()

	// The UI is served from the card when present, so page edits cost a 5 KB
	// upload instead of a 12 MB binary push. Fall back to the embedded copy.
	servePage := func(cardPath, embedded string) http.HandlerFunc {
		return withAuth(func(w http.ResponseWriter, r *http.Request) {
			w.Header().Set("Content-Type", "text/html; charset=utf-8")
			if b, err := os.ReadFile(cardPath); err == nil && len(b) > 0 {
				_, _ = w.Write(b)
				return
			}
			_, _ = io.WriteString(w, embedded)
		})
	}
	http.HandleFunc("/snapshot.jpg", withAuth(handleSnapshot))
	http.HandleFunc("/api/record", withAuth(apiRecord(rec)))
	http.HandleFunc("/api/talk", withAuth(apiTalk(spk)))
	http.HandleFunc("/record/", withAuth(func(w http.ResponseWriter, r *http.Request) {
		name := filepath.Base(r.URL.Path)
		// DELETE removes one segment and its cached MP4. A browser form or an
		// <img> cannot send this method, so it is not reachable from a
		// cross-site page the way the GET controls are.
		if r.Method == http.MethodDelete {
			err := rec.delete(name)
			switch {
			case err == nil:
				w.WriteHeader(http.StatusNoContent)
			case errors.Is(err, errSegmentInUse):
				http.Error(w, err.Error(), http.StatusConflict)
			default:
				http.Error(w, err.Error(), http.StatusBadRequest)
			}
			return
		}
		// .mp4 is the same segment muxed for playback: no browser decodes the
		// raw Annex-B .h264 the recorder writes.
		if strings.HasSuffix(name, ".mp4") {
			serveSegmentMP4(w, r, strings.TrimSuffix(name, ".mp4")+".h264")
			return
		}
		if !strings.HasSuffix(name, ".h264") && !strings.HasSuffix(name, ".ts") {
			http.Error(w, "not a segment", 400)
			return
		}
		http.ServeFile(w, r, filepath.Join(recDir, name))
	}))
	http.HandleFunc("/", servePage("/mnt/sdcard/ui.html", uiHTML))
	http.HandleFunc("/recordings", servePage("/mnt/sdcard/recordings.html", recordingsHTML))
	http.HandleFunc("/api/offer", withAuth(web.handleOffer))
	http.HandleFunc("/api/controls", apiControls)
	http.HandleFunc("/api/daynight", apiDayNight)
	http.HandleFunc("/api/ptz", apiPTZ(*ptzOn, *rot180))
	// One status document shared by /api/status, the MQTT state topic and the UI,
	// so three surfaces cannot report different numbers.
	statusSnapshot := func() map[string]any {
		readyMu.Lock()
		state := readyState
		readyMu.Unlock()
		recording := false
		if rec != nil {
			recording = rec.isEnabled()
		}
		return map[string]any{
			"state":         state,
			"streaming":     state == "streaming",
			"access_units":  framesIn.Load(),
			"rtp_packets":   framesOut.Load(),
			"audio_packets": audioOut.Load(),
			"uptime_s":      int(time.Since(startedAt).Seconds()),
			"viewers":       web.viewers(),
			"rot180":        *rot180,
			"pacing_aus":    pacingN.Load(),
			"pacing_out":    pacingOut.Load(),
			// The UI reads these from /api/status, so they have to be here and
			// not only in the HA document: the night select and the recording
			// switch sat permanently on their defaults because they were not.
			"daynight":  currentDayNight(),
			"recording": recording,
		}
	}
	http.HandleFunc("/api/status", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(statusSnapshot())
	})
	// Home Assistant over MQTT: no-op until /mnt/sdcard/mqtt.json exists, and it
	// runs on its own goroutine so a dead broker can never delay the camera.
	go startHA(haDeps{
		ptzEnabled: *ptzOn,
		rot180:     *rot180,
		rec:        rec,
		hub:        web,
		status:     statusSnapshot,
	}, *mqttCfg)
	// TLS on :8443 with a self-signed cert: browsers only expose
	// navigator.mediaDevices in a secure context, so talk-back needs HTTPS.
	if cf, kf, err := ensureCert("/mnt/sdcard"); err == nil {
		go func() {
			log.Printf("http https://0.0.0.0:8443/ (self-signed)")
			if err := http.ListenAndServeTLS(":8443", cf, kf, nil); err != nil {
				log.Printf("https: %v", err)
			}
		}()
	} else {
		log.Printf("https: no cert (%v), talk-back from a browser needs TLS", err)
	}
	log.Printf("http http://0.0.0.0%s/", *httpAddr)
	log.Fatal(http.ListenAndServe(*httpAddr, nil))
}
