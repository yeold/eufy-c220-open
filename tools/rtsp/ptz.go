package main

// Startup homing and parking.
//
// The C220 has no endstops: four coil GPIOs per axis and a software position
// counter the driver clamps to [0, limit]. HOME (ioctl subcmd 6) is the only way
// to learn where the head really is - it drives the axis past zero into the
// mechanical stop and clears the driver's "reset process" flag once the
// mechanism stalls there. Until that flag clears, GO on that axis answers EBUSY
// (-16), so the sequence below polls instead of sleeping for a guessed time.
//
// Why park at mid at all: after a power cut the head is wherever it stopped, so
// a fresh boot can be looking at the ceiling or into the wall. Homing gives a
// known origin, and half of each axis's travel is the only origin-independent
// "middle of the room" this mechanism has.

import (
	"fmt"
	"log"
	"os"
	"os/exec"
	"strconv"
	"strings"
	"time"
)

const (
	ptzBinPath = "/mnt/sdcard/bin/ptz_bin"

	// parkSpeed is a percentage of the driver's 800 pps maximum, so 10 = 80 pps.
	// Above ~100 pps this mechanism jitters or stalls (measured on the bench).
	parkSpeed = 10

	// homeTimeout covers the sweep into the stop, which runs fast: HOME sets the
	// homing speed scale to 100, i.e. 800 pps, so even the full 4004 steps is
	// ~5 s. The generous limit is for a mechanism fighting a cold lubricant.
	homeTimeout = 30 * time.Second
	parkTimeout = 45 * time.Second
)

// homeDwell is how long an axis keeps stepping after its counter clamps at zero.
// HOME sets target = -(limit+10) at 800 pps, so the coils stay energised and
// pushing into the mechanical stop for (limit+10)/800 s afterwards. The vendor's
// TL_MotorResetSync does not poll at all - it just usleep()s this out - because
// the driver never reports the stall. Sending GO inside that window is what left
// the head buzzing against the stop: the driver then had a homing target and a
// park target at once, and the board reset.
// parkFile remembers where the head should rest after homing. Mid travel is the
// only origin-independent answer, but a camera that has been aimed at a room
// wants that view back after a power cut, not the middle of its own travel.
const parkFile = "/mnt/sdcard/ptz.park"

// loadParkTarget returns the saved rest position, or mid travel.
func loadParkTarget() (int, int) {
	if b, err := os.ReadFile(parkFile); err == nil {
		var h, v int
		if n, _ := fmt.Sscanf(string(b), "%d %d", &h, &v); n == 2 &&
			h >= 0 && h <= hLimit && v >= 0 && v <= vLimit {
			return h, v
		}
		log.Printf("ptz: ignoring unreadable %s, using mid travel", parkFile)
	}
	return hLimit / 2, vLimit / 2
}

func saveParkTarget(h, v int) error {
	return os.WriteFile(parkFile, []byte(fmt.Sprintf("%d %d\n", h, v)), 0644)
}

func homeDwell(limit int) time.Duration {
	return time.Duration(limit+10) * time.Second / 800
}

// ptzExec runs ptz_bin and returns its combined output, trimmed.
func ptzExec(args ...string) (string, error) {
	out, err := exec.Command(ptzBinPath, args...).CombinedOutput()
	return strings.TrimSpace(string(out)), err
}

// parsePos pulls the two positions out of `ptz_bin pos`, whose output looks like
//
//	h_state=0 v_state=0 h_pos=0 v_pos=0
func parsePos(s string) (h, v int, ok bool) {
	var gotH, gotV bool
	for _, f := range strings.Fields(s) {
		switch {
		case strings.HasPrefix(f, "h_pos="):
			n, err := strconv.Atoi(strings.TrimPrefix(f, "h_pos="))
			if err != nil {
				return 0, 0, false
			}
			h, gotH = n, true
		case strings.HasPrefix(f, "v_pos="):
			n, err := strconv.Atoi(strings.TrimPrefix(f, "v_pos="))
			if err != nil {
				return 0, 0, false
			}
			v, gotV = n, true
		}
	}
	return h, v, gotH && gotV
}

// parkTravelTime is how long a move of the given size takes at parkSpeed.
// pps = speed * INIT.maxPps(800) / 100, and the driver caps the result at 200.
func parkTravelTime(steps, speed int) time.Duration {
	pps := speed * 800 / 100
	if pps > 200 {
		pps = 200
	}
	if pps < 1 {
		pps = 1
	}
	return time.Duration(steps) * time.Second / time.Duration(pps)
}

// ptzGoRetry issues one GO and retries while the driver answers EBUSY, which is
// how it says "this axis is still homing". A move the driver refuses for any
// other reason is returned straight away: retrying a bad payload would just spin.
func ptzGoRetry(axis, steps int, deadline time.Time) (string, error) {
	for {
		out, err := ptzExec("go", strconv.Itoa(axis), strconv.Itoa(steps), strconv.Itoa(parkSpeed))
		if !strings.Contains(out, "-16") {
			return out, err
		}
		if time.Now().After(deadline) {
			return out, fmt.Errorf("axis %d still busy %s after homing", axis, deadline.Sub(time.Now()).Round(time.Second))
		}
		time.Sleep(300 * time.Millisecond)
	}
}

// ptzHomeAndPark homes both axes and leaves them in the middle of their travel.
// It is slow by nature - the sweep is tens of seconds - so callers run it off the
// streaming path and the log carries progress: a silent 40 s gap looks like a
// hang, and "did it home?" is the first question when the picture is wrong.
func ptzHomeAndPark() {
	if out, err := ptzExec("init"); err != nil {
		log.Printf("ptz: setup failed, not homing: %v (%s)", err, out)
		return
	}
	if out, err := ptzExec("home", "2"); err != nil {
		log.Printf("ptz: home refused: %v (%s)", err, out)
		return
	}
	log.Printf("ptz: homing both axes")

	deadline := time.Now().Add(homeTimeout)
	last := -1
	for {
		out, err := ptzExec("pos")
		if err != nil {
			log.Printf("ptz: position read failed during homing: %v (%s)", err, out)
			return
		}
		h, v, ok := parsePos(out)
		if !ok {
			log.Printf("ptz: unparsable position during homing: %q", out)
			return
		}
		if h == 0 && v == 0 {
			break
		}
		if h != last {
			log.Printf("ptz: homing h=%d v=%d", h, v)
			last = h
		}
		if time.Now().After(deadline) {
			log.Printf("ptz: homing still moving after %s (h=%d v=%d), parking anyway", homeTimeout, h, v)
			break
		}
		time.Sleep(250 * time.Millisecond)
	}

	// The counter reading zero only means the origin was crossed; the axis is
	// still driving into its stop. Let the long axis finish before touching GO.
	dwell := homeDwell(hLimit)
	if d := homeDwell(vLimit); d > dwell {
		dwell = d
	}
	dwell += 500 * time.Millisecond
	log.Printf("ptz: origin reached, waiting %s for the stops to settle", dwell.Round(100*time.Millisecond))
	time.Sleep(dwell)

	// Both axes have their own driver timer, so the two moves overlap.
	parkH, parkV := loadParkTarget()
	log.Printf("ptz: parking at h=%d v=%d steps", parkH, parkV)
	parkDeadline := time.Now().Add(parkTimeout)
	for _, mv := range []struct{ axis, steps int }{{0, parkH}, {1, parkV}} {
		out, err := ptzGoRetry(mv.axis, mv.steps, parkDeadline)
		if err != nil {
			log.Printf("ptz: park on axis %d failed: %v (%s)", mv.axis, err, out)
			continue
		}
		log.Printf("ptz: axis %d parking, %s", mv.axis, out)
	}
	// GO is asynchronous, so the position right after it is only the start of the
	// move. Read it back once the long axis has had time to travel; a park that
	// silently did nothing is the failure worth catching here.
	longest := parkH
	if parkV > longest {
		longest = parkV
	}
	time.Sleep(parkTravelTime(longest, parkSpeed) + time.Second)
	if out, err := ptzExec("pos"); err == nil {
		log.Printf("ptz: parked, %s", out)
	}
}
