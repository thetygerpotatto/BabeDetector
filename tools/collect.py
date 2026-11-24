#!/usr/bin/env python3
"""
collect.py - grab frames from the ESP32-CAM collector firmware and save them
as lossless PNGs for your training dataset.

Near-duplicate frames (nothing moved) are skipped automatically, so you can
leave it running all night without ending up with 10,000 identical images.

Examples:
  python collect.py --url http://192.168.1.50 --session day_doll_blanket
  python collect.py --url http://192.168.1.50 --session night_ir --interval 5 --count 200
  python collect.py --url http://192.168.1.50 --session empty_crib --min-diff 0   # keep everything
"""
import argparse
import io
import sys
import time
import urllib.request
from datetime import datetime
from pathlib import Path

import numpy as np
from PIL import Image


def fetch_frame(url: str, timeout: float) -> Image.Image:
    with urllib.request.urlopen(f"{url.rstrip('/')}/capture.bmp?t={time.time()}", timeout=timeout) as r:
        data = r.read()
    img = Image.open(io.BytesIO(data))
    img.load()
    return img.convert("L")


def thumb(img: Image.Image) -> np.ndarray:
    """Small float thumbnail used to measure how much the scene changed."""
    return np.asarray(img.resize((80, 60), Image.BILINEAR), dtype=np.float32)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--url", required=True, help="ESP32-CAM base URL, e.g. http://192.168.1.50")
    ap.add_argument("--out", default="data/raw", help="output folder (default: data/raw)")
    ap.add_argument("--session", required=True,
                    help="short scenario name used in file names, e.g. night_ir_doll_prone")
    ap.add_argument("--interval", type=float, default=2.0, help="seconds between captures (default 2)")
    ap.add_argument("--count", type=int, default=0, help="stop after saving N images (0 = until Ctrl+C)")
    ap.add_argument("--min-diff", type=float, default=3.0,
                    help="skip frames whose mean pixel change vs the last saved frame is below this "
                         "(0-255 scale, default 3; use 0 to keep every frame)")
    ap.add_argument("--timeout", type=float, default=10.0, help="HTTP timeout in seconds")
    args = ap.parse_args()

    out_dir = Path(args.out) / args.session
    out_dir.mkdir(parents=True, exist_ok=True)

    saved = skipped = errors = 0
    last = None
    print(f"Saving to {out_dir.resolve()}  (Ctrl+C to stop)")
    try:
        while args.count == 0 or saved < args.count:
            t0 = time.time()
            try:
                img = fetch_frame(args.url, args.timeout)
                errors = 0
            except Exception as e:  # network hiccup, camera busy, etc.
                errors += 1
                wait = min(30, 2 ** errors)
                print(f"\n  capture failed ({e}); retrying in {wait}s")
                time.sleep(wait)
                continue

            t = thumb(img)
            diff = float(np.abs(t - last).mean()) if last is not None else 999.0
            if diff >= args.min_diff:
                name = f"{args.session}_{datetime.now():%Y%m%d-%H%M%S}_{saved:04d}.png"
                img.save(out_dir / name)
                last = t
                saved += 1
            else:
                skipped += 1

            print(f"\r  saved {saved}  skipped {skipped}  last change {diff:5.1f}  "
                  f"size {img.width}x{img.height}   ", end="", flush=True)
            time.sleep(max(0.0, args.interval - (time.time() - t0)))
    except KeyboardInterrupt:
        pass
    print(f"\nDone: {saved} images saved, {skipped} near-duplicates skipped -> {out_dir}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
