#!/usr/bin/env bash
# Send home Wi-Fi credentials to a BabeDetector board in setup mode.
#
# 1. Connect this computer to the board's hotspot "connect-to-config" (no password).
# 2. Run:  bash tools/set_wifi.sh            (asks for the network name and password)
#     or:  bash tools/set_wifi.sh "MyWiFi"   (asks only for the password)
# 3. Reconnect this computer to the home Wi-Fi.
#
# The password is typed hidden and is never written to disk.
# The ESP32 only joins 2.4 GHz networks.
set -euo pipefail

BOARD="${BOARD:-http://192.168.0.1}"

ssid="${1:-}"
if [[ -z "$ssid" ]]; then
    read -r -p "Wi-Fi name (SSID): " ssid
fi
if [[ -z "$ssid" ]]; then
    echo "The network name can't be empty." >&2
    exit 1
fi
read -r -s -p "Password for '$ssid' (empty for an open network): " password
echo

echo "Sending to $BOARD/update-creds ..."
if ! reply=$(curl -sS --fail-with-body --max-time 10 \
        --data-urlencode "ssid=$ssid" \
        --data-urlencode "password=$password" \
        "$BOARD/update-creds"); then
    echo "Failed: $reply" >&2
    echo "Is this computer connected to the 'connect-to-config' hotspot?" >&2
    exit 1
fi
unset password
echo "Board replied: $reply"
echo "The board is now trying '$ssid'. If it connects it saves the network and"
echo "shows up as http://babe-cam.local/; if not, the hotspot comes back."
