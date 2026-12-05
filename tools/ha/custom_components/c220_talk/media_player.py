"""A media_player that speaks through the camera's speaker.

Home Assistant's MQTT integration can switch things and read sensors, but it has
no way to hand audio to a device, so the camera's speaker needs a media_player
entity: `tts.speak`, `media_player.play_media` and every "play a sound" automation
target a media_player, not an MQTT topic.

The camera accepts raw G.711 mu-law and RIFF/WAVE on POST /api/talk (WAV is
resampled and companded on the camera). HA hands us a URL - usually the TTS proxy
- so this entity downloads it and posts the bytes. Anything that is not WAV (MP3
from a cloud TTS, for example) is converted with ffmpeg, which ships in the Home
Assistant container. If the download fails but the URL is reachable from the
camera's network, the camera is asked to fetch it itself.
"""

from __future__ import annotations

import asyncio
import logging
import shutil

import aiohttp

from homeassistant.components.media_player import (
    MediaPlayerEntity,
    MediaPlayerEntityFeature,
    MediaPlayerState,
)
from homeassistant.config_entries import ConfigEntry
from homeassistant.const import CONF_HOST, CONF_PORT
from homeassistant.core import HomeAssistant
from homeassistant.exceptions import HomeAssistantError
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from .const import DOMAIN, MAX_SPEAKER_VOLUME

_LOGGER = logging.getLogger(__name__)

WAV_MAGIC = b"RIFF"

FEATURES = (
    MediaPlayerEntityFeature.PLAY_MEDIA
    | MediaPlayerEntityFeature.STOP
    | MediaPlayerEntityFeature.TURN_OFF
    | MediaPlayerEntityFeature.VOLUME_SET
)


async def async_setup_entry(
    hass: HomeAssistant, entry: ConfigEntry, async_add_entities: AddEntitiesCallback
) -> None:
    data = hass.data[DOMAIN][entry.entry_id]
    async_add_entities([C220Speaker(hass, entry, data)])


class C220Speaker(MediaPlayerEntity):
    """The camera's speaker, reached over HTTP."""

    _attr_has_entity_name = True
    _attr_name = None
    _attr_should_poll = False
    _attr_supported_features = FEATURES
    _attr_media_content_type = "music"

    def __init__(self, hass: HomeAssistant, entry: ConfigEntry, data: dict) -> None:
        self.hass = hass
        self._entry = entry
        self._host = data["host"]
        self._port = data["port"]
        self._session: aiohttp.ClientSession = data["session"]
        self._attr_unique_id = f"c220_talk_{entry.entry_id}"
        self._attr_device_info = {
            "identifiers": {("c220_talk", entry.entry_id)},
            "name": entry.title,
            "manufacturer": "eufy (own stack)",
            "model": "T8418N",
            "configuration_url": f"http://{data['host']}:{data['port']}/",
        }
        self._attr_state = MediaPlayerState.IDLE
        self._volume = 26 / MAX_SPEAKER_VOLUME  # stack.sh starts the DAC at 30
        self._idle_handle: asyncio.TimerHandle | None = None

    @property
    def base_url(self) -> str:
        return f"http://{self._host}:{self._port}"

    async def async_will_remove_from_hass(self) -> None:
        self._cancel_idle()

    def _cancel_idle(self) -> None:
        if self._idle_handle is not None:
            self._idle_handle.cancel()
            self._idle_handle = None

    def _schedule_idle(self, seconds: float) -> None:
        self._cancel_idle()
        self._attr_state = MediaPlayerState.PLAYING
        self.async_write_ha_state()
        self._idle_handle = self.hass.loop.call_later(seconds, self._go_idle)

    def _go_idle(self) -> None:
        self._idle_handle = None
        self._attr_state = MediaPlayerState.IDLE
        self.async_write_ha_state()

    # ---- audio ---------------------------------------------------------

    async def _download(self, media_id: str) -> bytes:
        if not media_id.startswith(("http://", "https://")):
            raise HomeAssistantError(f"not a URL: {media_id}")
        async with self._session.get(media_id, timeout=aiohttp.ClientTimeout(total=20)) as resp:
            if resp.status != 200:
                raise HomeAssistantError(f"fetch {media_id}: HTTP {resp.status}")
            return await resp.read()

    async def _to_wav(self, body: bytes) -> bytes:
        if body[:4] == WAV_MAGIC:
            return body
        ffmpeg = shutil.which("ffmpeg")
        if ffmpeg is None:
            raise HomeAssistantError(
                "the audio is not WAV and ffmpeg is not available in this Home Assistant"
            )
        proc = await asyncio.create_subprocess_exec(
            ffmpeg,
            "-hide_banner",
            "-loglevel", "error",
            "-i", "pipe:0",
            "-f", "wav",
            "-acodec", "pcm_s16le",
            "-ac", "1",
            "-ar", "16000",
            "pipe:1",
            stdin=asyncio.subprocess.PIPE,
            stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.PIPE,
        )
        out, err = await proc.communicate(body)
        if proc.returncode != 0 or not out:
            raise HomeAssistantError(f"ffmpeg could not decode the audio: {err.decode()[:200]}")
        return out

    async def _post(self, wav: bytes) -> dict:
        async with self._session.post(
            f"{self.base_url}/api/talk",
            data=wav,
            headers={"Content-Type": "audio/wav"},
            timeout=aiohttp.ClientTimeout(total=30),
        ) as resp:
            if resp.status != 200:
                raise HomeAssistantError(f"talk failed: HTTP {resp.status} {await resp.text()}")
            return await resp.json(content_type=None)

    async def _resolve(self, media_id: str) -> str:
        """Turn a media_source id into a URL HA can actually hand over.

        `tts.speak` does not pass a URL: it passes `media-source://tts/...`, and
        the media_source integration resolves that to a signed URL on HA itself.
        `async_process_play_media_url` makes a path absolute (internal URL, or the
        external one when configured), which is what the download below needs.
        """
        if media_id.startswith(("http://", "https://")):
            return media_id
        from homeassistant.components import media_source
        from homeassistant.components.media_player import async_process_play_media_url

        try:
            resolved = await media_source.async_resolve_media(self.hass, media_id, self.entity_id)
        except Exception as exc:  # MediaSourceError and friends
            raise HomeAssistantError(f"cannot resolve {media_id}: {exc}") from exc
        return async_process_play_media_url(self.hass, resolved.url)

    async def async_play_media(self, media_type: str, media_id: str, **kwargs) -> None:
        try:
            url = await self._resolve(media_id)
            wav = await self._to_wav(await self._download(url))
        except (aiohttp.ClientError, HomeAssistantError) as exc:
            # HA may not be able to reach the TTS URL itself in odd network setups
            # while the camera can; let the camera pull it before giving up.
            if media_id.startswith(("http://", "https://")):
                _LOGGER.debug("downloading %s failed (%s), asking the camera to fetch it", media_id, exc)
                result = await self._post_url(media_id)
                self._schedule_idle(result.get("ms", 1000) / 1000)
                return
            raise HomeAssistantError(str(exc)) from exc

        result = await self._post(wav)
        ms = result.get("ms") or max(1000, len(wav) * 1000 // 176400)
        self._schedule_idle(ms / 1000)

    async def _post_url(self, url: str) -> dict:
        async with self._session.post(
            f"{self.base_url}/api/talk",
            params={"url": url},
            timeout=aiohttp.ClientTimeout(total=30),
        ) as resp:
            if resp.status != 200:
                raise HomeAssistantError(f"talk(url) failed: HTTP {resp.status} {await resp.text()}")
            return await resp.json(content_type=None)

    async def async_media_stop(self) -> None:
        self._cancel_idle()
        async with self._session.get(
            f"{self.base_url}/api/talk", params={"stop": 1}, timeout=aiohttp.ClientTimeout(total=10)
        ) as resp:
            _ = await resp.text()
        self._attr_state = MediaPlayerState.IDLE
        self.async_write_ha_state()

    async def async_turn_off(self) -> None:
        await self.async_media_stop()

    # ---- volume --------------------------------------------------------

    @property
    def volume_level(self) -> float:
        return self._volume

    async def async_set_volume_level(self, volume: float) -> None:
        level = round(max(0.0, min(1.0, volume)) * MAX_SPEAKER_VOLUME)
        async with self._session.get(
            f"{self.base_url}/api/controls",
            params={"spk.vol": level},
            timeout=aiohttp.ClientTimeout(total=10),
        ) as resp:
            if resp.status != 200:
                raise HomeAssistantError(f"volume failed: HTTP {resp.status}")
        self._volume = volume
        self.async_write_ha_state()
