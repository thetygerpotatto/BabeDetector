#!/usr/bin/env python3
"""
relabel.py - quickly set the posture label of an exported Edge Impulse dataset
with the keyboard. Standard library only: it serves a small page on
http://127.0.0.1:8000 and opens it in your browser.

Keys (in the browser page)
  Up arrow      face_up    and go to the next image
  Down arrow    face_down  and go to the next image
  Space         keep the current label, mark as reviewed, next image
  Left / Right  previous / next image without changing anything
  X / Delete    exclude the image from the dataset (press again to include it)
  N             jump to the next image you haven't reviewed

The key applies to every box in the image. Images without boxes (empty crib)
are skipped unless you pass --include-empty.

Every keypress is saved immediately:
  * the original label files are backed up once to <dataset>/.orig/
  * your decisions go to <dataset>/relabel_progress.json (so you can stop and resume)
  * info.labels, training/ and testing/ info.labels and bounding_boxes.labels are
    regenerated from the backup + your decisions

Examples
  python tools/relabel.py dataset
  python tools/relabel.py dataset --filter face_down       # only names containing "face_down"
  python tools/relabel.py dataset --filter Babies_-_Cribs --include-empty

Afterwards, import the result into Edge Impulse (this REPLACES the project's data):
  cd dataset && edge-impulse-uploader --clean --info-file info.labels
"""
import argparse
import json
import os
import shutil
import sys
import threading
import webbrowser
from collections import Counter
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

LABELS = ("face_up", "face_down")
LABEL_FILES = ("info.labels", "training/info.labels", "testing/info.labels",
               "training/bounding_boxes.labels", "testing/bounding_boxes.labels")
CONTENT_TYPES = {".jpg": "image/jpeg", ".jpeg": "image/jpeg", ".png": "image/png", ".bmp": "image/bmp"}


def write_json_atomic(path: Path, data) -> None:
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(data, separators=(",", ":")), encoding="utf-8")
    os.replace(tmp, path)      # never leaves a half-written file behind


class Dataset:
    def __init__(self, root: Path):
        self.root = root
        self.orig_dir = root / ".orig"
        self.progress_path = root / "relabel_progress.json"
        self.lock = threading.Lock()

        if not (root / "info.labels").exists():
            sys.exit(f"ERROR: {root / 'info.labels'} not found - point this at the exported dataset folder")
        if not self.orig_dir.exists():
            self.orig_dir.mkdir()
            for rel in LABEL_FILES:
                src = root / rel
                if src.exists():
                    dst = self.orig_dir / rel
                    dst.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(src, dst)
            print(f"Backed up the original label files to {self.orig_dir}")

        self.files = json.loads((self.orig_dir / "info.labels").read_text(encoding="utf-8"))["files"]
        self.by_path = {f["path"]: f for f in self.files}
        # progress: path -> {"label": "face_up"|"face_down"|None, "exclude": bool}
        self.progress = {}
        if self.progress_path.exists():
            self.progress = json.loads(self.progress_path.read_text(encoding="utf-8"))
            self.progress = {p: v for p, v in self.progress.items() if p in self.by_path}

    @staticmethod
    def original_label(f):
        c = Counter(b["label"] for b in f["boundingBoxes"])
        return c.most_common(1)[0][0] if c else None

    def current(self, f):
        """(label, excluded, reviewed) of one file entry."""
        p = self.progress.get(f["path"])
        if p is None:
            return self.original_label(f), False, False
        return p.get("label") or self.original_label(f), bool(p.get("exclude")), True

    def output_entry(self, f):
        label, excluded, reviewed = self.current(f)
        if excluded:
            return None
        if not reviewed:
            return f                                      # untouched images stay exactly as exported
        out = json.loads(json.dumps(f))                   # deep copy
        if label and out["boundingBoxes"]:
            for b in out["boundingBoxes"]:
                b["label"] = label
            if isinstance(out.get("label"), dict) and out["label"].get("type") == "label":
                out["label"]["label"] = label
        return out

    def save(self):
        write_json_atomic(self.progress_path, self.progress)
        entries = [e for e in (self.output_entry(f) for f in self.files) if e]
        write_json_atomic(self.root / "info.labels", {"version": 1, "files": entries})
        for split in ("training", "testing"):
            if not (self.root / split).is_dir():
                continue
            prefix = split + "/"
            own = [dict(e, path=e["path"][len(prefix):]) for e in entries if e["path"].startswith(prefix)]
            write_json_atomic(self.root / split / "info.labels", {"version": 1, "files": own})
            write_json_atomic(self.root / split / "bounding_boxes.labels",
                              {"version": 1, "type": "bounding-box-labels",
                               "boundingBoxes": {e["path"]: e["boundingBoxes"] for e in own}})

    def set(self, path, label=None, exclude=None):
        with self.lock:
            f = self.by_path[path]
            cur_label, cur_excl, _ = self.current(f)
            if label is not None and label not in LABELS:
                raise ValueError(label)
            self.progress[path] = {"label": label or cur_label,
                                   "exclude": cur_excl if exclude is None else bool(exclude)}
            self.save()
            return self.item(f)

    def item(self, f):
        label, excluded, reviewed = self.current(f)
        return {"path": f["path"], "name": f["name"], "category": f["category"],
                "boxes": f["boundingBoxes"], "label": label, "excluded": excluded, "reviewed": reviewed}

    def counts(self):
        c = Counter()
        for f in self.files:
            label, excluded, reviewed = self.current(f)
            if excluded:
                c["excluded"] += 1
            elif f["boundingBoxes"]:
                c[label] += 1
            else:
                c["empty"] += 1
            c["reviewed"] += reviewed
        return dict(c)


PAGE = r"""<!doctype html><html><head><meta charset="utf-8"><title>Relabel</title>
<style>
:root{color-scheme:dark}
body{margin:0;font-family:system-ui,sans-serif;background:#111;color:#eee;display:flex;flex-direction:column;height:100vh}
header{padding:8px 12px;background:#1c1c1c;display:flex;gap:16px;flex-wrap:wrap;align-items:center;font-size:14px}
#stage{flex:1;display:flex;align-items:center;justify-content:center;min-height:0;position:relative}
canvas{max-width:100%;max-height:100%;image-rendering:pixelated}
#badge{position:absolute;top:12px;left:50%;transform:translateX(-50%);font-size:28px;font-weight:700;padding:4px 18px;border-radius:6px}
.face_up{background:#1e7f3a}.face_down{background:#b3261e}.none{background:#555}.excl{background:#333;color:#aaa;text-decoration:line-through}
footer{padding:6px 12px;background:#1c1c1c;font-size:13px;color:#aaa}
b{color:#fff}.rev{color:#7c7}.unrev{color:#fc6}
</style></head><body>
<header><span id="pos"></span><span id="name"></span><span id="counts"></span></header>
<div id="stage"><canvas id="c"></canvas><div id="badge"></div></div>
<footer><b>&uarr;</b> face_up &nbsp; <b>&darr;</b> face_down &nbsp; <b>Space</b> keep &amp; next &nbsp;
<b>&larr; &rarr;</b> move &nbsp; <b>X</b> exclude &nbsp; <b>N</b> next unreviewed &nbsp; &middot; every key is saved immediately</footer>
<script>
let items=[], i=0, counts={}, busy=false;
const cv=document.getElementById('c'), ctx=cv.getContext('2d'), cache=new Map();
const COLORS={face_up:'#2ecc71',face_down:'#ff4d4d'};
function img(k){const it=items[k]; if(!it) return null;
  if(!cache.has(it.path)){const im=new Image(); im.src='/img?p='+encodeURIComponent(it.path); cache.set(it.path,im)}
  return cache.get(it.path)}
function preload(){for(let d=1;d<=8;d++) img(i+d); for(const p of [...cache.keys()].slice(0,-40)) cache.delete(p)}
function draw(){
  const it=items[i]; if(!it){document.getElementById('name').textContent='nothing to show (check --filter)';return}
  const im=img(i);
  const paint=()=>{const s=Math.max(1,Math.floor(Math.min((innerWidth-20)/im.width,(innerHeight-120)/im.height)));
    cv.width=im.width*s; cv.height=im.height*s; ctx.imageSmoothingEnabled=false; ctx.drawImage(im,0,0,cv.width,cv.height);
    ctx.lineWidth=3; ctx.strokeStyle=it.excluded?'#888':(COLORS[it.label]||'#fff');
    for(const b of it.boxes) ctx.strokeRect(b.x*s,b.y*s,b.width*s,b.height*s)};
  if(im.complete&&im.naturalWidth) paint(); else im.onload=paint;
  const badge=document.getElementById('badge');
  badge.textContent=it.excluded?'excluded':(it.boxes.length?it.label.replace('_',' '):'no box');
  badge.className=it.excluded?'excl':(it.boxes.length?it.label:'none');
  document.getElementById('pos').innerHTML=`<b>${i+1}</b> / ${items.length} &middot; ${it.category} &middot; `+
    (it.reviewed?'<span class="rev">reviewed</span>':'<span class="unrev">not reviewed</span>')+
    (it.boxes.length>1?` &middot; ${it.boxes.length} boxes`:'');
  document.getElementById('name').textContent=it.name;
  document.getElementById('counts').innerHTML=`face_up <b>${counts.face_up||0}</b> &middot; face_down <b>${counts.face_down||0}</b> &middot; `+
    `empty ${counts.empty||0} &middot; excluded ${counts.excluded||0} &middot; reviewed ${counts.reviewed||0}`;
  preload();
}
async function set(body){
  if(busy) return; busy=true;
  try{const r=await fetch('/api/set',{method:'POST',body:JSON.stringify(Object.assign({path:items[i].path},body))});
    if(!r.ok) throw new Error(await r.text()); const j=await r.json(); items[i]=j.item; counts=j.counts;
    if(i<items.length-1) i++; draw()}
  catch(e){alert('Save failed: '+e.message)} finally{busy=false}}
addEventListener('keydown',e=>{
  if(!items.length) return;
  const it=items[i];
  if(e.key==='ArrowUp'&&it.boxes.length) set({label:'face_up'});
  else if(e.key==='ArrowDown'&&it.boxes.length) set({label:'face_down'});
  else if(e.key===' ') set({});
  else if(e.key==='x'||e.key==='X'||e.key==='Delete') set({exclude:!it.excluded});
  else if(e.key==='ArrowLeft'){i=Math.max(0,i-1);draw()}
  else if(e.key==='ArrowRight'){i=Math.min(items.length-1,i+1);draw()}
  else if(e.key==='n'||e.key==='N'){const k=items.findIndex((x,k)=>k>i&&!x.reviewed); if(k>=0){i=k;draw()}}
  else return;
  e.preventDefault()});
addEventListener('resize',draw);
fetch('/api/items').then(r=>r.json()).then(j=>{items=j.items;counts=j.counts;
  const k=items.findIndex(x=>!x.reviewed); i=k<0?0:k; draw()});
</script></body></html>"""


def make_handler(ds: Dataset, items):
    allowed = {it["path"] for it in items}

    class Handler(BaseHTTPRequestHandler):
        def send(self, code, body, ctype="application/json"):
            data = body if isinstance(body, bytes) else body.encode()
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-store" if ctype != "image/jpeg" else "max-age=3600")
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self):
            u = urlparse(self.path)
            if u.path == "/":
                return self.send(200, PAGE, "text/html; charset=utf-8")
            if u.path == "/api/items":
                with ds.lock:
                    data = {"items": [ds.item(ds.by_path[p["path"]]) for p in items], "counts": ds.counts()}
                return self.send(200, json.dumps(data))
            if u.path == "/img":
                p = parse_qs(u.query).get("p", [""])[0]
                if p not in allowed:                    # only files listed in info.labels
                    return self.send(404, "not found", "text/plain")
                fp = ds.root / p
                return self.send(200, fp.read_bytes(), CONTENT_TYPES.get(fp.suffix.lower(), "application/octet-stream"))
            self.send(404, "not found", "text/plain")

        def do_POST(self):
            if urlparse(self.path).path != "/api/set":
                return self.send(404, "not found", "text/plain")
            try:
                body = json.loads(self.rfile.read(int(self.headers.get("Content-Length", 0))))
                if body.get("path") not in allowed:
                    return self.send(400, "unknown path", "text/plain")
                item = ds.set(body["path"], body.get("label"), body.get("exclude"))
                with ds.lock:
                    counts = ds.counts()
                self.send(200, json.dumps({"item": item, "counts": counts}))
            except Exception as e:   # report to the page instead of dying
                self.send(500, f"{type(e).__name__}: {e}", "text/plain")

        def log_message(self, *args):
            pass

    return Handler


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("dataset", type=Path, help="exported Edge Impulse dataset folder (contains info.labels)")
    ap.add_argument("--filter", default="", help="only images whose name contains this text")
    ap.add_argument("--include-empty", action="store_true", help="also show images without boxes")
    ap.add_argument("--port", type=int, default=8000)
    ap.add_argument("--no-browser", action="store_true", help="don't open the browser automatically")
    args = ap.parse_args()

    ds = Dataset(args.dataset.resolve())
    items = [f for f in ds.files
             if args.filter in f["name"] and (args.include_empty or f["boundingBoxes"])]
    items.sort(key=lambda f: f["name"])           # keeps collection sessions in order

    server = ThreadingHTTPServer(("127.0.0.1", args.port), make_handler(ds, items))
    url = f"http://127.0.0.1:{args.port}/"
    print(f"{len(items)} images to review ({len(ds.files)} in the dataset). Open {url}  (Ctrl+C to stop)")
    if not args.no_browser:
        threading.Timer(0.5, webbrowser.open, [url]).start()
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    print("\nCounts:", ds.counts())
    print(f"Saved. Import with:  cd {args.dataset} && edge-impulse-uploader --clean --info-file info.labels")
    return 0


if __name__ == "__main__":
    sys.exit(main())
