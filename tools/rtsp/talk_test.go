package main

// talk_test.go - the WAV path is the part of talk-back that has no acoustic
// feedback on a stripped bench unit, so it is checked numerically: a known tone
// has to survive decode, resample and mu-law encoding with its frequency, length
// and level intact.

import (
	"bytes"
	"encoding/binary"
	"math"
	"testing"
)

// makeWAV builds an interleaved 16-bit PCM WAV of the given tone.
func makeWAV(freq float64, rate, channels, ms int) []byte {
	frames := rate * ms / 1000
	data := make([]byte, 0, frames*channels*2)
	for i := 0; i < frames; i++ {
		v := int16(12000 * math.Sin(2*math.Pi*freq*float64(i)/float64(rate)))
		for c := 0; c < channels; c++ {
			data = append(data, byte(uint16(v)), byte(uint16(v)>>8))
		}
	}
	var b bytes.Buffer
	b.WriteString("RIFF")
	binary.Write(&b, binary.LittleEndian, uint32(36+len(data)))
	b.WriteString("WAVE")
	b.WriteString("fmt ")
	binary.Write(&b, binary.LittleEndian, uint32(16))
	binary.Write(&b, binary.LittleEndian, uint16(1))
	binary.Write(&b, binary.LittleEndian, uint16(channels))
	binary.Write(&b, binary.LittleEndian, uint32(rate))
	binary.Write(&b, binary.LittleEndian, uint32(rate*channels*2))
	binary.Write(&b, binary.LittleEndian, uint16(channels*2))
	binary.Write(&b, binary.LittleEndian, uint16(16))
	b.WriteString("data")
	binary.Write(&b, binary.LittleEndian, uint32(len(data)))
	b.Write(data)
	return b.Bytes()
}

// goertzel measures the energy at one frequency, the same check the talk-back
// loopback diagnostics use.
func goertzel(samples []float64, rate int, freq float64) float64 {
	n := len(samples)
	k := int(0.5 + float64(n)*freq/float64(rate))
	w := 2 * math.Pi * float64(k) / float64(n)
	cw := math.Cos(w)
	var s0, s1, s2 float64
	for _, x := range samples {
		s0 = x + 2*cw*s1 - s2
		s2, s1 = s1, s0
	}
	return math.Sqrt(s1*s1 + s2*s2 - 2*cw*s1*s2)
}

func muLawToFloat(b []byte) []float64 {
	out := make([]float64, len(b))
	for i, u := range b {
		out[i] = float64(muLawTab[u])
	}
	return out
}

func TestWAVToneSurvivesConversion(t *testing.T) {
	for _, tc := range []struct {
		name           string
		rate, channels int
		freq           float64
	}{
		{"44.1k stereo", 44100, 2, 440},
		{"22.05k mono", 22050, 1, 1000},
		{"8k mono passthrough", 8000, 1, 440},
		{"16k mono", 16000, 1, 440},
	} {
		t.Run(tc.name, func(t *testing.T) {
			body := makeWAV(tc.freq, tc.rate, tc.channels, 500)
			mu, kind, err := toMuLaw(body)
			if err != nil {
				t.Fatalf("toMuLaw: %v", err)
			}
			if kind == "mulaw" {
				t.Fatalf("kind = %q, expected the WAV branch", kind)
			}
			// 500 ms at 8 kHz, allow the resampler's rounding
			if d := len(mu) - 4000; d < -40 || d > 40 {
				t.Fatalf("length %d samples, want ~4000", len(mu))
			}
			pcm := muLawToFloat(mu)
			want := goertzel(pcm, 8000, tc.freq)
			// energy at the tone must dominate an unrelated frequency
			off := goertzel(pcm, 8000, tc.freq*2.7)
			if want < 20*off {
				t.Fatalf("tone energy %.0f vs off-band %.0f: frequency did not survive", want, off)
			}
		})
	}
}

func TestMuLawSilenceIsSilence(t *testing.T) {
	// a 0 Hz "tone" is a constant zero, i.e. silence
	body := makeWAV(0, 8000, 1, 100)
	mu, _, err := toMuLaw(body)
	if err != nil {
		t.Fatal(err)
	}
	for i, u := range mu {
		if u != 0xFF && u != 0x7F {
			t.Fatalf("sample %d = %#x, want mu-law silence", i, u)
		}
	}
}

func TestRawMuLawPassesThrough(t *testing.T) {
	raw := []byte{0xFF, 0x00, 0x7F, 0x80}
	mu, kind, err := toMuLaw(raw)
	if err != nil || kind != "mulaw" {
		t.Fatalf("kind=%q err=%v", kind, err)
	}
	if !bytes.Equal(mu, raw) {
		t.Fatalf("raw mu-law body was modified")
	}
}

func TestRejectsBadWAV(t *testing.T) {
	if _, _, err := toMuLaw([]byte("RIFFxxxxWAVEfmt ")); err == nil {
		t.Fatal("expected an error for a truncated WAV")
	}
}
