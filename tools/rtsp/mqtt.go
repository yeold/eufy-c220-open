package main

// mqtt.go - a deliberately small MQTT 3.1.1 client.
//
// The camera only needs four things from MQTT: CONNECT (with a last-will so Home
// Assistant marks it unavailable after a reboot), PUBLISH (QoS 0, retained for
// discovery and state), SUBSCRIBE (QoS 0/1, the command topics) and PINGREQ. A
// full client library would add a dependency and a go.sum entry to a binary that
// is pushed over TFTP at 8 KB/s, so the wire format is written out here instead.
// It is not a general-purpose client: no TLS, no QoS 2, no session persistence.
//
// Reference: OASIS MQTT 3.1.1, sections 3.1 (CONNECT), 3.3 (PUBLISH), 3.8
// (SUBSCRIBE) and 3.12 (PINGREQ).

import (
	"bufio"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"sync"
	"time"
)

type mqttCfg struct {
	Host string `json:"host"`
	Port int    `json:"port"`
	User string `json:"user"`
	Pass string `json:"pass"`
	// Prefix is the base topic for this camera's own topics.
	Prefix string `json:"prefix"`
	// Node is the device/node id used in topic paths and unique_ids.
	Node string `json:"node"`
	// Discovery is Home Assistant's discovery prefix (usually "homeassistant").
	Discovery string `json:"discovery"`
}

const mqttKeepalive = 60 // seconds; HA's default broker timeout is 1.5x this

type mqttMsg struct {
	topic   string
	payload []byte
}

type mqttClient struct {
	cfg    mqttCfg
	client string // client id
	onMsg  func(topic string, payload []byte)

	mu   sync.Mutex
	conn net.Conn
	// pending commands are written only from the reader goroutine and the
	// reconnect loop, so a slow broker can never block the video pipeline.
}

func newMQTT(cfg mqttCfg, clientID string, onMsg func(string, []byte)) *mqttClient {
	return &mqttClient{cfg: cfg, client: clientID, onMsg: onMsg}
}

func (c *mqttClient) addr() string {
	port := c.cfg.Port
	if port == 0 {
		port = 1883
	}
	return net.JoinHostPort(c.cfg.Host, fmt.Sprint(port))
}

// Run owns the connection for the life of the process: connect, subscribe,
// publish everything retained, then heartbeat until the socket dies, then start
// over. Reconnecting forever is the correct behaviour here - the camera must
// come back on its own after the broker or WiFi restarts.
func (c *mqttClient) Run(preamble func(*mqttClient), heartbeat func(*mqttClient), every time.Duration) {
	for {
		if err := c.connect(); err != nil {
			log.Printf("mqtt: %v (retrying in 10s)", err)
			time.Sleep(10 * time.Second)
			continue
		}
		log.Printf("mqtt: connected to %s as %q", c.addr(), c.client)
		if preamble != nil {
			preamble(c)
		}
		if heartbeat != nil {
			heartbeat(c)
		}
		dead := make(chan struct{})
		go func() {
			c.readLoop()
			close(dead)
		}()
		t := time.NewTicker(every)
		ping := time.NewTicker(mqttKeepalive / 2 * time.Second)
		alive := true
		for alive {
			select {
			case <-t.C:
				if heartbeat != nil {
					heartbeat(c)
				}
			case <-ping.C:
				if err := c.write([]byte{0xC0, 0x00}); err != nil {
					alive = false
				}
			case <-dead:
				alive = false
			}
		}
		t.Stop()
		ping.Stop()
		c.close()
		log.Printf("mqtt: disconnected, reconnecting")
		time.Sleep(5 * time.Second)
	}
}

func (c *mqttClient) connect() error {
	d := net.Dialer{Timeout: 10 * time.Second}
	conn, err := d.Dial("tcp", c.addr())
	if err != nil {
		return err
	}
	c.mu.Lock()
	c.conn = conn
	c.mu.Unlock()

	// CONNECT, MQTT 3.1.1 (level 4), clean session, keepalive 60, last will
	// retained on <prefix>/<node>/availability with payload "offline".
	var payload []byte
	payload = appendString(payload, c.client)
	payload = appendString(payload, c.cfg.Prefix+"/"+c.cfg.Node+"/availability")
	payload = appendString(payload, "offline")
	if c.cfg.User != "" {
		payload = appendString(payload, c.cfg.User)
		payload = appendString(payload, c.cfg.Pass)
	}
	flags := byte(0x02 | 0x04 | 0x20) // clean session, will, will retain
	if c.cfg.User != "" {
		flags |= 0x80
		if c.cfg.Pass != "" {
			flags |= 0x40
		}
	}
	vh := appendString(nil, "MQTT")
	vh = append(vh, 4, flags, byte(mqttKeepalive>>8), byte(mqttKeepalive))
	pkt := append([]byte{0x10}, encodeRemaining(len(vh)+len(payload))...)
	pkt = append(pkt, vh...)
	pkt = append(pkt, payload...)
	if err := c.write(pkt); err != nil {
		c.close()
		return err
	}

	// CONNACK: 0x20 0x02 <ack flags> <return code>
	_ = conn.SetReadDeadline(time.Now().Add(10 * time.Second))
	hdr := make([]byte, 4)
	if _, err := io.ReadFull(conn, hdr); err != nil {
		c.close()
		return fmt.Errorf("connack: %w", err)
	}
	if hdr[0] != 0x20 || hdr[3] != 0x00 {
		c.close()
		return fmt.Errorf("broker refused connection (code %d)", hdr[3])
	}
	_ = conn.SetReadDeadline(time.Time{})
	return nil
}

func (c *mqttClient) close() {
	c.mu.Lock()
	if c.conn != nil {
		_ = c.conn.Close()
		c.conn = nil
	}
	c.mu.Unlock()
}

func (c *mqttClient) write(b []byte) error {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.conn == nil {
		return errors.New("not connected")
	}
	_ = c.conn.SetWriteDeadline(time.Now().Add(10 * time.Second))
	_, err := c.conn.Write(b)
	return err
}

// Publish sends a QoS 0 PUBLISH. retain keeps discovery and state topics alive
// across a Home Assistant restart, which is the whole point of the discovery
// payloads.
func (c *mqttClient) Publish(topic string, payload []byte, retain bool) error {
	body := appendString(nil, topic)
	body = append(body, payload...)
	hdr := byte(0x30)
	if retain {
		hdr |= 0x01
	}
	pkt := append([]byte{hdr}, encodeRemaining(len(body))...)
	pkt = append(pkt, body...)
	return c.write(pkt)
}

func (c *mqttClient) PublishJSON(topic string, v any, retain bool) {
	b, err := json.Marshal(v)
	if err != nil {
		log.Printf("mqtt: marshal %s: %v", topic, err)
		return
	}
	if err := c.Publish(topic, b, retain); err != nil {
		log.Printf("mqtt: publish %s: %v", topic, err)
	}
}

func (c *mqttClient) Subscribe(topic string) error {
	var body []byte
	id := uint16(1)
	body = append(body, byte(id>>8), byte(id))
	body = appendString(body, topic)
	body = append(body, 0) // requested QoS 0
	pkt := append([]byte{0x82}, encodeRemaining(len(body))...)
	pkt = append(pkt, body...)
	return c.write(pkt)
}

// readLoop decodes packets until the connection fails. It reports the failure by
// returning; Run owns the reconnect.
func (c *mqttClient) readLoop() {
	c.mu.Lock()
	conn := c.conn
	c.mu.Unlock()
	if conn == nil {
		return
	}
	r := bufio.NewReader(conn)
	for {
		hdr, err := r.ReadByte()
		if err != nil {
			return
		}
		rem, err := readRemaining(r)
		if err != nil {
			return
		}
		body := make([]byte, rem)
		if _, err := io.ReadFull(r, body); err != nil {
			return
		}
		switch hdr >> 4 {
		case 3: // PUBLISH
			qos := (hdr >> 1) & 0x03
			if len(body) < 2 {
				continue
			}
			tl := int(binary.BigEndian.Uint16(body[:2]))
			if len(body) < 2+tl {
				continue
			}
			topic := string(body[2 : 2+tl])
			p := body[2+tl:]
			if qos > 0 {
				if len(p) < 2 {
					continue
				}
				id := binary.BigEndian.Uint16(p[:2])
				p = p[2:]
				// PUBACK for QoS 1, so the broker does not redeliver forever.
				if qos == 1 {
					_ = c.write([]byte{0x40, 0x02, byte(id >> 8), byte(id)})
				}
			}
			if c.onMsg != nil {
				c.onMsg(topic, append([]byte(nil), p...))
			}
		case 13: // PINGRESP
		case 6, 9, 11: // PUBACK / SUBACK / UNSUBACK
		default:
			// 2 CONNACK, 4 PUBREC... never expected here; ignoring is safer than
			// tearing down a healthy session over an unknown packet.
		}
	}
}

func appendString(dst []byte, s string) []byte {
	dst = append(dst, byte(len(s)>>8), byte(len(s)))
	return append(dst, s...)
}

func encodeRemaining(n int) []byte {
	var out []byte
	for {
		b := byte(n % 128)
		n /= 128
		if n > 0 {
			b |= 0x80
		}
		out = append(out, b)
		if n == 0 {
			return out
		}
	}
}

func readRemaining(r *bufio.Reader) (int, error) {
	mult, val := 1, 0
	for i := 0; i < 4; i++ {
		b, err := r.ReadByte()
		if err != nil {
			return 0, err
		}
		val += int(b&0x7F) * mult
		if b&0x80 == 0 {
			return val, nil
		}
		mult *= 128
	}
	return 0, errors.New("mqtt: malformed remaining length")
}
