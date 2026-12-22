#!/usr/bin/env python3
"""
Render-regression capture harness.

Launches the engine once per scene in scenes.json, headlessly (SDL2's
"offscreen" video driver, no display required), and captures a screenshot.
Works against any renderer build (rd-vanilla today, a future replacement
renderer later) as long as it implements the same refexport_t interface -
point --bindir at a different build to compare.

Requires the user's own legally-owned game assets (fs_basepath pointing at
a directory containing base/assets0-3.pk3, e.g. extracted from the GOG
installer). This script and scenes.json contain no game content.

Usage:
    python3 capture.py --bindir /path/to/install/JediAcademy \\
        --basepath /path/to/gamedata --homepath /path/to/gamedata/home \\
        --out /path/to/output/dir --renderer rd-vulkan

Pass --renderer (e.g. "rd-vulkan", "rdsp-vanilla", "rd-vanilla") to force
which renderer .so this run actually exercises. Strongly recommended: it's
easy to silently test the wrong renderer otherwise, see --renderer's own
--help text for exactly why.

Exit code is nonzero if any scene failed to launch/screenshot, or if a
sanitizer (ASan/UBSan) report was found in a scene's log.
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

SANITIZER_PATTERNS = [
    re.compile(r"ERROR: AddressSanitizer"),
    re.compile(r"ERROR: LeakSanitizer"),
    re.compile(r"runtime error:"),
    re.compile(r"SUMMARY: \w+Sanitizer"),
]

BINARIES = {
    "sp": {"exe": "openjk_sp.x86_64"},
    "mp": {"exe": "openjk.x86_64"},
}


def find_screenshot(homepath: Path, scene_id: str) -> Path | None:
    # fs_game can land screenshots under home/base or home/OpenJK depending
    # on the compiled-in default mod dir; check both.
    for moddir in ("base", "OpenJK"):
        candidate = homepath / moddir / "screenshots" / f"{scene_id}.png"
        if candidate.is_file():
            return candidate
    return None


def script_name(scene: dict) -> str:
    return f"rr_{scene['id']}.cfg"


def build_args(scene: dict, basepath: Path, homepath: Path, renderer: str | None) -> list[str]:
    args = [
        "+set", "fs_basepath", str(basepath),
        "+set", "fs_homepath", str(homepath),
        "+set", "r_fullscreen", "0",
        "+set", "r_mode", "-1",
        "+set", "r_customwidth", "800",
        "+set", "r_customheight", "600",
        "+set", "nosound", "1",
        "+set", "s_initsound", "0",
        "+set", "com_journal", "0",
        "+set", "in_nograb", "1",
        # Capped, not unlimited: the screen dissolve after a level load or a
        # vid_restart runs 0.75 s of real time (as vanilla's, which every
        # renderer copies), and a fast renderer took the ~100 frames before a
        # scene's screenshot in less than that - the shot caught the wipe
        # half way, part of the screen still the frame from before. Under
        # fixedtime the cap changes no simulation, only real time per frame.
        "+set", "com_maxfps", "60",
        # rd-vulkan's Khronos validation layer, if installed (off by
        # default, it costs half the frame rate); other renderers ignore it.
        "+set", "r_vkValidation", "1",
        # rd-vulkan keeps a copy of the last frame only when asked to;
        # without it, the screenshot would be written with a next frame,
        # which "quit" right after it never lets happen.
        "+set", "r_keepLastFrame", "1",
        "+set", "cg_draw2D", "0" if scene.get("map") else "1",
        # Same game rand() seed every run (server/sv_game.cpp) - AI, idle
        # animations and weather would otherwise differ between captures.
        "+set", "sv_randomSeed", "1",
        # No third-person camera lag (cgame/cg_view.cpp): the damped camera
        # settles differently with a few ms of client-time jitter and moves
        # the whole view between captures.
        "+set", "cg_thirdPersonCameraDamp", "1",
        "+set", "cg_thirdPersonTargetDamp", "1",
    ]
    if renderer:
        # cl_renderer is CVAR_ARCHIVE: once set, it persists in the
        # homepath's own config and silently survives across runs. Setting
        # it explicitly here - rather than relying on whatever a homepath
        # happens to have saved, or the engine's compiled-in default - is
        # what actually guarantees which renderer this run exercises. A
        # *fresh* homepath has nothing saved yet and falls back to that
        # compiled-in default (rdsp-vanilla for the sp binary) regardless
        # of which renderer --bindir was actually built for - silently
        # testing the wrong one with no error. See "Known gotcha" below.
        args += ["+set", "cl_renderer", renderer]
    loads_save = any(c.split()[:1] == ["load"] for c in scene.get("commands", []) + scene.get("script", []))
    if scene.get("map") or loads_save:
        # fixedtime is a cheat cvar. When the client joins a server that
        # doesn't report helpUsObi (SP's cheat switch), CL_SystemInfoChanged
        # and CL_InitCGame call Cvar_SetCheatState, which resets every cheat
        # cvar to its default - so without this, "+set fixedtime 16" was
        # silently dropped at map load and every map scene ran on the real
        # clock (frames of 14-17 ms instead of 16, a 200 ms jump at load),
        # making AI, effects and everything random-driven differ between
        # runs. Enabling it before the map loads keeps fixedtime in force.
        # The same applies to a scene that loads a save game ("load <name>"
        # without a "map"): without it, a slower renderer reached the
        # screenshot later in game time, after the game had removed a
        # corpse that a faster one still showed.
        args += ["+set", "helpusobi", "1"]
    for k, v in scene.get("extra_set", {}).items():
        args += ["+set", k, str(v)]
    if scene.get("map"):
        args += ["+devmap", scene["map"]]
    if "wait_ms" in scene:
        # Simulated-time wait (see "waituntiltime"/"waittime", qcommon/
        # cmd.cpp) rather than a raw frame count - required for any scene
        # with a "map" that's meant to be compared against another
        # renderer build. "+wait N" counts real Cbuf_Execute calls
        # regardless of how much simulated time (per fixedtime) each one
        # represents, and devmap's own loading can itself consume a
        # real-time-dependent, renderer-speed-dependent number of those
        # calls before "+wait" even starts counting - so two differently-
        # performing renderer builds given the identical scripted
        # wait_frames value can land at genuinely different absolute
        # simulated times, not a fair comparison (confirmed empirically:
        # ~3.4s apart between two renderer builds at an identical
        # wait_frames=300, see rd-vulkan/README.md). "waittime <ms>"
        # targets an absolute point on the engine's own fixedtime-forced
        # clock instead, which self-corrects for whatever came before it
        # regardless of cause. Requires "fixedtime" to already be set in
        # extra_set for the result to mean anything reproducible.
        args += ["+waittime", str(scene["wait_ms"])]
    else:
        args += ["+wait", str(scene.get("wait_frames", 120))]
    # Optional console commands after the settle wait, in order, e.g.
    # "setviewpos x y z yaw", "force_protect", "waittime 800".
    for command in scene.get("commands", []):
        tokens = command.split()
        args += ["+" + tokens[0], *tokens[1:]]
    # Optional console script, run after "commands": written to a .cfg in
    # the homepath by run_scene and exec'd. For anything longer than a few
    # lines - the engine keeps only the first 31 "+command" entries of its
    # command line (see MAX_PLUS_COMMANDS; fit_command_line moves a
    # scene's commands here when they don't fit); the settings above
    # already use about 20.
    if scene.get("script"):
        args += ["+exec", script_name(scene)]
    args += ["+screenshot_png", scene["id"]]
    args += ["+quit"]
    return args


# The engine splits its command line at each "+" into at most 32 console
# lines (MAX_CONSOLE_LINES, qcommon/common.cpp), the first being whatever
# precedes the first "+", and silently drops the rest - the screenshot and
# the quit included, so the game then runs until the timeout.
MAX_PLUS_COMMANDS = 31


def fit_command_line(scene: dict, basepath: Path, homepath: Path, renderer: str | None) -> tuple[dict, list[str]]:
    """The scene and its arguments, with the scene's "commands" moved to the
    front of its exec'd script when the command line would be too long. The
    script runs at the same point, so the commands run in the same order."""
    args = build_args(scene, basepath, homepath, renderer)
    if sum(a.startswith("+") for a in args) > MAX_PLUS_COMMANDS and scene.get("commands"):
        scene = dict(scene, script=scene["commands"] + scene.get("script", []), commands=[])
        args = build_args(scene, basepath, homepath, renderer)
    count = sum(a.startswith("+") for a in args)
    if count > MAX_PLUS_COMMANDS:
        raise SystemExit(f"{scene['id']}: {count} +commands, the engine keeps {MAX_PLUS_COMMANDS}; "
                         "move extra_set or commands into the scene's script")
    return scene, args


def run_scene(scene: dict, bindir: Path, basepath: Path, homepath: Path,
              out_dir: Path, timeout: int, env: dict, renderer: str | None) -> dict:
    exe = bindir / BINARIES[scene["binary"]]["exe"]
    scene, args = fit_command_line(scene, basepath, homepath, renderer)
    log_path = out_dir / f"{scene['id']}.log"

    result = {"id": scene["id"], "ok": False, "sanitizer_hits": [], "log": str(log_path)}

    old_shot = find_screenshot(homepath, scene["id"])
    if old_shot:
        old_shot.unlink()
    # Each scene starts from the defaults: the engine saves archived cvars
    # (seta) to openjk*.cfg in the homepath, and all scenes of a run share
    # it, so a scene's extra_set (cg_shadows 2, cg_thirdperson 1, ...) used
    # to stay in force for every later scene - results depended on which
    # scenes ran before, and a --filter run of one scene differed from the
    # full run.
    for saved in homepath.glob("*/openjk*.cfg"):
        saved.unlink()
    if scene.get("script"):
        (homepath / "base").mkdir(parents=True, exist_ok=True)
        (homepath / "base" / script_name(scene)).write_text("\n".join(scene["script"]) + "\n")

    try:
        proc = subprocess.run(
            [str(exe), *args],
            cwd=str(bindir),
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=timeout,
        )
        output = proc.stdout.decode("utf-8", errors="replace")
    except subprocess.TimeoutExpired as e:
        output = (e.stdout or b"").decode("utf-8", errors="replace")
        output += "\n[capture.py] TIMED OUT\n"

    log_path.write_text(output)

    for pattern in SANITIZER_PATTERNS:
        if pattern.search(output):
            result["sanitizer_hits"].append(pattern.pattern)

    shot = find_screenshot(homepath, scene["id"])
    if shot:
        dest = out_dir / f"{scene['id']}.png"
        shutil.copy(shot, dest)
        result["screenshot"] = str(dest)
        result["ok"] = True
    else:
        result["ok"] = False

    return result


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bindir", required=True, type=Path, help="Directory containing the engine executables and renderer/game .so files")
    ap.add_argument("--basepath", required=True, type=Path, help="fs_basepath (directory containing base/assets*.pk3)")
    ap.add_argument("--homepath", required=True, type=Path, help="fs_homepath (writable dir for configs/screenshots)")
    ap.add_argument("--out", required=True, type=Path, help="Output directory for screenshots + logs")
    ap.add_argument("--scenes", default=Path(__file__).parent / "scenes.json", type=Path)
    ap.add_argument("--filter", default=None, help="Only run scene ids containing this substring")
    ap.add_argument("--timeout", default=60, type=int)
    ap.add_argument("--renderer", default=None,
                     help="Renderer .so basename to force via 'cl_renderer' (e.g. 'rd-vulkan', "
                          "'rdsp-vanilla', 'rd-vanilla'). Strongly recommended: cl_renderer is "
                          "CVAR_ARCHIVE, so a --homepath that already has one saved from a "
                          "previous run keeps using it silently, and a *fresh* --homepath falls "
                          "back to the engine's compiled-in default (rdsp-vanilla for the sp "
                          "binary) - in both cases with no error, regardless of which renderer "
                          "--bindir was actually built for. Omitting this only makes sense if "
                          "you've verified --homepath's saved cl_renderer independently.")
    args = ap.parse_args()

    manifest = json.loads(args.scenes.read_text())
    scenes = manifest["scenes"]
    if args.filter:
        scenes = [s for s in scenes if args.filter in s["id"]]

    args.out.mkdir(parents=True, exist_ok=True)
    args.homepath.mkdir(parents=True, exist_ok=True)

    env = dict(os.environ)

    results = []
    for scene in scenes:
        print(f"[{scene['id']}] running ({scene.get('map') or 'menu'})...", flush=True)
        t0 = time.time()
        r = run_scene(scene, args.bindir, args.basepath, args.homepath, args.out, args.timeout, env, args.renderer)
        dt = time.time() - t0
        status = "OK" if r["ok"] and not r["sanitizer_hits"] else ("SANITIZER" if r["sanitizer_hits"] else "FAIL")
        print(f"[{scene['id']}] {status} ({dt:.1f}s)")
        if r["sanitizer_hits"]:
            print(f"    sanitizer patterns matched: {r['sanitizer_hits']} -> see {r['log']}")
        results.append(r)

    print("\n=== Summary ===")
    failed = 0
    for r in results:
        status = "OK" if r["ok"] and not r["sanitizer_hits"] else ("SANITIZER" if r["sanitizer_hits"] else "FAIL")
        if status != "OK":
            failed += 1
        print(f"  {r['id']:24s} {status}")

    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
