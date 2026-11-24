#!/usr/bin/env python3
"""
prep_dataset.py - turn Roboflow "COCO JSON" exports into a grayscale dataset
in Edge Impulse's native bounding-box format, ready to upload.

What it does
  * reads one or more Roboflow COCO exports (train/ valid/ test/ folders)
  * keeps only the labels you want and renames them (e.g. prone -> baby)
  * merges duplicate boxes created by renaming (same baby labelled twice)
  * converts images to grayscale (like the ESP32-CAM) and downsizes them
  * writes out/training and out/testing, each with images + bounding_boxes.labels

Examples
  # Babies & Cribs: keep only "baby"
  python prep_dataset.py --source downloads/babies-cribs --out data/edge_impulse

  # Posture datasets: every posture box is also a baby box
  python prep_dataset.py --source downloads/babies-cribs --source downloads/vtar-baby \
      --map prone=baby --map suspine=baby --map supine=baby --map sideways=baby --map lay=baby \
      --out data/edge_impulse

Upload afterwards with the Edge Impulse CLI (it picks up bounding_boxes.labels):
  edge-impulse-uploader --category training data/edge_impulse/training/*
  edge-impulse-uploader --category testing  data/edge_impulse/testing/*
"""
import argparse
import json
import random
import sys
from collections import Counter, defaultdict
from pathlib import Path

from PIL import Image, ImageOps

SPLIT_MAP = {"train": "training", "valid": "testing", "val": "testing", "test": "testing"}


def iou(a, b):
    ax2, ay2 = a["x"] + a["width"], a["y"] + a["height"]
    bx2, by2 = b["x"] + b["width"], b["y"] + b["height"]
    iw = max(0, min(ax2, bx2) - max(a["x"], b["x"]))
    ih = max(0, min(ay2, by2) - max(a["y"], b["y"]))
    inter = iw * ih
    union = a["width"] * a["height"] + b["width"] * b["height"] - inter
    return inter / union if union > 0 else 0.0


def dedupe(boxes, thr):
    """Drop boxes with the same label that overlap an already-kept box by IoU >= thr."""
    kept = []
    for b in sorted(boxes, key=lambda b: b["width"] * b["height"], reverse=True):
        if all(not (k["label"] == b["label"] and iou(k, b) >= thr) for k in kept):
            kept.append(b)
    return kept


def find_coco_jsons(source: Path):
    """Yield (split_name, json_path). Handles Roboflow layout and a single flat json."""
    found = []
    for sub in sorted(source.iterdir()):
        if sub.is_dir():
            for j in sub.glob("*.json"):
                found.append((sub.name.lower(), j))
    if not found:
        for j in source.glob("*.json"):
            found.append((None, j))  # no split info -> random split later
    return found


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--source", action="append", required=True, type=Path,
                    help="Roboflow COCO export folder (repeat for several datasets)")
    ap.add_argument("--out", required=True, type=Path, help="output folder")
    ap.add_argument("--keep", action="append", default=None,
                    help="label to keep after mapping (repeatable, default: baby)")
    ap.add_argument("--map", action="append", default=[], metavar="OLD=NEW",
                    help="rename a label, e.g. --map prone=baby (repeatable, case-insensitive)")
    ap.add_argument("--max-side", type=int, default=320,
                    help="downscale so the longest side is at most this many px (default 320, like QVGA)")
    ap.add_argument("--min-box", type=int, default=6,
                    help="drop boxes smaller than this many px (after resizing) on either side")
    ap.add_argument("--dedupe-iou", type=float, default=0.6,
                    help="merge same-label boxes overlapping at least this much (default 0.6)")
    ap.add_argument("--empty", choices=["keep", "drop"], default="keep",
                    help="images with no kept boxes: keep as negatives (empty crib etc.) or drop")
    ap.add_argument("--test-ratio", type=float, default=0.2,
                    help="test share when a source has no train/valid/test split (default 0.2)")
    ap.add_argument("--seed", type=int, default=42)
    args = ap.parse_args()

    keep = {k.lower() for k in (args.keep or ["baby"])}
    rename = {}
    for m in args.map:
        if "=" not in m:
            ap.error(f"--map expects OLD=NEW, got {m!r}")
        old, new = m.split("=", 1)
        rename[old.strip().lower()] = new.strip().lower()

    rng = random.Random(args.seed)
    labels_out = {"training": {}, "testing": {}}
    stats = Counter()
    label_counts = Counter()
    seen_labels = Counter()

    for split in labels_out:
        (args.out / split).mkdir(parents=True, exist_ok=True)

    for source in args.source:
        if not source.is_dir():
            print(f"ERROR: {source} is not a folder", file=sys.stderr)
            return 1
        jsons = find_coco_jsons(source)
        if not jsons:
            print(f"ERROR: no COCO .json found in {source} (export from Roboflow as 'COCO JSON')",
                  file=sys.stderr)
            return 1
        prefix = source.name.replace(" ", "_")

        for split_name, jpath in jsons:
            coco = json.loads(jpath.read_text(encoding="utf-8"))
            cats = {c["id"]: c["name"].strip().lower() for c in coco.get("categories", [])}
            anns = defaultdict(list)
            for a in coco.get("annotations", []):
                anns[a["image_id"]].append(a)

            for im in coco.get("images", []):
                src_img = jpath.parent / im["file_name"]
                if not src_img.exists():
                    stats["missing_image"] += 1
                    continue

                if split_name in SPLIT_MAP:
                    split = SPLIT_MAP[split_name]
                else:
                    split = "testing" if rng.random() < args.test_ratio else "training"

                img = ImageOps.exif_transpose(Image.open(src_img)).convert("L")
                w0, h0 = img.size
                scale = min(1.0, args.max_side / max(w0, h0))
                if scale < 1.0:
                    img = img.resize((max(1, round(w0 * scale)), max(1, round(h0 * scale))), Image.LANCZOS)
                w1, h1 = img.size

                boxes = []
                for a in anns.get(im["id"], []):
                    raw = cats.get(a["category_id"], "?")
                    seen_labels[raw] += 1
                    label = rename.get(raw, raw)
                    if label not in keep:
                        continue
                    x, y, bw, bh = a["bbox"]  # COCO: top-left x, y, width, height (pixels)
                    x0 = max(0, round(x * scale)); y0 = max(0, round(y * scale))
                    x1 = min(w1, round((x + bw) * scale)); y1 = min(h1, round((y + bh) * scale))
                    if x1 - x0 < args.min_box or y1 - y0 < args.min_box:
                        stats["tiny_box_dropped"] += 1
                        continue
                    boxes.append({"label": label, "x": x0, "y": y0, "width": x1 - x0, "height": y1 - y0})

                before = len(boxes)
                boxes = dedupe(boxes, args.dedupe_iou)
                stats["duplicate_box_merged"] += before - len(boxes)

                if not boxes and args.empty == "drop":
                    stats["empty_dropped"] += 1
                    continue

                tag = f"{split_name}_" if split_name else ""
                out_name = f"{prefix}_{tag}{Path(im['file_name']).stem}.jpg"
                img.save(args.out / split / out_name, quality=95)
                labels_out[split][out_name] = boxes
                stats[f"{split}_images"] += 1
                stats["empty_kept" if not boxes else "with_baby"] += 1
                for b in boxes:
                    label_counts[b["label"]] += 1

    for split, bb in labels_out.items():
        (args.out / split / "bounding_boxes.labels").write_text(
            json.dumps({"version": 1, "type": "bounding-box-labels", "boundingBoxes": bb}, indent=1),
            encoding="utf-8")

    print("Labels found in sources:", dict(seen_labels.most_common()))
    print("Boxes written:          ", dict(label_counts))
    print("Summary:                ", dict(stats))
    print(f"Output: {args.out.resolve()}/training and /testing")
    if not label_counts:
        print("WARNING: no boxes kept - check --keep/--map against the label names listed above.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
