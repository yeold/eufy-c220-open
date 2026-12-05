package main

// MP4 muxing for recorded segments.
//
// The recorder stores raw Annex-B H.264: one file per ~32 MB, beginning at a
// keyframe, SPS/PPS repeated in-band. That is exactly what VLC wants and exactly
// what no browser can decode - <video src="seg-00042.h264"> is a blank frame.
// MP4 is the format every browser plays, so a segment is converted to a plain
// (non-fragmented) MP4 on first request and cached next to it.
//
// No frame timestamps are stored per access unit, so timing is assumed uniform
// at recordFPS, which is what the producer delivers (15.2 AUs/s measured; 15 is
// the nominal rate). That is within 1.5 % over a segment, invisible when
// scrubbing a recording, and it keeps the recorder from having to write an index.

import (
	"bufio"
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"syscall"
)

const recordFPS = 15

// trackGeometry is what avc1 needs: the picture size and the parameter sets.
type trackGeometry struct {
	width, height int
	sps, pps      [][]byte
}

// nal is one Annex-B NAL unit located in the source buffer.
type nal struct {
	typ        int
	start, end int // payload bounds, start codes excluded
}

// splitAnnexB walks a byte slice and returns every NAL unit in it.
func splitAnnexB(data []byte) []nal {
	var out []nal
	i, n := 0, len(data)
	for i+3 <= n {
		if data[i] == 0 && data[i+1] == 0 && data[i+2] == 1 {
			start := i + 3
			j := start
			for j+3 <= n {
				if data[j] == 0 && data[j+1] == 0 && data[j+2] <= 1 {
					break
				}
				j++
			}
			if j+3 > n {
				j = n
			}
			if j > start {
				out = append(out, nal{typ: int(data[start] & 0x1f), start: start, end: j})
			}
			i = j
			continue
		}
		i++
	}
	return out
}

// firstSliceOfFrame reports whether a slice NAL carries first_mb_in_slice == 0,
// i.e. it is the first slice of a picture. This is the only reliable access-unit
// boundary in a raw H.264 elementary stream.
func firstSliceOfFrame(data []byte, n nal) bool {
	if n.end <= n.start {
		return false
	}
	// One-byte NAL header, then ue(v) first_mb_in_slice: value 0 is a single
	// leading 1 bit, i.e. 0x80 in the next byte.
	if n.start+1 >= n.end {
		return false
	}
	return data[n.start+1]&0x80 != 0
}

func isVCL(typ int) bool { return typ == 1 || typ == 2 || typ == 5 }

// accessUnit is one coded picture, described in source coordinates.
type accessUnit struct {
	nans   []nal
	key    bool
	outLen int // converted (length-prefixed) payload size
}

// splitAccessUnits groups NALs into pictures, tracks keyframes and pre-computes
// the size each sample takes once start codes become 4-byte lengths.
func splitAccessUnits(data []byte) ([]accessUnit, trackGeometry, error) {
	nans := splitAnnexB(data)
	if len(nans) == 0 {
		return nil, trackGeometry{}, errors.New("no NAL units found")
	}
	var g trackGeometry
	var aus []accessUnit
	var cur accessUnit
	haveVCL := false
	flush := func() {
		if len(cur.nans) == 0 {
			return
		}
		aus = append(aus, cur)
		cur = accessUnit{}
		haveVCL = false
	}
	for _, n := range nans {
		switch {
		case n.typ == 7 && g.sps == nil:
			g.sps = append(g.sps, data[n.start:n.end])
		case n.typ == 8 && len(g.pps) < 4:
			g.pps = append(g.pps, data[n.start:n.end])
		}
		// A picture ends when the next one starts: either a fresh slice with
		// first_mb_in_slice == 0, or a parameter set / SEI following a slice.
		if isVCL(n.typ) && haveVCL && firstSliceOfFrame(data, n) {
			flush()
		} else if !isVCL(n.typ) && haveVCL {
			flush()
		}
		if n.typ == 5 {
			cur.key = true
		}
		if isVCL(n.typ) {
			haveVCL = true
		}
		cur.nans = append(cur.nans, n)
		// Parameter sets live in avcC, not in the samples, so they are neither
		// written nor counted - mdat's declared size has to match what is
		// actually emitted or every player reads past the end of the track.
		if n.typ != 7 && n.typ != 8 {
			cur.outLen += 4 + (n.end - n.start)
		}
	}
	flush()
	if len(aus) == 0 {
		return nil, g, errors.New("no access units found")
	}
	if g.sps == nil || len(g.pps) == 0 {
		return nil, g, errors.New("stream has no SPS/PPS")
	}
	w, h, err := spsSize(g.sps[0])
	if err != nil {
		return nil, g, err
	}
	g.width, g.height = w, h
	return aus, g, nil
}

// ---- SPS parsing ----------------------------------------------------------

type bitReader struct {
	b   []byte
	pos int // bit position
}

func (r *bitReader) bit() (int, error) {
	if r.pos/8 >= len(r.b) {
		return 0, io.ErrUnexpectedEOF
	}
	v := (r.b[r.pos/8] >> (7 - uint(r.pos%8))) & 1
	r.pos++
	return int(v), nil
}

func (r *bitReader) bits(n int) (int, error) {
	v := 0
	for i := 0; i < n; i++ {
		b, err := r.bit()
		if err != nil {
			return 0, err
		}
		v = v<<1 | b
	}
	return v, nil
}

// ue reads an unsigned Exp-Golomb code.
func (r *bitReader) ue() (int, error) {
	zeros := 0
	for {
		b, err := r.bit()
		if err != nil {
			return 0, err
		}
		if b == 1 {
			break
		}
		zeros++
		if zeros > 31 {
			return 0, errors.New("bad exp-golomb code")
		}
	}
	if zeros == 0 {
		return 0, nil
	}
	v, err := r.bits(zeros)
	if err != nil {
		return 0, err
	}
	return (1 << uint(zeros)) - 1 + v, nil
}

// spsSize returns the cropped picture size from an SPS NAL unit.
func spsSize(sps []byte) (int, int, error) {
	// strip the 1-byte NAL header and emulation-prevention bytes
	if len(sps) < 4 {
		return 0, 0, errors.New("SPS too short")
	}
	raw := sps[1:]
	rb := make([]byte, 0, len(raw))
	for i := 0; i < len(raw); i++ {
		if i >= 2 && raw[i] == 3 && raw[i-1] == 0 && raw[i-2] == 0 {
			continue
		}
		rb = append(rb, raw[i])
	}
	r := &bitReader{b: rb}
	profile, err := r.bits(8)
	if err != nil {
		return 0, 0, err
	}
	if _, err = r.bits(8); err != nil { // constraint flags
		return 0, 0, err
	}
	if _, err = r.bits(8); err != nil { // level
		return 0, 0, err
	}
	if _, err = r.ue(); err != nil { // seq_parameter_set_id
		return 0, 0, err
	}
	switch profile {
	case 100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135:
		chroma, err := r.ue()
		if err != nil {
			return 0, 0, err
		}
		if chroma == 3 {
			if _, err = r.bit(); err != nil { // separate_colour_plane_flag
				return 0, 0, err
			}
		}
		if _, err = r.ue(); err != nil { // bit_depth_luma_minus8
			return 0, 0, err
		}
		if _, err = r.ue(); err != nil { // bit_depth_chroma_minus8
			return 0, 0, err
		}
		if _, err = r.bit(); err != nil { // qpprime_y_zero_transform_bypass
			return 0, 0, err
		}
		if seq, err := r.bit(); err != nil {
			return 0, 0, err
		} else if seq == 1 {
			lists, err := r.ue()
			if err != nil {
				return 0, 0, err
			}
			for i := 0; i < lists; i++ {
				if i >= 6 {
					break
				}
				present, err := r.bit()
				if err != nil {
					return 0, 0, err
				}
				if present == 0 {
					continue
				}
				size := 16
				if i >= 6 {
					size = 64
				}
				last, next := 8, 8
				for j := 0; j < size; j++ {
					if next != 0 {
						d, err := r.ue()
						if err != nil {
							return 0, 0, err
						}
						next = (last + d + 256) % 256
					}
					last = next
				}
			}
		}
	}
	if _, err = r.ue(); err != nil { // log2_max_frame_num_minus4
		return 0, 0, err
	}
	poc, err := r.ue() // pic_order_cnt_type
	if err != nil {
		return 0, 0, err
	}
	if poc == 0 {
		if _, err = r.ue(); err != nil { // log2_max_pic_order_cnt_lsb_minus4
			return 0, 0, err
		}
	} else if poc == 1 {
		if _, err = r.bit(); err != nil { // delta_pic_order_always_zero_flag
			return 0, 0, err
		}
		if _, err = r.ue(); err != nil {
			return 0, 0, err
		}
		if _, err = r.ue(); err != nil {
			return 0, 0, err
		}
		n, err := r.ue()
		if err != nil {
			return 0, 0, err
		}
		for i := 0; i < n; i++ {
			if _, err = r.ue(); err != nil {
				return 0, 0, err
			}
		}
	}
	if _, err = r.ue(); err != nil { // max_num_ref_frames
		return 0, 0, err
	}
	if _, err = r.bit(); err != nil { // gaps_in_frame_num_value_allowed
		return 0, 0, err
	}
	wMBs, err := r.ue()
	if err != nil {
		return 0, 0, err
	}
	hMap, err := r.ue()
	if err != nil {
		return 0, 0, err
	}
	frameMbsOnly, err := r.bit()
	if err != nil {
		return 0, 0, err
	}
	if frameMbsOnly == 0 {
		if _, err = r.bit(); err != nil { // mb_adaptive_frame_field_flag
			return 0, 0, err
		}
	}
	if _, err = r.bit(); err != nil { // direct_8x8_inference_flag
		return 0, 0, err
	}
	cropL, cropR, cropT, cropB := 0, 0, 0, 0
	if crop, err := r.bit(); err != nil {
		return 0, 0, err
	} else if crop == 1 {
		if cropL, err = r.ue(); err != nil {
			return 0, 0, err
		}
		if cropR, err = r.ue(); err != nil {
			return 0, 0, err
		}
		if cropT, err = r.ue(); err != nil {
			return 0, 0, err
		}
		if cropB, err = r.ue(); err != nil {
			return 0, 0, err
		}
	}
	width := wMBs*16 - (cropL+cropR)*2
	height := (2-frameMbsOnly)*hMap*16 - (cropT+cropB)*2
	if width <= 0 || height <= 0 {
		return 0, 0, fmt.Errorf("implausible SPS size %dx%d", width, height)
	}
	return width, height, nil
}

// ---- box writing ----------------------------------------------------------

func box(typ string, payload ...[]byte) []byte {
	size := 8
	for _, p := range payload {
		size += len(p)
	}
	b := make([]byte, 0, size)
	b = binary.BigEndian.AppendUint32(b, uint32(size))
	b = append(b, typ...)
	for _, p := range payload {
		b = append(b, p...)
	}
	return b
}

func fullBox(typ string, version byte, flags uint32, payload ...[]byte) []byte {
	hdr := []byte{version, byte(flags >> 16), byte(flags >> 8), byte(flags)}
	return box(typ, append([][]byte{hdr}, payload...)...)
}

func u32(v uint32) []byte { return binary.BigEndian.AppendUint32(nil, v) }
func u16(v uint16) []byte { return binary.BigEndian.AppendUint16(nil, v) }
func u8(v byte) []byte    { return []byte{v} }

func matrix() []byte {
	m := []byte{0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x40, 0, 0, 0}
	return m
}

// buildMovie writes everything but mdat, given the samples and where mdat's
// payload starts. Offsets are patched afterwards by the caller.
func buildMovie(aus []accessUnit, g trackGeometry, timescale uint32, durations []uint32, mdatOffset uint32) []byte {
	total := uint32(0)
	for _, d := range durations {
		total += d
	}

	// stts: run-length encoded uniform deltas
	var stts bytes.Buffer
	stts.Write(u32(0)) // entry count, patched below
	entries := uint32(0)
	for i := 0; i < len(durations); {
		j := i
		for j < len(durations) && durations[j] == durations[i] {
			j++
		}
		stts.Write(u32(uint32(j - i)))
		stts.Write(u32(durations[i]))
		entries++
		i = j
	}
	sttsBytes := stts.Bytes()
	binary.BigEndian.PutUint32(sttsBytes[0:], entries)

	// stss: keyframe indices, 1-based. Omitting stss means "all sync".
	var stss []byte
	keys := []uint32{}
	for i, au := range aus {
		if au.key {
			keys = append(keys, uint32(i+1))
		}
	}
	if len(keys) != len(aus) {
		var b bytes.Buffer
		b.Write(u32(uint32(len(keys))))
		for _, k := range keys {
			b.Write(u32(k))
		}
		stss = fullBox("stss", 0, 0, b.Bytes())
	}

	var stsz bytes.Buffer
	stsz.Write(u32(0)) // sample_size 0 = per-sample sizes
	stsz.Write(u32(uint32(len(aus))))
	for _, au := range aus {
		stsz.Write(u32(uint32(au.outLen)))
	}

	stsc := fullBox("stsc", 0, 0, u32(1), u32(1), u32(uint32(len(aus))), u32(1))
	stco := fullBox("stco", 0, 0, u32(1), u32(mdatOffset))

	avcC := []byte{1, g.sps[0][1], g.sps[0][2], g.sps[0][3], 0xff, 0xe0 | byte(len(g.sps))}
	for _, sps := range g.sps {
		avcC = append(avcC, byte(len(sps)>>8), byte(len(sps)))
		avcC = append(avcC, sps...)
	}
	avcC = append(avcC, byte(len(g.pps)))
	for _, pps := range g.pps {
		avcC = append(avcC, byte(len(pps)>>8), byte(len(pps)))
		avcC = append(avcC, pps...)
	}

	sampleEntry := concat(
		make([]byte, 6), u16(1), // reserved(6), data_reference_index
		make([]byte, 16), // pre_defined(2) reserved(2) pre_defined(12)
		u16(uint16(g.width)), u16(uint16(g.height)),
		u32(0x00480000), u32(0x00480000), // 72 dpi
		u32(0), u16(1), // reserved, frame_count
		make([]byte, 32),         // compressorname
		u16(0x0018), u16(0xffff), // depth, pre_defined -1
		box("avcC", avcC),
	)
	stsd := fullBox("stsd", 0, 0, u32(1), box("avc1", sampleEntry))
	stbl := box("stbl", stsd, fullBox("stts", 0, 0, sttsBytes), stss, stsc,
		fullBox("stsz", 0, 0, stsz.Bytes()), stco)

	dinf := box("dinf", fullBox("dref", 0, 0, u32(1), fullBox("url ", 0, 1)))
	vmhd := fullBox("vmhd", 0, 1, u16(0), u16(0), u16(0), u16(0))
	minf := box("minf", vmhd, dinf, stbl)
	hdlr := fullBox("hdlr", 0, 0, u32(0), []byte("vide"), make([]byte, 12), []byte("VideoHandler\x00"))
	mdhd := fullBox("mdhd", 0, 0, u32(0), u32(0), u32(timescale), u32(total), u16(0x55c4), u16(0))
	mdia := box("mdia", mdhd, hdlr, minf)

	// tkhd durations are in the *movie* timescale (1000), not the media timescale;
	// getting this wrong makes players derive a nonsense frame rate.
	movieDur := total*1000/timescale + 1
	tkhd := fullBox("tkhd", 0, 3, u32(0), u32(0), u32(1), u32(0), u32(movieDur),
		make([]byte, 8),                // reserved
		u16(0), u16(0), u16(0), u16(0), // layer, alternate_group, volume, reserved
		matrix(),
		u32(uint32(g.width)<<16), u32(uint32(g.height)<<16))
	trak := box("trak", tkhd, mdia)

	mvhd := fullBox("mvhd", 0, 0, u32(0), u32(0), u32(1000), u32(movieDur),
		u32(0x00010000), u16(0x0100), u16(0), make([]byte, 8), matrix(), make([]byte, 24), u32(2))

	ftyp := box("ftyp", []byte("isom"), u32(0x200), []byte("isomiso2avc1mp41"))
	moov := box("moov", mvhd, trak)
	return concat(ftyp, moov)
}

func concat(parts ...[]byte) []byte {
	n := 0
	for _, p := range parts {
		n += len(p)
	}
	out := make([]byte, 0, n)
	for _, p := range parts {
		out = append(out, p...)
	}
	return out
}

// mapFile maps a file read-only. A 32 MB segment on a 128 MB camera should not
// cost 32 MB of heap, and the muxer only ever reads it.
func mapFile(path string) ([]byte, func(), error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, nil, err
	}
	st, err := f.Stat()
	if err != nil {
		f.Close()
		return nil, nil, err
	}
	size := int(st.Size())
	data, err := syscall.Mmap(int(f.Fd()), 0, size, syscall.PROT_READ, syscall.MAP_PRIVATE)
	if err != nil {
		// mmap can fail on some filesystems; fall back to a plain read.
		buf, rerr := io.ReadAll(f)
		f.Close()
		if rerr != nil {
			return nil, nil, rerr
		}
		return buf, func() {}, nil
	}
	return data, func() { _ = syscall.Munmap(data); f.Close() }, nil
}

// recDir is where the recorder keeps its segments.
const recDir = "/mnt/sdcard/rec"

// mp4CacheDir holds the playable form of each segment, next to the originals so
// one SD card owns both and pruning can keep them in step.
func mp4CacheDir() string { return filepath.Join(recDir, ".mp4") }

// mp4Path is where the muxed copy of one segment lives, given the directory the
// segments are in. Taken as a parameter rather than read from recDir so the
// recorder can be exercised against a temp directory in tests.
func mp4Path(dir, segName string) string {
	return filepath.Join(dir, ".mp4", strings.TrimSuffix(segName, ".h264")+".mp4")
}

// serveSegmentMP4 answers /record/<seg>.mp4 by muxing the segment once and then
// serving the file, so range requests, seeking and cache headers all come from
// http.ServeFile instead of being reimplemented here.
func serveSegmentMP4(w http.ResponseWriter, r *http.Request, segName string) {
	src := filepath.Join(recDir, segName)
	st, err := os.Stat(src)
	if err != nil {
		http.NotFound(w, r)
		return
	}
	cache := mp4CacheDir()
	if err := os.MkdirAll(cache, 0755); err != nil {
		http.Error(w, "no cache dir: "+err.Error(), 500)
		return
	}
	dst := mp4Path(recDir, segName)
	dstName := filepath.Base(dst)
	stale := true
	if cst, err := os.Stat(dst); err == nil && cst.Size() > 0 && !cst.ModTime().Before(st.ModTime()) {
		stale = false
	}
	if stale {
		// A segment being written right now is muxed from a partial file; serving
		// what is there beats failing, and the next request remuxes it.
		if _, err := muxToFile(src, cache, dstName); err != nil {
			log.Printf("record: mux %s: %v", segName, err)
			http.Error(w, "cannot mux segment: "+err.Error(), 500)
			return
		}
	}
	w.Header().Set("Content-Type", "video/mp4")
	http.ServeFile(w, r, dst)
}

// pruneMP4Cache removes cached MP4s whose segment is gone.
func pruneMP4Cache(segments map[string]bool) {
	cache := mp4CacheDir()
	ents, err := os.ReadDir(cache)
	if err != nil {
		return
	}
	for _, e := range ents {
		name := e.Name()
		if !strings.HasSuffix(name, ".mp4") {
			continue
		}
		if !segments[strings.TrimSuffix(name, ".mp4")+".h264"] {
			_ = os.Remove(filepath.Join(cache, name))
		}
	}
}

// muxToFile writes the MP4 beside the segment and renames it into place, so a
// half-written file is never served and two requests cannot produce a torn one.
func muxToFile(src, dstDir, dstName string) (string, error) {
	tmp, err := os.CreateTemp(dstDir, ".mux-*")
	if err != nil {
		return "", err
	}
	name := tmp.Name()
	defer os.Remove(name)

	data, unmap, err := mapFile(src)
	if err != nil {
		tmp.Close()
		return "", err
	}
	defer unmap()
	aus, g, err := splitAccessUnits(data)
	if err != nil {
		tmp.Close()
		return "", err
	}
	const timescale = uint32(recordFPS * 1000)
	durations := make([]uint32, len(aus))
	for i := range durations {
		durations[i] = 1000
	}
	hdr := buildMovie(aus, g, timescale, durations, 0)
	hdr = buildMovie(aus, g, timescale, durations, uint32(len(hdr)+8))

	mdatLen := 0
	for _, au := range aus {
		mdatLen += au.outLen
	}
	w := bufio.NewWriterSize(tmp, 1<<16)
	if _, err := w.Write(hdr); err != nil {
		tmp.Close()
		return "", err
	}
	mdatHdr := make([]byte, 8)
	binary.BigEndian.PutUint32(mdatHdr, uint32(8+mdatLen))
	copy(mdatHdr[4:], "mdat")
	if _, err := w.Write(mdatHdr); err != nil {
		tmp.Close()
		return "", err
	}
	for _, au := range aus {
		for _, n := range au.nans {
			if n.typ == 7 || n.typ == 8 {
				continue
			}
			payload := data[n.start:n.end]
			var l [4]byte
			binary.BigEndian.PutUint32(l[:], uint32(len(payload)))
			if _, err := w.Write(l[:]); err != nil {
				tmp.Close()
				return "", err
			}
			if _, err := w.Write(payload); err != nil {
				tmp.Close()
				return "", err
			}
		}
	}
	if err := w.Flush(); err != nil {
		tmp.Close()
		return "", err
	}
	if err := tmp.Close(); err != nil {
		return "", err
	}
	final := filepath.Join(dstDir, dstName)
	if err := os.Rename(name, final); err != nil {
		return "", err
	}
	return final, nil
}
