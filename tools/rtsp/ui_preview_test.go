package main

// A preview harness for the two UI pages: binds 127.0.0.1:18080 for two minutes
// with stubbed API responses, so the layout and the JS can be looked at in a
// browser without the camera.
//
//   PREVIEW=1 go test -run TestPreview ./...
//
// Skipped by default: it holds the port open, which would make every `go test`
// run take two minutes.

import (
	"encoding/json"
	"net/http"
	"os"
	"sync"
	"testing"
	"time"
)

var (
	previewMu   sync.Mutex
	previewList = func() []map[string]any {
		base := time.Date(2026, 12, 5, 21, 4, 0, 0, time.UTC)
		out := make([]map[string]any, 0, 5)
		for i := 0; i < 5; i++ {
			out = append(out, map[string]any{
				"name": "seg-0000" + string(rune('1'+i)) + ".h264",
				"size": 3_100_000 + i*100_000,
				"time": base.Add(time.Duration(i) * 7 * time.Minute).Format(time.RFC3339),
			})
		}
		return out
	}()
)

func previewSegs(mu *sync.Mutex) []map[string]any {
	mu.Lock()
	defer mu.Unlock()
	return previewSegsLocked()
}

func previewSegsLocked() []map[string]any { return previewList }

func TestPreview(t *testing.T) {
	if os.Getenv("PREVIEW") == "" {
		t.Skip("set PREVIEW=1 to serve the pages on 127.0.0.1:18080")
	}
	mux := http.NewServeMux()
	mux.HandleFunc("/", func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path != "/" {
			http.NotFound(w, r)
			return
		}
		w.Header().Set("Content-Type", "text/html; charset=utf-8")
		_, _ = w.Write([]byte(uiHTML))
	})
	mux.HandleFunc("/recordings", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "text/html; charset=utf-8")
		_, _ = w.Write([]byte(recordingsHTML))
	})
	mux.HandleFunc("/api/record", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(map[string]any{
			"enabled":  true,
			"segments": previewSegs(&previewMu),
			"free":     13_700_000_000,
			"total":    15_541_424_000,
		})
	})
	mux.HandleFunc("/record/", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodDelete {
			return
		}
		name := r.URL.Path[len("/record/"):]
		previewMu.Lock()
		kept := previewSegsLocked()
		previewMu.Unlock()
		for i, s := range kept {
			if s["name"] == name {
				previewMu.Lock()
				previewList = append(previewList[:i], previewList[i+1:]...)
				previewMu.Unlock()
				w.WriteHeader(http.StatusNoContent)
				return
			}
		}
		http.Error(w, "no such segment", http.StatusBadRequest)
	})
	mux.HandleFunc("/api/status", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(map[string]any{
			"state": "streaming", "access_units": 41234, "audio_packets": 88213,
			"daynight": "auto", "recording": true, "uptime_s": 9421,
		})
	})
	mux.HandleFunc("/snapshot.jpg", func(w http.ResponseWriter, r *http.Request) {})
	mux.HandleFunc("/api/ptz", func(w http.ResponseWriter, r *http.Request) { _, _ = w.Write([]byte("ok")) })
	mux.HandleFunc("/api/controls", func(w http.ResponseWriter, r *http.Request) { _, _ = w.Write([]byte("ok")) })
	mux.HandleFunc("/api/daynight", func(w http.ResponseWriter, r *http.Request) { _, _ = w.Write([]byte("ok")) })

	srv := &http.Server{Addr: "127.0.0.1:18080", Handler: mux}
	go func() { _ = srv.ListenAndServe() }()
	time.Sleep(120 * time.Second)
}
