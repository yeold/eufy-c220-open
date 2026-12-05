"""Constants for the eufy C220 speaker integration."""

DOMAIN = "c220_talk"
DEFAULT_PORT = 8080
DEFAULT_NAME = "eufy C220"

# The camera's /api/controls takes the codec's DAC LINEOUT volume, 0..30, where
# 26 is 0 dB and 30 is +6 dB (see tools/rtsp/README.md).
MAX_SPEAKER_VOLUME = 30
