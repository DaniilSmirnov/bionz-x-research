#!/bin/sh
# Local WiFiSync reference server (same core as the camera mod) for simulator tests.
# Serves ./data on 127.0.0.1:8765; acks persist in ./state.
cd "$(dirname "$0")"
exec ./wifisync_host --root data --port 8765 --state-dir state --duration 0 "$@"
