"""Same-origin audio path and card assets for the camera's push-to-talk.

A browser will not stream a microphone to `http://<camera>:8080` from a page
served over https (mixed content), and the camera's own TLS certificate on 8443
is self-signed, so a fetch to it fails certificate validation. Rather than ask
everyone to install a CA, the card talks to Home Assistant and Home Assistant
talks to the camera: same origin, valid certificate, working microphone.

Everything downstream of the browser is one long request to the camera's
`/api/talk?stream=1`, fed from a websocket. That is deliberate: a request per
200 ms chunk was measured to sound chopped, because each one has to complete a
round trip before the next 200 ms of audio lands, and every gap drains the
camera's FIFO. One held-open request leaves the codec's drain rate as the only
clock, so the audio arrives continuously.

The card itself is served from this component and registered as an extra
frontend module, so nothing has to be copied into /config/www by hand.
"""

from __future__ import annotations

import asyncio
import json
import logging
from pathlib import Path

import aiohttp
from aiohttp import WSMsgType, web

from homeassistant.components.frontend import add_extra_js_url
from homeassistant.components.http import HomeAssistantView, StaticPathConfig
from homeassistant.core import HomeAssistant

from .const import DOMAIN

_LOGGER = logging.getLogger(__name__)

CARD_URL = "/c220_talk/c220-ptt.js"
STATIC_URL = "/c220_talk"

# The module URL carries the version, because a browser (and the Companion app's
# webview) happily keeps serving the JS it cached at the old URL. Without this an
# update looks deployed and does nothing until the frontend cache is cleared.
VERSION = json.loads((Path(__file__).parent / "manifest.json").read_text())["version"]

# 2 s of mu-law at 8 kHz. Past this the talker is ahead of the codec and dropping
# the oldest audio beats letting the delay grow without bound.
MAX_QUEUED = 16000


def camera_for(hass: HomeAssistant) -> str | None:
    """Base URL of the loaded camera, or None when no entry is set up."""
    for data in hass.data.get(DOMAIN, {}).values():
        if isinstance(data, dict) and "host" in data:
            return f"http://{data['host']}:{data['port']}"
    return None


class C220TalkProxyView(HomeAssistantView):
    """Plain HTTP talk: one body in, one answer out (TTS clips, curl, scripts)."""

    url = "/api/c220_talk/{tail}"
    name = "api:c220_talk:proxy"
    requires_auth = True

    def __init__(self, hass: HomeAssistant) -> None:
        self.hass = hass

    async def _forward(self, request: web.Request, **_kwargs) -> web.StreamResponse:
        base = camera_for(self.hass)
        if base is None:
            return web.json_response({"ok": False, "error": "no camera set up"}, status=503)

        tail = request.match_info["tail"]
        if tail not in ("talk", "stream"):
            raise web.HTTPNotFound()

        session = aiohttp.ClientSession()
        try:
            if request.method == "GET":
                async with session.get(f"{base}/api/talk", params=dict(request.query)) as resp:
                    return web.Response(
                        body=await resp.read(),
                        status=resp.status,
                        content_type="application/json",
                    )
            headers = {}
            ctype = request.headers.get("Content-Type")
            if ctype:
                headers["Content-Type"] = ctype
            async with session.post(
                f"{base}/api/talk",
                params=dict(request.query),
                data=request.content.iter_chunked(1600),
                headers=headers,
                timeout=aiohttp.ClientTimeout(total=None, sock_read=120),
            ) as resp:
                return web.Response(
                    body=await resp.read(),
                    status=resp.status,
                    content_type="application/json",
                )
        except aiohttp.ClientError as exc:
            _LOGGER.debug("talk proxy to %s failed: %s", base, exc)
            return web.json_response({"ok": False, "error": str(exc)}, status=502)
        finally:
            await session.close()

    post = _forward
    get = _forward


class C220TalkSocket(HomeAssistantView):
    """Live microphone: websocket from the card, one streaming POST to the camera.

    No framing of our own - each binary message is raw mu-law at 8 kHz, exactly
    what the camera's `?stream=1` writes as it arrives. Closing the socket ends
    the camera request, which is how the speaker is handed back.
    """

    url = "/api/c220_talk/ws"
    name = "api:c220_talk:ws"
    # A browser cannot set an Authorization header on a WebSocket, and HA only
    # validates bearer headers for view auth (the query-string form exists for
    # /api/websocket only). So the token is taken from the query and checked
    # here, which is the same validation the header path does.
    requires_auth = False

    def __init__(self, hass: HomeAssistant) -> None:
        self.hass = hass

    def _authorized(self, request: web.Request) -> bool:
        token = request.query.get("access_token", "")
        if not token:
            header = request.headers.get("Authorization", "")
            if header.startswith("Bearer "):
                token = header[7:]
        return bool(token) and self.hass.auth.async_validate_access_token(token) is not None

    async def get(self, request: web.Request) -> web.StreamResponse:
        if not self._authorized(request):
            return web.Response(status=401, text="unauthorized")
        base = camera_for(self.hass)
        if base is None:
            return web.json_response({"ok": False, "error": "no camera set up"}, status=503)

        ws = web.WebSocketResponse(heartbeat=20, max_msg_size=1 << 16)
        await ws.prepare(request)

        queue: asyncio.Queue[bytes | None] = asyncio.Queue()
        queued = 0
        stopped = asyncio.Event()

        async def feed():
            nonlocal queued
            while True:
                chunk = await queue.get()
                if chunk is None:
                    return
                queued -= len(chunk)
                yield chunk

        async def to_camera() -> None:
            timeout = aiohttp.ClientTimeout(total=None, sock_read=None, sock_connect=10)
            try:
                async with aiohttp.ClientSession(timeout=timeout) as session:
                    async with session.post(
                        f"{base}/api/talk",
                        params={"stream": "1"},
                        data=feed(),
                        headers={"Content-Type": "audio/basic"},
                    ) as resp:
                        if resp.status != 200:
                            _LOGGER.warning("talk stream: camera said %s", resp.status)
                        else:
                            await resp.read()
            except aiohttp.ClientError as exc:
                _LOGGER.debug("talk stream to %s stopped: %s", base, exc)
            except asyncio.CancelledError:
                raise
            finally:
                stopped.set()

        task = asyncio.create_task(to_camera())
        try:
            async for msg in ws:
                if msg.type == WSMsgType.BINARY and msg.data:
                    if queued > MAX_QUEUED:
                        # Drop the stale backlog rather than drift behind the talker.
                        while not queue.empty():
                            stale = queue.get_nowait()
                            if stale:
                                queued -= len(stale)
                    queue.put_nowait(bytes(msg.data))
                    queued += len(msg.data)
                elif msg.type == WSMsgType.ERROR:
                    break
                if stopped.is_set():
                    break
        finally:
            queue.put_nowait(None)
            try:
                await asyncio.wait_for(task, timeout=15)
            except (asyncio.TimeoutError, asyncio.CancelledError):
                task.cancel()
        return ws


async def async_setup_views(hass: HomeAssistant) -> None:
    """Register the views, the card file and the frontend module once."""
    if hass.data.get(f"{DOMAIN}_views"):
        return
    hass.data[f"{DOMAIN}_views"] = True

    hass.http.register_view(C220TalkProxyView(hass))
    hass.http.register_view(C220TalkSocket(hass))

    www = Path(__file__).parent / "www"
    await hass.http.async_register_static_paths(
        [StaticPathConfig(STATIC_URL, str(www), False)]
    )
    add_extra_js_url(hass, f"{CARD_URL}?v={VERSION}", es5=False)
    _LOGGER.debug(
        "registered %s, %s and %s", CARD_URL, C220TalkSocket.url, C220TalkProxyView.url
    )
