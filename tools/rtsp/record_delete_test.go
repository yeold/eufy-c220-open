package main

// The DELETE /record/<seg> path takes a name straight from the caller, so these
// tests are about the two things that can go wrong: a name that is not a segment
// (nothing should leave the recordings directory) and a segment the recorder is
// still writing (nothing should be unlinked under it).

import (
	"errors"
	"os"
	"path/filepath"
	"testing"
)

func TestSegmentNameOK(t *testing.T) {
	good := []string{"seg-00000.h264", "seg-00001.h264", "seg-32767.h264", "seg-99999.h264"}
	for _, n := range good {
		if !segmentNameOK(n) {
			t.Errorf("%q rejected, want accepted", n)
		}
	}
	bad := []string{
		"", "seg-.h264", "seg-1.h264", "seg-0001.h264", "seg-000001.h264",
		"seg-0001a.h264", "SEG-00001.h264", "seg-00001.H264", "seg-00001.h264.mp4",
		"../seg-00001.h264", "rec/seg-00001.h264", "seg-00001.h264/", "ui.html",
		".mp4/seg-00001.mp4", "seg-00001.h264\x00",
	}
	for _, n := range bad {
		if segmentNameOK(n) {
			t.Errorf("%q accepted, want rejected", n)
		}
	}
}

func TestUsage(t *testing.T) {
	// The recordings page shows this next to the clip total, so it must reflect
	// a real filesystem, not a placeholder.
	free, total := (&recorder{dir: t.TempDir()}).usage()
	if total == 0 || free == 0 {
		t.Fatalf("usage on a temp dir: free=%d total=%d", free, total)
	}
	if free > total {
		t.Errorf("free %d > total %d", free, total)
	}
	// A directory that is not there must not report a number: the page would
	// show a card that does not exist.
	if free, total := (&recorder{dir: "/nonexistent/c220/rec"}).usage(); free != 0 || total != 0 {
		t.Errorf("missing dir: got free=%d total=%d, want 0/0", free, total)
	}
}

func TestDeleteSegment(t *testing.T) {
	dir := t.TempDir()
	r := &recorder{dir: dir, seq: 7}

	seg := filepath.Join(dir, "seg-00005.h264")
	if err := os.WriteFile(seg, []byte("h264"), 0644); err != nil {
		t.Fatal(err)
	}
	// Its muxed copy must go too, or a deleted clip stays playable.
	cache := mp4Path(dir, "seg-00005.h264")
	if err := os.MkdirAll(filepath.Dir(cache), 0755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(cache, []byte("mp4"), 0644); err != nil {
		t.Fatal(err)
	}

	if err := r.delete("seg-00005.h264"); err != nil {
		t.Fatalf("delete: %v", err)
	}
	if _, err := os.Stat(seg); !os.IsNotExist(err) {
		t.Errorf("segment still on disk (%v)", err)
	}
	if _, err := os.Stat(cache); !os.IsNotExist(err) {
		t.Errorf("muxed copy still on disk (%v)", err)
	}
}

func TestDeleteRefusesForeignName(t *testing.T) {
	dir := t.TempDir()
	r := &recorder{dir: dir}
	secret := filepath.Join(dir, "..", "auth.token")
	if err := os.WriteFile(secret, []byte("x"), 0644); err != nil {
		t.Skipf("cannot create outside file: %v", err)
	}
	defer os.Remove(secret)

	for _, n := range []string{"../auth.token", "auth.token", "/etc/passwd", "seg-00001.h264"} {
		err := r.delete(n)
		if segmentNameOK(n) {
			// A name the recorder could have written, whose file is not there:
			// deleting is idempotent, not an error.
			if err != nil {
				t.Errorf("%q: %v", n, err)
			}
			continue
		}
		if err == nil {
			t.Errorf("%q accepted", n)
		}
	}
	if _, err := os.Stat(secret); err != nil {
		t.Errorf("file outside the recording dir was touched: %v", err)
	}
}

func TestDeleteRefusesOpenSegment(t *testing.T) {
	dir := t.TempDir()
	r := &recorder{dir: dir, seq: 3}
	f, err := os.Create(filepath.Join(dir, "seg-00002.h264"))
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	r.f = f // what write() does while a segment is being appended to

	err = r.delete("seg-00002.h264")
	if !errors.Is(err, errSegmentInUse) {
		t.Fatalf("delete of the open segment: %v, want errSegmentInUse", err)
	}
	if _, statErr := os.Stat(filepath.Join(dir, "seg-00002.h264")); statErr != nil {
		t.Errorf("open segment was unlinked: %v", statErr)
	}
}
