#!/usr/bin/env python3
"""
watch_status.py - poll the detector's /status endpoint and print alerts.
A starting point for wiring the detector into notifications (Telegram, MQTT, etc.).

  python watch_status.py --url http://192.168.1.50
"""
import argparse
import json
import time
import urllib.request
from datetime import datetime


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", required=True)
    ap.add_argument("--interval", type=float, default=1.0)
    args = ap.parse_args()

    last_alert = None
    while True:
        try:
            with urllib.request.urlopen(args.url.rstrip("/") + "/status", timeout=5) as r:
                s = json.load(r)
        except Exception as e:
            print(f"{datetime.now():%H:%M:%S}  camera unreachable: {e}")
            time.sleep(5)
            continue

        if s.get("face_down"):           # .get(): older firmware has no posture fields
            alert = "BABY FACE DOWN"
        elif not s["present"]:
            alert = "NO BABY DETECTED"
        elif s["outside_crib"]:
            alert = "BABY OUTSIDE CRIB AREA"
        elif s["near_edge"]:
            alert = "BABY NEAR EDGE"
        else:
            alert = None

        line = (f"{datetime.now():%H:%M:%S}  present={s['present']!s:5}  zone={s['zone']:<14} "
                f"posture={s.get('posture', '?'):<9} "
                f"x={s['x']:.2f} y={s['y']:.2f} conf={s['confidence']:.2f}  {s['total_ms']} ms")
        if alert and alert != last_alert:
            line += f"   <-- {alert}"   # hook your notification here
        print(line)
        last_alert = alert
        time.sleep(args.interval)


if __name__ == "__main__":
    main()
