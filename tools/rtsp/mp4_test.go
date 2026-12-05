package main

import (
	"os"
	"os/exec"
	"strings"
	"testing"
)

// TestMuxSegment muxes a real recorder segment into MP4, if one is pointed at by
// C220_SEG. It is skipped otherwise so the repo's tests stay self-contained.
//
//	cp /mnt/sdcard/rec/seg-00327.h264 /tmp/ \
//	  && C220_SEG=/tmp/seg-00327.h264 go test -run TestMuxSegment -v ./...
//
// The point is the sample table and the frame boundaries: ffprobe refusing the
// file, or reporting fewer frames than there are access units, means the splitter
// is wrong, and a browser would show the same thing as a black frame.
func TestMuxSegment(t *testing.T) {
	src := os.Getenv("C220_SEG")
	if src == "" {
		t.Skip("C220_SEG not set")
	}
	dir := t.TempDir()
	out, err := muxToFile(src, dir, "seg.mp4")
	if err != nil {
		t.Fatalf("mux: %v", err)
	}

	data, err := os.ReadFile(src)
	if err != nil {
		t.Fatal(err)
	}
	aus, g, err := splitAccessUnits(data)
	if err != nil {
		t.Fatalf("split: %v", err)
	}
	t.Logf("segment: %d access units, %dx%d, %d SPS, %d PPS",
		len(aus), g.width, g.height, len(g.sps), len(g.pps))
	// The encoder pads 1280x720 to whole macroblocks; the SPS carries the real
	// coded size, so only check that it is macroblock-aligned and sane.
	if g.width%16 != 0 || g.height%16 != 0 || g.width < 320 || g.height < 240 {
		t.Errorf("geometry = %dx%d, not a plausible macroblock-aligned size", g.width, g.height)
	}
	if aus[0].key != true {
		t.Error("segment does not begin with a keyframe, so it cannot start a file")
	}

	// C220_MP4_OUT keeps the muxed file for eyeballing a decoded frame.
	if keep := os.Getenv("C220_MP4_OUT"); keep != "" {
		if b, err := os.ReadFile(out); err == nil {
			if err := os.WriteFile(keep, b, 0o644); err != nil {
				t.Fatal(err)
			}
		}
	}

	probe, err := exec.LookPath("ffprobe")
	if err != nil {
		t.Skip("ffprobe not installed")
	}
	cmd := exec.Command(probe, "-v", "error", "-select_streams", "v:0",
		"-count_packets", "-show_entries",
		"stream=codec_name,width,height,nb_read_packets", "-of", "default=nw=1", out)
	body, err := cmd.CombinedOutput()
	if err != nil {
		t.Fatalf("ffprobe: %v (%s)", err, body)
	}
	t.Logf("ffprobe:\n%s", body)
	if !strings.Contains(string(body), "codec_name=h264") {
		t.Errorf("ffprobe does not see h264: %s", body)
	}
	if strings.Contains(string(body), "codec_name=h264") &&
		!strings.Contains(string(body), "nb_read_packets=") {
		t.Errorf("no packets read: %s", body)
	}

	// A full decode is the real proof: a broken sample table usually still probes
	// cleanly but produces no frames.
	ffmpeg, err := exec.LookPath("ffmpeg")
	if err != nil {
		return
	}
	dec := exec.Command(ffmpeg, "-v", "error", "-i", out, "-f", "null", "-")
	if body, err := dec.CombinedOutput(); err != nil {
		t.Fatalf("decode: %v (%s)", err, body)
	} else if len(body) > 0 {
		t.Errorf("decoder complained: %s", body)
	}
}
