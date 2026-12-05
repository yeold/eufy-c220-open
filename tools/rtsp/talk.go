package main

// talk.go - accept the audio formats Home Assistant actually produces.
//
// /api/talk used to take only raw G.711 mu-law at 8 kHz, which is what the
// browser UI records. Home Assistant has no such path: its TTS and media_player
// pipelines produce WAV (usually 16-bit PCM at 22.05 or 44.1 kHz, sometimes
// stereo). Converting on the HA side would mean shipping an ffmpeg call in every
// automation, so the camera does it: a RIFF/WAVE body is decoded, mixed to mono,
// box-filtered down to 8 kHz and mu-law encoded, then handed to the same speaker
// path the browser uses. A body that is not RIFF is treated as raw mu-law, so
// existing callers are untouched.

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"math"
	"net/http"
	"strings"
	"time"
)

// parseWAV decodes a RIFF/WAVE body into mono float samples and its sample rate.
// Only PCM (format 1) and IEEE float (format 3) are accepted; 8/16/24/32-bit
// integer and 32-bit float are handled, which covers what TTS engines and
// browsers emit.
func parseWAV(b []byte) ([]float64, int, error) {
	if len(b) < 12 || string(b[0:4]) != "RIFF" || string(b[8:12]) != "WAVE" {
		return nil, 0, errors.New("not a RIFF/WAVE file")
	}
	var (
		channels, rate, bits, format int
		data                         []byte
		haveFmt                      bool
	)
	for off := 12; off+8 <= len(b); {
		id := string(b[off : off+4])
		sz := int(binary.LittleEndian.Uint32(b[off+4 : off+8]))
		body := off + 8
		if sz < 0 || body+sz > len(b) {
			sz = len(b) - body // truncated final chunk: take what is there
		}
		switch id {
		case "fmt ":
			if sz < 16 {
				return nil, 0, errors.New("wav: short fmt chunk")
			}
			format = int(binary.LittleEndian.Uint16(b[body : body+2]))
			channels = int(binary.LittleEndian.Uint16(b[body+2 : body+4]))
			rate = int(binary.LittleEndian.Uint32(b[body+4 : body+8]))
			bits = int(binary.LittleEndian.Uint16(b[body+14 : body+16]))
			haveFmt = true
		case "data":
			data = b[body : body+sz]
		}
		off = body + sz
		if sz%2 == 1 { // chunks are word-aligned
			off++
		}
	}
	if !haveFmt || data == nil {
		return nil, 0, errors.New("wav: missing fmt or data chunk")
	}
	if channels < 1 || channels > 2 {
		return nil, 0, fmt.Errorf("wav: %d channels (only mono/stereo)", channels)
	}
	if rate < 1000 || rate > 192000 {
		return nil, 0, fmt.Errorf("wav: %d Hz", rate)
	}
	bytesPer := bits / 8
	if bytesPer == 0 || (format != 1 && format != 3) {
		return nil, 0, fmt.Errorf("wav: format %d, %d bits", format, bits)
	}
	frames := len(data) / (bytesPer * channels)
	out := make([]float64, frames)
	for f := 0; f < frames; f++ {
		var sum float64
		for c := 0; c < channels; c++ {
			i := (f*channels + c) * bytesPer
			var v float64
			switch {
			case format == 3 && bits == 32:
				v = float64(math.Float32frombits(binary.LittleEndian.Uint32(data[i : i+4])))
			case bits == 16:
				v = float64(int16(binary.LittleEndian.Uint16(data[i : i+2])))
			case bits == 24:
				u := int32(data[i]) | int32(data[i+1])<<8 | int32(data[i+2])<<16
				if u&0x800000 != 0 {
					u |= ^0xFFFFFF
				}
				v = float64(u)
			case bits == 32:
				v = float64(int32(binary.LittleEndian.Uint32(data[i : i+4])))
			case bits == 8:
				v = float64(int(data[i])-128) * 256
			default:
				return nil, 0, fmt.Errorf("wav: %d bits", bits)
			}
			sum += v
		}
		out[f] = sum / float64(channels)
	}
	return out, rate, nil
}

// resampleMono8k box-filters from rate down to 8 kHz. Averaging every input
// sample that falls inside one output sample is the cheapest thing that does not
// alias badly: linear interpolation would point-sample a 44.1 kHz stream and fold
// everything above 4 kHz back into the voice band, which sounds metallic. Box
// filtering is not a proper anti-alias either, but for speech it is close enough
// and it is six lines.
func resampleMono8k(in []float64, rate int) []float64 {
	const outRate = 8000
	if rate == outRate || len(in) == 0 {
		return in
	}
	if rate < outRate {
		// Upsample: linear interpolation. TTS at 16 kHz lands here.
		n := len(in) * outRate / rate
		out := make([]float64, n)
		step := float64(rate) / outRate
		for i := 0; i < n; i++ {
			x := float64(i) * step
			i0 := int(x)
			if i0 >= len(in)-1 {
				out[i] = in[len(in)-1]
				continue
			}
			frac := x - float64(i0)
			out[i] = in[i0]*(1-frac) + in[i0+1]*frac
		}
		return out
	}
	n := len(in) * outRate / rate
	out := make([]float64, n)
	step := float64(rate) / outRate
	for i := 0; i < n; i++ {
		lo := int(float64(i) * step)
		hi := int(float64(i+1) * step)
		if hi > len(in) {
			hi = len(in)
		}
		if lo >= hi {
			out[i] = in[len(in)-1]
			continue
		}
		var sum float64
		for j := lo; j < hi; j++ {
			sum += in[j]
		}
		out[i] = sum / float64(hi-lo)
	}
	return out
}

// encodeMuLaw is the standard G.711 companding curve (BIAS 0x84, 8 segments,
// bits inverted), which is what the codec and RTP PCMU expect.
func encodeMuLaw(samples []float64) []byte {
	const (
		bias = 0x84
		clip = 32635
	)
	out := make([]byte, len(samples))
	for i, v := range samples {
		s := int(math.Round(v))
		sign := 0
		if s < 0 {
			s = -s
			sign = 0x80
		}
		if s > clip {
			s = clip
		}
		s += bias
		exp := 7
		for mask := 0x4000; exp > 0 && s&mask == 0; mask >>= 1 {
			exp--
		}
		mant := (s >> (exp + 3)) & 0x0F
		out[i] = byte(^(sign | (exp << 4) | mant))
	}
	return out
}

// toMuLaw turns an upload body into 8 kHz mu-law: RIFF/WAVE is decoded and
// converted, anything else is assumed to be mu-law already (the browser path).
func toMuLaw(body []byte) ([]byte, string, error) {
	if len(body) >= 12 && string(body[0:4]) == "RIFF" {
		pcm, rate, err := parseWAV(body)
		if err != nil {
			return nil, "", err
		}
		return encodeMuLaw(resampleMono8k(pcm, rate)), fmt.Sprintf("wav %d Hz", rate), nil
	}
	return body, "mulaw", nil
}

// fetchURL pulls an audio file the camera should play, for callers that would
// rather hand over a URL than download it themselves (Home Assistant's TTS proxy
// is the usual case when it is reachable from the camera's network).
func fetchURL(u string) ([]byte, error) {
	if !strings.HasPrefix(u, "http://") && !strings.HasPrefix(u, "https://") {
		return nil, fmt.Errorf("url must be http or https")
	}
	c := &http.Client{Timeout: 15 * time.Second}
	resp, err := c.Get(u)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("fetch: %s", resp.Status)
	}
	return io.ReadAll(io.LimitReader(resp.Body, 8<<20))
}
