# Home Assistant: speaking through the camera

Two separate pieces make the camera usable from Home Assistant:

| piece | what it covers | how |
| --- | --- | --- |
| MQTT discovery (in `c220rtsp`, see `tools/rtsp/README.md`) | PTZ buttons, day/night, recording, volumes, sensors | nothing to install: write `/mnt/sdcard/mqtt.json` and HA picks the device up |
| `c220_talk` (this directory) | pushing audio to the speaker | one custom component, one entity |

Home Assistant has no way to send audio to an MQTT entity, so the speaker needs a
real `media_player` in order to be a target of `tts.speak`, `play_media` or an
automation. That is all this component is.

## Install

```sh
# on the Home Assistant host, into the config directory
cp -r custom_components/c220_talk /config/custom_components/
```

Restart Home Assistant, then **Settings -> Devices & services -> Add integration ->
eufy C220 speaker**, and give it the camera's address (`192.168.1.50`) and port
(`8080`). It answers `GET /api/status` during setup, so a wrong address fails
there instead of silently creating a dead entity.

There is no YAML and no `configuration.yaml` edit.

## What you get

One entity, `media_player.<name>_speaker` (the device is named after what you
typed in the setup form), with:

- `play_media` - URL to any audio HA can reach (WAV is posted as-is; MP3/OGG is
  converted with the `ffmpeg` binary that ships in the HA container)
- stop / turn off - closes the camera's speaker at once and gives the microphone
  back immediately
- volume - maps to the codec's DAC LINEOUT volume (0..30, 26 is 0 dB)

### Speak text (TTS)

```yaml
action: tts.speak
target:
  entity_id: media_player.eufy_c220_speaker
data:
  media_player_entity_id: media_player.eufy_c220_speaker
  message: "Someone is at the front door."
```

### Play a sound file

Drop the file in `/config/www/` and target `/local/ding.wav`:

```yaml
action: media_player.play_media
target:
  entity_id: media_player.eufy_c220_speaker
data:
  media_content_id: "http://homeassistant.local:8123/local/ding.wav"
  media_content_type: music
```

Use an absolute URL: the integration downloads the file and posts the bytes to the
camera. If HA cannot fetch it but the camera can, the component asks the camera to
take the URL itself (`POST /api/talk?url=...`) as a fallback.

## Live microphone (push-to-talk)

The component also ships a dashboard card, `custom:c220-push-to-talk`: hold the
button and your microphone streams to the camera's speaker. It is registered
automatically (the integration serves it from its own directory and adds it as a
frontend module), so there is nothing to install in `/config/www`, and the
`Camera` dashboard gets one view with it.

```yaml
type: custom:c220-push-to-talk
title: Talk through the living room camera   # optional
```

Why it is wired the way it is:

- The card posts to Home Assistant (`/api/c220_talk/stream`), not to the camera.
  A page served over https cannot post to `http://<camera>` (mixed content), and
  the camera's own 8443 certificate is self-signed, so a direct fetch would need
  a certificate exception on every phone. The integration relays the body to
  `/api/talk?stream=1` instead - same origin, valid certificate, no CORS.
- The camera plays the bytes as they arrive in that mode (`?stream=1`); without
  it the whole body is buffered and the sentence only starts when you let go.
- The browser's PCM is box-filtered to 8 kHz and mu-law encoded in the card, then
  sent over a **websocket** (`/api/c220_talk/ws`) as 200 ms frames. Not a POST per
  frame: that was tried and sounds chopped - each request has to complete a round
  trip before the next 200 ms lands, and every gap drains the camera's FIFO. Not a
  streaming fetch either (`duplex: "half"`): against this stack it delivered
  nothing while open and died with a proxy 408 on a long hold. Over the socket,
  Home Assistant keeps ONE request to `/api/talk?stream=1` open and feeds it, so
  the codec's drain rate is the only clock.
- The socket cannot use an Authorization header (browsers do not allow one on a
  websocket), so the card passes `?access_token=` and the view validates it with
  `hass.auth.async_validate_access_token` - the same check the header path does.
- The module URL carries the component version (`c220-ptt.js?v=1.3.1`), because a
  webview happily keeps serving the cached JS from the old URL, which otherwise
  makes a fixed card look broken until the app's frontend cache is cleared.

Two things worth knowing: the microphone prompt is tied to `https://ha.example.org`
(the dashboard origin), and the camera's half-duplex mute means its own mic goes
quiet while you talk - that is the howl guard, not a fault.

## How the audio gets there

`POST /api/talk` on the camera accepts two things:

- **raw G.711 mu-law** at 8 kHz (what the browser UI records), unchanged from before;
- **RIFF/WAVE** of any rate/channel count - the camera decodes it, mixes to mono,
  box-filters down to 8 kHz and mu-law encodes it (`tools/rtsp/talk.go`).

Doing it on the camera keeps the HA side free of sample-rate handling and means a
`tts.speak` with a 44.1 kHz stereo WAV works as is. The camera answers with
`{"ok":true,"bytes":<mu-law bytes>,"format":"wav 44100 Hz","ms":<duration>}`.

While audio is playing the camera's capture side uploads silence (half-duplex, so
the microphone does not stream the speaker back at you); the flag clears on its
own when the queued audio ends, or immediately on `?stop=1`.

Latency from `play_media` to sound is roughly the HTTP round trip plus the WAV
conversion - around 100-300 ms on the bench LAN - because the whole file is posted
before playback starts. For intercom use the browser UI at `https://<camera>:8443/`
still has the lower-latency path (it streams chunks as you speak).

## Limits worth knowing

- The speaker is a mono 8 kHz voice path; music sounds like a telephone, by design
  of the codec path.
- `play_media` posts the whole file first, so a 30 s clip starts after the upload,
  not immediately. Announcements are the intended use.
- Two `tts.speak` calls that overlap are serialised by the camera's FIFO; the
  second waits for the first.
- If the camera reboots while HA holds the entity, the next call fails with a
  connection error; the entity recovers on its own (no polling), and the MQTT
  availability topic is the thing to watch for the device being gone.
