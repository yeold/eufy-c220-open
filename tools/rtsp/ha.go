package main

// ha.go - Home Assistant integration over MQTT discovery.
//
// The camera appears in Home Assistant as one device with entities, and nothing
// on the HA side is YAML: config is read from /mnt/sdcard/mqtt.json, the
// discovery payloads are retained, and the state topic is retained too, so HA
// rebuilds everything after its own restart.
//
// The camera entity itself is added through HA's UI (Settings -> Devices &
// services -> Add integration -> Generic camera) with the RTSP URL and
// http://<camera>/snapshot.jpg: HA's MQTT camera platform can only display an
// image that the device pushes to a topic, and a still is taken on request here,
// not on a timer. Everything else - PTZ, day/night, recording, volumes, health -
// is discovery-driven.
//
// Talk-back is deliberately absent: HA has no way to push audio to a custom MQTT
// entity, and the realistic route (a notify/media_player over HTTP) is a
// separate piece of work.

import (
	"encoding/json"
	"fmt"
	"log"
	"os"
	"strconv"
	"strings"
	"sync"
	"time"
)

type haConfig struct {
	mqttCfg
	// Interval is the state heartbeat in seconds (default 30). Discovery and
	// state are retained, so the heartbeat is a liveness signal, not the only
	// way HA sees a change.
	Interval int `json:"interval"`
	// URL is the camera's own web UI, shown as the device's "visit" link. It is
	// deliberately not derived from Host, which is the broker's address.
	URL string `json:"url"`
}

const haConfigPath = "/mnt/sdcard/mqtt.json"

// Last applied audio gains, reported as number entities. The boot values come
// from stack.sh (mic: numid 39 = 225, DAC LINEOUT: numid 50 = 30).
var (
	volMu  sync.Mutex
	micVol = 225
	spkVol = 30
)

func setVolume(dst *int, n int) {
	volMu.Lock()
	*dst = n
	volMu.Unlock()
}

func volumes() (int, int) {
	volMu.Lock()
	defer volMu.Unlock()
	return micVol, spkVol
}

type haDeps struct {
	ptzEnabled bool
	rot180     bool
	rec        *recorder
	hub        *hub
	// status returns the same numbers /api/status serves, so the UI, the HTTP
	// API and MQTT cannot report different things.
	status func() map[string]any
}

func startHA(d haDeps, cfgPath string) {
	if cfgPath == "" {
		cfgPath = haConfigPath
	}
	b, err := os.ReadFile(cfgPath)
	if err != nil {
		log.Printf("ha: no %s, MQTT integration off", cfgPath)
		return
	}
	var cfg haConfig
	if err := json.Unmarshal(b, &cfg); err != nil {
		log.Printf("ha: %s: %v", cfgPath, err)
		return
	}
	if cfg.Host == "" {
		log.Printf("ha: %s has no host, MQTT integration off", cfgPath)
		return
	}
	if cfg.Prefix == "" {
		cfg.Prefix = "c220"
	}
	if cfg.Node == "" {
		cfg.Node = "c220"
	}
	if cfg.Discovery == "" {
		cfg.Discovery = "homeassistant"
	}
	if cfg.Interval <= 0 {
		cfg.Interval = 30
	}

	base := cfg.Prefix + "/" + cfg.Node
	stateTopic := base + "/state"
	availTopic := base + "/availability"

	var client *mqttClient
	client = newMQTT(cfg.mqttCfg, "c220rtsp-"+cfg.Node, func(topic string, payload []byte) {
		haCommand(d, topic, strings.TrimSpace(string(payload)))
		// Publish the new state at once: waiting for the heartbeat would leave HA
		// showing the old mode for up to 30 s after a press.
		client.PublishJSON(stateTopic, haState(d), true)
	})

	client.Run(
		func(c *mqttClient) {
			// Retained first: availability, discovery, then a state so a fresh HA
			// has values before the first heartbeat.
			_ = c.Publish(availTopic, []byte("online"), true)
			publishDiscovery(c, d, cfg, base, stateTopic, availTopic)
			c.PublishJSON(stateTopic, haState(d), true)
			for _, t := range []string{base + "/ptz", base + "/set/#"} {
				if err := c.Subscribe(t); err != nil {
					log.Printf("mqtt: subscribe %s: %v", t, err)
				}
			}
			log.Printf("ha: discovered as %q on %s, state on %s", cfg.Node, cfg.Discovery, stateTopic)
		},
		func(c *mqttClient) {
			c.PublishJSON(stateTopic, haState(d), true)
		},
		time.Duration(cfg.Interval)*time.Second,
	)
}

func haPreamble(*mqttClient, haDeps, haConfig, string) {}

// haState is the retained state document. Every entity's state_template reads a
// key from this one JSON object, so a single publish updates the whole device.
func haState(d haDeps) map[string]any {
	s := map[string]any{}
	if d.status != nil {
		for k, v := range d.status() {
			s[k] = v
		}
	}
	recording := false
	if d.rec != nil {
		recording, _ = d.rec.list()
	}
	s["recording"] = recording
	s["daynight"] = currentDayNight()
	mv, sv := volumes()
	s["mic_volume"] = mv
	s["speaker_volume"] = sv
	s["online"] = true
	return s
}

// haCommand routes one command payload. Topics are fixed by the discovery
// payloads below; anything else is ignored so a stray publish cannot drive the
// motors.
func haCommand(d haDeps, topic, payload string) {
	switch {
	case strings.HasSuffix(topic, "/ptz"):
		if !d.ptzEnabled {
			log.Printf("ha: ptz ignored (start c220rtsp with -ptz)")
			return
		}
		if payload == "home" {
			// Homing has no limit switches: it stalls the mechanism at the stop and
			// leaves the axis EBUSY until the motor module is reloaded. Not exposed
			// to an accidental button press from a dashboard.
			log.Printf("ha: ptz home refused (unsafe without limit switches)")
			return
		}
		out, err := ptzDo(d.rot180, payload, 300, 10, "")
		if err != nil {
			log.Printf("ha: ptz %s: %v (%s)", payload, err, strings.TrimSpace(out))
		}
	case strings.HasSuffix(topic, "/set/daynight"):
		if err := setDayNight(payload); err != nil {
			log.Printf("ha: daynight %q: %v", payload, err)
		}
	case strings.HasSuffix(topic, "/set/recording"):
		if d.rec != nil {
			d.rec.setEnabled(payload == "ON" || payload == "1" || payload == "true")
		}
	case strings.HasSuffix(topic, "/set/mic_volume"):
		n, err := strconv.Atoi(payload)
		if err != nil || n < 0 || n > 255 {
			log.Printf("ha: mic_volume %q out of range", payload)
			return
		}
		if _, err := ctl("set", "39", fmt.Sprint(n)); err != nil {
			log.Printf("ha: mic_volume: %v", err)
			return
		}
		setVolume(&micVol, n)
	case strings.HasSuffix(topic, "/set/speaker_volume"):
		n, err := strconv.Atoi(payload)
		if err != nil || n < 0 || n > 30 {
			log.Printf("ha: speaker_volume %q out of range", payload)
			return
		}
		if _, err := ctl("set", "50", fmt.Sprint(n)); err != nil {
			log.Printf("ha: speaker_volume: %v", err)
			return
		}
		setVolume(&spkVol, n)
	}
}

// publishDiscovery sends one retained config per entity. The device block makes
// HA group them under a single device card.
func publishDiscovery(c *mqttClient, d haDeps, cfg haConfig, base, stateTopic, availTopic string) {
	dev := map[string]any{
		"identifiers":  []string{"c220_" + cfg.Node},
		"name":         "eufy C220",
		"manufacturer": "eufy (own stack)",
		"model":        "T8418N",
		"sw_version":   "eufy-c220-open",
	}
	if cfg.URL != "" {
		dev["configuration_url"] = cfg.URL
	}
	add := func(component, object string, body map[string]any) {
		body["device"] = dev
		body["availability_topic"] = availTopic
		body["unique_id"] = "c220_" + cfg.Node + "_" + object
		topic := cfg.Discovery + "/" + component + "/" + cfg.Node + "/" + object + "/config"
		c.PublishJSON(topic, body, true)
	}

	// Buttons: one topic, the payload selects the motion, so five entities cost
	// one subscription.
	for _, b := range []struct{ id, name, icon, payload string }{
		{"ptz_left", "PTZ left", "mdi:arrow-left-bold", "left"},
		{"ptz_right", "PTZ right", "mdi:arrow-right-bold", "right"},
		{"ptz_up", "PTZ up", "mdi:arrow-up-bold", "up"},
		{"ptz_down", "PTZ down", "mdi:arrow-down-bold", "down"},
		{"ptz_stop", "PTZ stop", "mdi:stop-circle-outline", "stop"},
	} {
		add("button", b.id, map[string]any{
			"name":          b.name,
			"icon":          b.icon,
			"command_topic": base + "/ptz",
			"payload_press": b.payload,
		})
	}

	add("select", "daynight", map[string]any{
		"name":           "Day/night mode",
		"icon":           "mdi:theme-light-dark",
		"options":        []string{"auto", "day", "night"},
		"command_topic":  base + "/set/daynight",
		"state_topic":    stateTopic,
		"value_template": "{{ value_json.daynight }}",
	})

	add("switch", "recording", map[string]any{
		"name":           "Recording",
		"icon":           "mdi:record-circle",
		"command_topic":  base + "/set/recording",
		"state_topic":    stateTopic,
		"value_template": "{{ 'ON' if value_json.recording else 'OFF' }}",
	})

	add("number", "mic_volume", map[string]any{
		"name":           "Microphone volume",
		"icon":           "mdi:microphone",
		"command_topic":  base + "/set/mic_volume",
		"state_topic":    stateTopic,
		"value_template": "{{ value_json.mic_volume }}",
		"min":            0,
		"max":            255,
		"step":           5,
		"mode":           "slider",
	})

	add("number", "speaker_volume", map[string]any{
		"name":           "Speaker volume",
		"icon":           "mdi:volume-high",
		"command_topic":  base + "/set/speaker_volume",
		"state_topic":    stateTopic,
		"value_template": "{{ value_json.speaker_volume }}",
		"min":            0,
		"max":            30,
		"step":           1,
		"mode":           "slider",
	})

	add("binary_sensor", "streaming", map[string]any{
		"name":           "Streaming",
		"device_class":   "running",
		"state_topic":    stateTopic,
		"value_template": "{{ 'ON' if value_json.streaming else 'OFF' }}",
	})

	add("sensor", "uptime", map[string]any{
		"name":                "Uptime",
		"device_class":        "duration",
		"unit_of_measurement": "s",
		"state_class":         "total_increasing",
		"state_topic":         stateTopic,
		"value_template":      "{{ value_json.uptime_s }}",
		"entity_category":     "diagnostic",
	})

	add("sensor", "viewers", map[string]any{
		"name":            "Viewers",
		"icon":            "mdi:account-eye",
		"state_topic":     stateTopic,
		"value_template":  "{{ value_json.viewers }}",
		"entity_category": "diagnostic",
	})

	add("sensor", "access_units", map[string]any{
		"name":               "Access units",
		"state_topic":        stateTopic,
		"value_template":     "{{ value_json.access_units }}",
		"state_class":        "total_increasing",
		"entity_category":    "diagnostic",
		"enabled_by_default": false,
	})

	add("sensor", "pacing_out", map[string]any{
		"name":               "Frames off-pace",
		"state_topic":        stateTopic,
		"value_template":     "{{ value_json.pacing_out }}",
		"state_class":        "total_increasing",
		"entity_category":    "diagnostic",
		"enabled_by_default": false,
	})
}
