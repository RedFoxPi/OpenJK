"""
Reference-screenshot regression check for a renderer (rd-vulkan by default).

The committed references (references/<renderer>/*.png) are this renderer's
own output from a known-good build - not rd-vanilla's - so that later work
(performance work in particular) can prove it didn't change what's drawn.

Two captures of the same scene are not pixel-identical, even with
fixedtime and sv_randomSeed: client time syncs to server snapshots with a
few milliseconds of jitter, which moves animations, weather particles and
fog puffs slightly. Comparing pixel-for-pixel would fail on every run, so
each scene is compared on a 4x4 box-downsampled image (per-pixel maximum
channel difference) with three metrics:

  mean    mean difference over the frame        - global shifts (brightness,
                                                   fog, lighting, gamma)
  frac16  share of pixels differing by > 16     - widespread small changes
  blob    largest 4-connected area of such       - something missing, moved
          pixels, in downsampled pixels (16        or drawn wrong in one
          full-resolution pixels each)             place; jitter is thin and
                                                   scattered, regressions are
                                                   contiguous

A scene can ask for coarser comparison with "reference_downsample" in
scenes.json (the force-protect shell's caustics rotate at 600 deg/s, so
their phase differs between captures).

`bless` captures (three runs of the same build by default; two
underestimated the spread) set each scene's limits from the largest noise
between any two of those runs: 2.5x the noise, with floors. `check` fails a scene that exceeds any limit, and writes
reference | current | heat map images for it.

Requires Pillow only (pip install pillow).

Usage:
  reference.py bless --refs references/rd-vulkan --runs RUN1_DIR RUN2_DIR [...]
  reference.py check --refs references/rd-vulkan --shots SHOTS_DIR --out DIFF_DIR
"""
import argparse
import datetime
import json
import re
import shutil
import subprocess
import sys
from collections import deque
from itertools import combinations
from pathlib import Path

from PIL import Image, ImageChops, ImageStat

DOWNSAMPLE = 4
PIXEL_THRESHOLD = 16
NOISE_FACTOR = 2.5
FLOORS = {"mean": 0.5, "frac16": 0.002, "blob": 12}
THRESHOLDS_FILE = "thresholds.json"
META_FILE = "meta.json"


def load(path: Path) -> Image.Image:
    return Image.open(path).convert("RGB")


def diff_map(a: Image.Image, b: Image.Image, downsample: int = DOWNSAMPLE) -> Image.Image:
    """Per-pixel maximum channel difference of the downsampled images (mode L)."""
    a = a.reduce(downsample)
    b = b.reduce(downsample)
    r, g, bl = ImageChops.difference(a, b).split()
    return ImageChops.lighter(ImageChops.lighter(r, g), bl)


def largest_blob(mask: Image.Image) -> int:
    """Largest 4-connected component of nonzero pixels in an L image."""
    w, h = mask.size
    data = bytearray(mask.tobytes())
    best = 0
    for start in range(w * h):
        if not data[start]:
            continue
        data[start] = 0
        size = 0
        queue = deque([start])
        while queue:
            i = queue.popleft()
            size += 1
            x, y = i % w, i // w
            for j, ok in ((i - 1, x > 0), (i + 1, x < w - 1), (i - w, y > 0), (i + w, y < h - 1)):
                if ok and data[j]:
                    data[j] = 0
                    queue.append(j)
        best = max(best, size)
    return best


def metrics(a: Image.Image, b: Image.Image, downsample: int = DOWNSAMPLE) -> dict:
    if a.size != b.size:
        return {"error": f"size {a.size} vs {b.size}"}
    d = diff_map(a, b, downsample)
    hist = d.histogram()
    total = d.size[0] * d.size[1]
    mask = d.point(lambda v: 255 if v > PIXEL_THRESHOLD else 0)
    return {
        "mean": ImageStat.Stat(d).mean[0],
        "frac16": sum(hist[PIXEL_THRESHOLD + 1:]) / total,
        "blob": largest_blob(mask),
        "identical": ImageChops.difference(a, b).getbbox() is None,
    }


def device_from_log(log: Path) -> str | None:
    if not log.is_file():
        return None
    m = re.search(r"rd-vulkan: initialized on (.+?) \(\d+x\d+\)", log.read_text(errors="replace"))
    return m.group(1) if m else None


def git_commit() -> str | None:
    try:
        return subprocess.run(["git", "rev-parse", "--short", "HEAD"], capture_output=True, text=True,
                              cwd=Path(__file__).parent, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return None


def scene_downsample(scenes_file: Path) -> dict:
    """Per-scene "reference_downsample" overrides from scenes.json: for a
    scene whose content is inherently time-varying at a fine scale (a fast
    rotating texture), coarser comparison still catches it going missing or
    wrong while ignoring its phase."""
    if not scenes_file.is_file():
        return {}
    manifest = json.loads(scenes_file.read_text())
    return {s["id"]: int(s["reference_downsample"]) for s in manifest.get("scenes", []) if "reference_downsample" in s}


def bless(args) -> int:
    runs = [Path(r) for r in args.runs]
    overrides = scene_downsample(args.scenes)
    scenes = sorted(p.stem for p in runs[0].glob("*.png"))
    if not scenes:
        print(f"error: no screenshots in {runs[0]}", file=sys.stderr)
        return 1
    if len(runs) < 2:
        print("warning: one run only - no noise measurement, the floors become the limits", file=sys.stderr)
    args.refs.mkdir(parents=True, exist_ok=True)

    # Scenes not in these runs keep their references and limits, so a
    # single scene can be re-blessed after a change that only affects it.
    thresholds_path = args.refs / THRESHOLDS_FILE
    thresholds = json.loads(thresholds_path.read_text()) if thresholds_path.is_file() else {}
    print(f"{'scene':26s} {'noise mean':>10s} {'frac16':>8s} {'blob':>5s}   ->  limits")
    for scene in scenes:
        downsample = overrides.get(scene, DOWNSAMPLE)
        noise = {"mean": 0.0, "frac16": 0.0, "blob": 0}
        for a, b in combinations(runs, 2):
            pa, pb = a / f"{scene}.png", b / f"{scene}.png"
            if not pb.is_file():
                print(f"error: {pb} missing", file=sys.stderr)
                return 1
            m = metrics(load(pa), load(pb), downsample)
            for k in noise:
                noise[k] = max(noise[k], m[k])
        limits = {k: max(FLOORS[k], NOISE_FACTOR * noise[k]) for k in noise}
        limits["blob"] = int(round(limits["blob"]))
        thresholds[scene] = {"limits": limits, "noise": noise, "downsample": downsample}
        shutil.copy(runs[0] / f"{scene}.png", args.refs / f"{scene}.png")
        print(f"{scene:26s} {noise['mean']:10.2f} {noise['frac16']:8.4f} {noise['blob']:5d}   ->  "
              f"mean {limits['mean']:.2f}  frac16 {limits['frac16']:.4f}  blob {limits['blob']}")

    (args.refs / THRESHOLDS_FILE).write_text(json.dumps(thresholds, indent=2, sort_keys=True) + "\n")
    meta = {
        "renderer": args.refs.name,
        "device": device_from_log(runs[0] / f"{scenes[-1]}.log"),
        "runs": len(runs),
        "commit": git_commit(),
        "date": datetime.date.today().isoformat(),
        "metric": {"downsample": DOWNSAMPLE, "pixel_threshold": PIXEL_THRESHOLD,
                   "noise_factor": NOISE_FACTOR, "floors": FLOORS},
    }
    (args.refs / META_FILE).write_text(json.dumps(meta, indent=2) + "\n")
    print(f"\nblessed {len(scenes)} scene(s) into {args.refs}")
    return 0


def heat_image(ref: Image.Image, shot: Image.Image) -> Image.Image:
    """reference | current | difference (x4, red where above the pixel threshold)."""
    w, h = ref.size
    r, g, b = ImageChops.difference(ref, shot).split()
    d = ImageChops.lighter(ImageChops.lighter(r, g), b)
    gray = d.point(lambda v: min(255, v * 4))
    hot = d.point(lambda v: 255 if v > PIXEL_THRESHOLD else 0)
    heat = Image.merge("RGB", (ImageChops.lighter(gray, hot), gray, gray))
    out = Image.new("RGB", (w * 3 + 16, h), (255, 0, 255))
    out.paste(ref, (0, 0))
    out.paste(shot, (w + 8, 0))
    out.paste(heat, (2 * w + 16, 0))
    return out


def check(args) -> int:
    thresholds_path = args.refs / THRESHOLDS_FILE
    if not thresholds_path.is_file():
        print(f"error: {thresholds_path} not found - run 'bless' first", file=sys.stderr)
        return 1
    thresholds = json.loads(thresholds_path.read_text())
    meta_path = args.refs / META_FILE
    meta = json.loads(meta_path.read_text()) if meta_path.is_file() else {}
    args.out.mkdir(parents=True, exist_ok=True)

    scenes = sorted(thresholds)
    if args.filter:
        scenes = [s for s in scenes if args.filter in s]

    device_warned = False
    failures = 0
    print(f"{'scene':26s} {'mean':>12s} {'frac16':>16s} {'blob':>10s}  result")
    for scene in scenes:
        limits = thresholds[scene]["limits"]
        shot_path = args.shots / f"{scene}.png"
        ref_path = args.refs / f"{scene}.png"
        if not shot_path.is_file() or not ref_path.is_file():
            print(f"{scene:26s} {'':>12s} {'':>16s} {'':>10s}  MISSING ({shot_path if not shot_path.is_file() else ref_path})")
            failures += 1
            continue
        device = device_from_log(args.shots / f"{scene}.log")
        if device and meta.get("device") and device != meta["device"] and not device_warned:
            print(f"warning: captured on '{device}', references were blessed on '{meta['device']}' - "
                  "expect differences; bless locally for this device", file=sys.stderr)
            device_warned = True
        ref, shot = load(ref_path), load(shot_path)
        m = metrics(ref, shot, thresholds[scene].get("downsample", DOWNSAMPLE))
        if "error" in m:
            print(f"{scene:26s} FAIL ({m['error']})")
            failures += 1
            continue
        over = [k for k in ("mean", "frac16", "blob") if m[k] > limits[k]]
        status = "IDENTICAL" if m["identical"] else ("FAIL " + ",".join(over) if over else "ok")
        print(f"{scene:26s} {m['mean']:5.2f}/{limits['mean']:<6.2f} {m['frac16']:7.4f}/{limits['frac16']:<8.4f} "
              f"{m['blob']:4d}/{limits['blob']:<5d}  {status}")
        if over or args.all_images:
            heat_image(ref, shot).save(args.out / f"{scene}.diff.png")
        if over:
            failures += 1

    print(f"\n{len(scenes) - failures}/{len(scenes)} scene(s) within limits"
          + (f"; diff images in {args.out}" if failures or args.all_images else ""))
    return 1 if failures else 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("bless", help="store new references and limits from two or more capture runs")
    b.add_argument("--refs", required=True, type=Path)
    b.add_argument("--runs", required=True, nargs="+")
    b.add_argument("--scenes", type=Path, default=Path(__file__).parent / "scenes.json",
                   help="scene manifest, for per-scene reference_downsample")
    c = sub.add_parser("check", help="compare a capture run against the references")
    c.add_argument("--refs", required=True, type=Path)
    c.add_argument("--shots", required=True, type=Path)
    c.add_argument("--out", required=True, type=Path)
    c.add_argument("--filter", default=None, help="only scenes whose id contains this")
    c.add_argument("--all-images", action="store_true", help="write diff images for passing scenes too")
    args = ap.parse_args()
    return bless(args) if args.cmd == "bless" else check(args)


if __name__ == "__main__":
    sys.exit(main())
