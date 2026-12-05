"""Home Assistant integration for the eufy C220 running the open firmware stack.

It exists for one reason: Home Assistant cannot push audio to an MQTT entity, so
the camera's speaker needs a real media_player to be reachable from
`tts.speak`, `media_player.play_media` and automations. Everything else about the
camera (PTZ, day/night, recording, sensors) is plain MQTT discovery and does not
need this component.
"""

from __future__ import annotations

import asyncio
import logging

import aiohttp

from homeassistant.config_entries import ConfigEntry
from homeassistant.const import CONF_HOST, CONF_PORT, Platform
from homeassistant.core import HomeAssistant
from homeassistant.exceptions import ConfigEntryNotReady
from homeassistant.helpers.aiohttp_client import async_get_clientsession

from .const import DOMAIN
from .http_api import async_setup_views

_LOGGER = logging.getLogger(__name__)

PLATFORMS: list[Platform] = [Platform.MEDIA_PLAYER]


async def async_setup_entry(hass: HomeAssistant, entry: ConfigEntry) -> bool:
    """Set up one camera from a config entry."""
    host = entry.data[CONF_HOST]
    port = entry.data[CONF_PORT]
    session = async_get_clientsession(hass)

    try:
        async with asyncio.timeout(10):
            async with session.get(f"http://{host}:{port}/api/status") as resp:
                if resp.status != 200:
                    raise ConfigEntryNotReady(f"status returned {resp.status}")
                status = await resp.json(content_type=None)
    except (aiohttp.ClientError, asyncio.TimeoutError, ValueError) as exc:
        raise ConfigEntryNotReady(f"camera at {host}:{port} unreachable: {exc}") from exc

    if not status.get("streaming", True):
        # Not fatal: the producer may still be settling after a boot.
        _LOGGER.warning("%s:%s is not streaming yet (%s)", host, port, status.get("state"))

    hass.data.setdefault(DOMAIN, {})
    hass.data[DOMAIN][entry.entry_id] = {
        "host": host,
        "port": port,
        "session": session,
        "status": status,
    }
    await hass.config_entries.async_forward_entry_setups(entry, PLATFORMS)
    # Proxy + card: registered once, on first entry. Without them the dashboard
    # button has nothing to post to.
    await async_setup_views(hass)
    return True


async def async_unload_entry(hass: HomeAssistant, entry: ConfigEntry) -> bool:
    """Unload a config entry."""
    unload_ok = await hass.config_entries.async_unload_platforms(entry, PLATFORMS)
    if unload_ok:
        hass.data[DOMAIN].pop(entry.entry_id, None)
    return unload_ok
