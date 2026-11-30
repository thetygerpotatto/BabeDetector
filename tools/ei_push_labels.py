#!/usr/bin/env python3
"""
ei_push_labels.py - copy the box labels from a relabelled export (tools/relabel.py)
back into the SAME Edge Impulse project, without re-uploading any image.

It uses the Edge Impulse Studio API:
  * lists the project's samples (training + testing)
  * matches each one to an entry of <dataset>/info.labels
  * for every sample whose box labels differ, keeps the project's own boxes
    (same position and size) and only changes their label

Nothing is changed unless you pass --apply. Without it, it's a dry run that
shows how many samples match and what would change.

You need a project API key: Edge Impulse Studio -> Dashboard -> Keys.
The script asks for it (input hidden), or reads the EI_API_KEY variable.

  python tools/ei_push_labels.py dataset            # dry run
  python tools/ei_push_labels.py dataset --apply    # really change the labels

Create a version first (Dashboard -> Versioning) so you can go back.
"""
import argparse
import getpass
import json
import os
import sys
import time
import urllib.error
import urllib.request
from collections import Counter
from pathlib import Path

API = "https://studio.edgeimpulse.com/v1"


class Client:
    def __init__(self, key: str, base: str):
        self.key, self.base = key, base.rstrip("/")

    def call(self, method, path, body=None):
        data = json.dumps(body).encode() if body is not None else None
        for attempt in range(5):
            req = urllib.request.Request(self.base + path, data=data, method=method,
                                         headers={"x-api-key": self.key, "Content-Type": "application/json",
                                                  "Accept": "application/json"})
            try:
                with urllib.request.urlopen(req, timeout=60) as r:
                    res = json.load(r)
            except urllib.error.HTTPError as e:
                if e.code == 429 or e.code >= 500:          # rate limit / server hiccup: wait and retry
                    time.sleep(2 ** attempt)
                    continue
                raise SystemExit(f"API error {e.code} on {method} {path}: {e.read()[:300].decode(errors='replace')}")
            if not res.get("success", False):
                raise SystemExit(f"API error on {method} {path}: {res.get('error')}")
            return res
        raise SystemExit(f"Gave up after retries: {method} {path}")


def export_key(entry):
    """'training/X.jpg.77678n3g.ingestion-abc.jpg' -> 'X.jpg.77678n3g'"""
    base = entry["path"].rsplit("/", 1)[-1]
    return base.split(".ingestion-")[0]


def match(samples, entries):
    """Returns {sample id: export entry}, plus the unmatched samples and entries."""
    by_key = {}
    for e in entries:
        by_key.setdefault((e["category"], export_key(e)), e)
    matched, rest = {}, []
    used = set()
    for s in samples:                                  # 1) exact stored filename
        e = by_key.get((s["category"], s["filename"]))
        if e is not None and id(e) not in used:
            matched[s["id"]] = e; used.add(id(e))
        else:
            rest.append(s)
    left = [e for e in entries if id(e) not in used]
    unmatched = []
    for s in rest:                                     # 2) filename starts with the export name + "."
        cands = [e for e in left if e["category"] == s["category"] and
                 (s["filename"] == e["name"] or s["filename"].startswith(e["name"] + "."))]
        if len(cands) == 1:
            matched[s["id"]] = cands[0]; left.remove(cands[0])
        else:
            unmatched.append(s)
    return matched, unmatched, left


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("dataset", type=Path, help="exported dataset folder relabelled with tools/relabel.py")
    ap.add_argument("--apply", action="store_true", help="really change the labels (default: dry run)")
    ap.add_argument("--disable-excluded", action="store_true",
                    help="also disable (not delete) samples you excluded with X in relabel.py")
    ap.add_argument("--api", default=API, help=argparse.SUPPRESS)
    args = ap.parse_args()

    info = args.dataset / "info.labels"
    if not info.exists():
        sys.exit(f"ERROR: {info} not found")
    entries = json.loads(info.read_text(encoding="utf-8"))["files"]
    orig_path = args.dataset / ".orig" / "info.labels"
    orig = json.loads(orig_path.read_text(encoding="utf-8"))["files"] if orig_path.exists() else entries
    kept = {e["path"] for e in entries}
    excluded = [e for e in orig if e["path"] not in kept]

    key = os.environ.get("EI_API_KEY") or getpass.getpass("Edge Impulse project API key (input hidden): ").strip()
    api = Client(key, args.api)
    pid = api.call("GET", "/api/projects/api-key-info")["projectId"]
    print(f"Project id {pid}")

    samples = []
    for cat in ("training", "testing"):
        offset = 0
        while True:
            res = api.call("GET", f"/api/{pid}/raw-data?category={cat}&limit=500&offset={offset}"
                                  "&includeDisabled=both&excludeSensors=true")
            samples += res["samples"]
            offset += len(res["samples"])
            if not res["samples"] or offset >= res["totalCount"]:
                break
    print(f"{len(samples)} samples in the project, {len(entries)} entries in {info} "
          f"({len(excluded)} excluded)")
    for name, src in (("project", [(s["category"], s["boundingBoxes"], s.get("isDisabled")) for s in samples]),
                      ("local  ", [(e["category"], e["boundingBoxes"], False) for e in entries])):
        boxes = Counter((c, b["label"]) for c, bbs, off in src if not off for b in bbs)
        empty = Counter(c for c, bbs, off in src if not off and not bbs)
        print(f"  {name} boxes: " + ", ".join(f"{c}/{l}={n}" for (c, l), n in sorted(boxes.items()))
              + "  | no boxes: " + ", ".join(f"{c}={n}" for c, n in sorted(empty.items())))

    matched, unmatched, left = match(samples, entries + excluded)
    print(f"Matched {len(matched)} samples. Unmatched: {len(unmatched)} in the project, "
          f"{len(left)} in the export.")
    for s in unmatched[:5]:
        print(f"  project only: id {s['id']} {s['category']} {s['filename']}")
    for e in left[:5]:
        print(f"  export only:  {e['path']}")
    if unmatched or left:
        print("  (unmatched samples are left untouched)")

    excluded_paths = {e["path"] for e in excluded}
    todo, disable, why = [], [], Counter()
    for s in samples:
        e = matched.get(s["id"])
        if e is None:
            continue
        if e["path"] in excluded_paths:
            if not s.get("isDisabled"):
                disable.append(s)
            continue
        want = Counter(b["label"] for b in e["boundingBoxes"])
        if not s["boundingBoxes"] or not want:
            continue
        if len(want) != 1 or len(s["boundingBoxes"]) != len(e["boundingBoxes"]):
            why["box count differs from the export (skipped)"] += 1
            continue
        label = next(iter(want))
        if all(b["label"] == label for b in s["boundingBoxes"]):
            continue
        todo.append((s, label))
        why[f"-> {label}"] += 1

    print(f"\nSamples to change: {len(todo)}  {dict(why)}")
    if args.disable_excluded:
        print(f"Samples to disable: {len(disable)}")
    if not args.apply:
        print("\nDry run - nothing changed. Run again with --apply to change the labels.")
        return 0

    for n, (s, label) in enumerate(todo, 1):
        boxes = [dict(b, label=label) for b in s["boundingBoxes"]]   # same boxes, new label
        api.call("POST", f"/api/{pid}/raw-data/{s['id']}/bounding-boxes", {"boundingBoxes": boxes})
        print(f"\r  updated {n}/{len(todo)}", end="", flush=True)
    print()
    if args.disable_excluded:
        for s in disable:
            api.call("POST", f"/api/{pid}/raw-data/{s['id']}/disable", {})
        print(f"  disabled {len(disable)}")
    print("Done. Check a few samples in Data acquisition, then retrain (Generate features first).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
