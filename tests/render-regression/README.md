# Render-regression harness

Headless screenshot capture for exercising the renderer across a range of
maps/features, and for later diffing one renderer implementation against
another (e.g. rd-vanilla vs. a future Metal renderer).

Runs entirely headless via SDL2's `offscreen` video driver + software GL
(Mesa llvmpipe) - no display or Xvfb required, for GL-based renderers
(`rd-vanilla`). **`rd-vulkan` is the exception**: SDL2's `offscreen` driver
does not support creating a Vulkan-capable window, so testing it headlessly
needs Xvfb + the `x11` SDL driver + Mesa's `lavapipe` software Vulkan driver
instead - see `code/rd-vulkan/README.md`'s "Testing headlessly" section for
the exact invocation.

## Recommended: CMake targets

Configuring, building, and manually copying the right `.so`s into the right
`fs_basepath` directory before running `capture.py` by hand is exactly the
kind of multi-step manual process that's easy to get subtly wrong once and
not notice - see `code/rd-vulkan/README.md`'s "A capture-harness bug that
invalidated a run of 'verified' claims" section for a real incident where a
hand-typed path to a renderer `.so` silently kept resolving to a stale
leftover build from an earlier point in the project, invalidating an entire
session's worth of "verified" screenshots before the mixup was caught. The
targets below exist to make that specific mistake structurally impossible:
every binary they stage is named via CMake's own "wherever this target's
build actually produced its output" mechanism, never a hand-typed path.

```sh
# Once, or whenever your game install moves:
cmake -B build -DRenderRegressionBasepath=/path/to/gamedata ...

# Any time after that:
ninja -C build render_regression_vulkan   # rd-vulkan only
ninja -C build render_regression_vanilla  # rdsp-vanilla only
ninja -C build render_regression_diff     # both, then diff.py between them
ninja -C build render_regression          # alias for render_regression_diff
```

`RenderRegressionBasepath` can also be overridden per-invocation, with no
reconfigure, via the `RENDER_REGRESSION_BASEPATH` environment variable
(checked first) - useful for CI or for switching between game installs
without touching the CMake cache. These targets always run - they're not
part of the default `ninja`/`make` build (no dependency from `all`) and
CMake has no way to know if game/screenshot content changed since the last
run, so treat them like a test suite you invoke on demand, not a build
artifact that's cached.

Output lands under `<build dir>/render-regression/`: `JediAcademy/` (the
staged binaries), `home-<renderer>/` (fresh every run - see
`run_capture.sh`'s own comment on why), `screenshots-<renderer>/`, and
`diff/` (from `render_regression_diff`). None of it is committed - the
whole `<build dir>` is gitignored already.

Only exercises the **SP** scenes in `scenes.json` (filtered via
`--filter sp_`) - these targets only stage the SP engine/gamecode/renderer
binaries (`BuildSPEngine`/`BuildSPGame`/`BuildSPRdVanilla`/
`BuildSPRdVulkan`). For MP scene coverage, build the MP targets
(`BuildMPEngine` etc.) and invoke `capture.py` directly as described below.

`render_regression_diff`'s underlying `diff.py` exits non-zero whenever it
finds so much as one `MINOR_DIFF`/`MAJOR_DIFF` scene, not just on a real
script error - so `ninja`/`make` will report that target (and the
`render_regression` alias) as failed any time the two renderers'
output differs meaningfully, which is still the expected, documented
baseline at this stage of `rd-vulkan`'s development (see
`code/rd-vulkan/README.md`). Read the actual per-scene summary this target
prints, and the `.diff.png` images it writes, rather than treating a bare
"FAILED" as a regression signal by itself.

## Reference screenshots for rd-vulkan (regression check)

`references/rd-vulkan/` holds committed screenshots of every SP scene as
rendered by a known-good rd-vulkan build, plus the limits each scene is
checked against (`thresholds.json`) and where they came from (`meta.json`:
device, commit, date). They are rd-vulkan's *own* output, not rd-vanilla's:
the point is to prove that a change meant to be invisible (performance
work, refactoring) really didn't change what's drawn. Comparing against
vanilla stays `render_regression_diff`'s job.

```sh
ninja -C build render_regression_vulkan_check   # capture + compare, fails on a regression
ninja -C build render_regression_vulkan_bless   # capture 3x + replace references/limits
```

`check` prints one line per scene - each metric next to its limit - and
writes `reference | current | heat map` images for every failing scene to
`<build dir>/render-regression/reference-diff/` (the heat map is the
difference x4, red where a pixel differs by more than 16). Pass
`--all-images` to `reference.py check` to get them for passing scenes too.

**Why not pixel-exact.** Until recently, two captures of the same build
differed noticeably: `fixedtime` was silently dropped at every map load
(see "`fixedtime` was reset at map load" below), so map scenes ran on the
real clock - 14-17 ms frames, a 200 ms jump while loading - and AI,
animation, effects and anything drawing random numbers came out
differently each run. capture.py now enables `helpusobi` before the map
loads, which keeps `fixedtime` in force: frame timing, the game's random
draws and, for example, an explosion effect are then identical between
runs. Other per-scene settings remove further variation: `sv_randomSeed 1`
fixes the game's `rand()` seed (otherwise taken from the clock,
`server/sv_game.cpp`), and `cg_thirdPersonCameraDamp`/
`cg_thirdPersonTargetDamp 1` turn off the third-person camera lag. Some
things still run on the wall clock in vanilla's design (2D shader time,
cinematics such as the menu's star field), so the comparison still allows
for noise. So each scene is compared on a 4x4 box-downsampled
image, per-pixel maximum channel difference, using three metrics:

| metric   | what it is                                            | catches |
|----------|-------------------------------------------------------|---------|
| `mean`   | mean difference over the frame                        | global shifts: brightness, fog, lighting |
| `frac16` | share of pixels differing by more than 16             | widespread smaller changes |
| `blob`   | largest 4-connected area of such pixels (downsampled pixels, 16 full-resolution pixels each) | something missing, moved or drawn wrong in one place - jitter is thin and scattered, regressions are contiguous |

`bless` sets each scene's limits from the largest noise between any two
of its three capture runs: 2.5x that noise, with floors of 0.5 (`mean`), 0.2%
(`frac16`) and 12 (`blob`). Scenes that capture identically get exactly
the floors. A scene with fine detail that is inherently time-varying can
ask for coarser comparison with `"reference_downsample"` in scenes.json:
`sp_menu` uses 8, because its cursor glow and star-field video run on the
wall clock. (`sp_t2_rancor_protect` used 16 for the phase of its rotating
caustics, before `fixedtime` was kept in force; it is exact now.) Since
that fix every map scene captures identically, so they all sit at the
floors.

**What it catches (measured).** With three regressions injected into
rd-vulkan at once (brush models not drawn, global fog density 2.354 ->
2.0, entity custom shaders drawing nothing), `check` failed 6 of 11
scenes:

| injected regression | caught by | missed by |
|---|---|---|
| brush models gone | `sp_t3_rift_*` (blob 2354/12), `sp_kor1_intro` (blob 52/12) | `sp_t2_rancor_spawn`: the fan's rotation phase is that scene's noise, so its limit is about the fan's size |
| fog slightly thinner | `sp_hoth2_cave` (mean 5.92/0.63) | `sp_hoth2_spawn`: falling snow loosens its limits |
| force-protect shell gone | `sp_t2_rancor_protect` (mean 5.12/2.97, blob 120/55) | |

The same build without the injections passes all 11 scenes. A small
failure in a single scene can still be a capture flake (a view that
hadn't fully settled once). Re-run `check` before investigating; a real
regression fails again, in the same place.

**Scenes for newer rd-vulkan features** (36 SP scenes now): a sky portal
(`sp_yavin1b_portal`), the force push refraction (`sp_t3_rift_push`),
stencil shadows (`sp_t2_rancor_shadows`), the character menu's 3D model
(`sp_charmenu`), save and load in one run (`sp_t3_rift_saveload`), three
`vid_restart`s (`sp_t3_rift_vidrestart`) and the scripted dismemberment
with gore marks off and on (`sp_t2_rancor_dismember`, `..._gore`). All
capture identically run to run (`sp_charmenu` within its UI's wall-clock
noise). With three regressions injected into rd-vulkan at once:
- **Stencil shadows not drawn:** `sp_t2_rancor_shadows` failed (blob 39/12).
- **No screen copy for the refraction:** `sp_t3_rift_push` failed (mean
  1.97/0.50, blob 515/12).
- **The sky portal scene skipped:** `sp_yavin1b_portal` failed (mean
  3.13/0.50, blob 604/12).

The other new scenes stayed identical.

Later: the cloak refraction (`sp_hoth2_cloak`, a cloaked shadowtrooper).
With the refraction fill switched off it failed, narrowly (frac16
0.0021/0.0020, blob 15/12): refracted snow looks much like snow.
The dynamic glow (`sp_t3_rift_saber_glow`, the saber scene with
`r_DynamicGlow 1`): the glow-off picture of the same view fails it (frac16
0.0087/0.0020, blob 261/12).
The training remote (`sp_t2_rancor_remote`, a non-Ghoul2 MD3 character):
the build before the fix, which drew it invisible, fails it (blob 30/12).
Fog volume surfaces (`sp_t2_rancor_fogtunnel`, inside t2_rancor's black
fog tunnel looking through a window): the build that skips them fails it
(mean 2.88/0.50, blob 273/12).
Two more maps (`sp_yavin2_ruins`, `sp_kor2_tomb`) and an animated, enlarged MD3
(`sp_t1_fatal_generator`: vertex animation, and light that grows with a model's
scale). These wait for the maps' opening cutscenes to be skipped, which makes
them the slowest scenes: 1.5 to 2 minutes each on lavapipe with three running.
Projected shadows (`sp_t2_rancor_projshadows`, `cg_shadows 3`): the same
view with `cg_shadows 1` fails it (frac16 0.0099/0.0020, blob 231/12).
`r_picmip` (`sp_t3_rift_picmip`, `r_picmip 2`): the same view at 0 fails
it (mean 1.72/0.50).

Entity effects (`renderfx` flags), all in first person on t2_rancor: the
force pull bubble (`sp_t2_rancor_pull`), a character burnt by the disruptor
(`sp_t2_rancor_disintegrate`) and the DEMP2's shell (`sp_t2_rancor_demp2`).

Walls lit by several light styles: vertex-lit after a light is switched on
(`sp_t3_bounty_lights`) and lightmapped (`sp_t1_fatal_lights`).

**Scenes don't inherit each other's settings.** The engine saves archived
cvars (`seta`) to `openjk*.cfg` in the homepath, which all scenes of a run
share. `capture.py` deletes it before each scene now. Before, a scene's
`extra_set` stayed in force for every later scene, for example
`cg_shadows 2` from the shadows scene. The first blessing of the new scenes
caught that: the later t3_rift and t2_rancor scenes were captured with
stencil shadows, and the "gore on" dismemberment with `cg_g2Marks 0` from
the scene before it. A single scene run with `--filter` didn't reproduce
its reference. The 14 older scenes didn't depend on it (they pass
unchanged).

**Re-blessing one scene.** `bless` keeps the references and limits of
scenes not in the runs it's given. To re-bless only `sp_menu`, capture it
three times (`run_capture.sh rd-vulkan <stage> <basepath> <home> <out> sp_menu`
into three output directories) and run `reference.py bless --refs
references/rd-vulkan --runs <out1> <out2> <out3>`.

**When to bless.** Only after a rendering change that is meant to be
visible, and has been reviewed as correct (for example against vanilla
with `render_regression_diff`). Commit the new PNGs together with the
change that caused them, so the history shows why references moved. Never
bless to make a performance change pass.

**Device dependence.** The committed references come from Mesa's lavapipe
(software Vulkan, deterministic, available headless and in CI); see
`meta.json`. A real GPU filters and rounds differently, so `check` warns
when the capturing device differs from the blessed one. On a GPU, bless
into a local copy of `references/` first and check against that.

**Scenes.** Besides the five original SP scenes, `scenes.json` has scenes
for features with a history of breaking: `sp_t2_rancor_spawn` (heavy BSP,
rotating inline model), `sp_t2_rancor_protect` (force-protect shell:
entity custom shader with vertex deforms), `sp_t3_rift_spawn` (world
deforms, inline models), `sp_t3_rift_forcesight` (forcesight surfaces,
polygonOffset), `sp_hoth2_cave` (EXP2 fog over MD3 props with
`rgbGen const`, item pickups), `sp_kor1_intro` (NPCs with attached
saber hilts) and `sp_t2_rancor_canyon` (skybox from `skyParms`, surface
sprites). A scene's optional `commands` list runs console commands
after its settle wait and before the screenshot.

## Checking on real hardware (`laptop_check.sh`)

Everything above runs on lavapipe (software Vulkan). `laptop_check.sh`
runs the checks on a real machine (Linux) and packs the results into one
archive to send back:

    tests/render-regression/laptop_check.sh [--nested[=WxH]] <bindir> <basepath> [outdir]

Without `--nested` the game windows open on the desktop and grab the
mouse, so the computer can't be used meanwhile (about 10-30 minutes).
`--nested` runs the whole check inside an invisible nested Wayland session
instead (`kwin_wayland --virtual`, else weston's headless backend): nothing
appears on the desktop, and the game still renders on the real GPU, it
only presents to the virtual screen. `WxH` is that screen's size, which the
fullscreen run uses; the default is the current desktop resolution
(`xrandr`), else 1920x1080. `system.txt` records the nested size.

`bindir` is the build's install directory (`openjk_sp.x86_64`,
`jagamex86_64.so`, `rd-vulkan_x86_64.so`, `rdsp-vanilla_x86_64.so`),
`basepath` the directory with `base/assets0-3.pk3`. It collects:
- system information (OS, GPU, Vulkan/GL drivers, display server),
- the SP reference scenes in both renderers, and rd-vulkan's compared
  against the committed references (needs Pillow; differences are expected
  on another GPU, they show where to look),
- ms per frame on t2_rancor, t3_rift and yavin1 in both renderers (two runs
  per map, 1250 frames apart at `fixedtime 16`),
- a fullscreen run at the desktop resolution with rd-vulkan,
- a summary of crashes, validation messages (the scene and fullscreen runs
  set `r_vkValidation 1`, which uses the Khronos layer when it's installed;
  the timing runs set 0) and rd-vulkan warnings.

The archive holds screenshots and logs, no game assets. Brightness on the
screen isn't covered: vanilla brightens through the display's gamma ramp,
which screenshots don't capture.

## Manual usage (what the targets above do under the hood)

Useful directly for a one-off invocation, a scene subset, or a renderer/
engine combination the CMake targets above don't cover (MP scenes, ASan
builds, ...).

### Requirements

- A build of the engine (`openjk_sp.x86_64`/`openjk.x86_64` plus their
  renderer and game `.so`s, e.g. via `make install`).
- Your own legally-owned copy of the game assets (`base/assets0-3.pk3`).
  Neither this script nor `scenes.json` contain any game content - only
  map identifiers (plain strings like `"academy1"`).

**Do not commit game assets, screenshots, or capture logs to this
repository.** Point `--basepath`/`--homepath`/`--out` somewhere outside
the working tree.

### Usage

```sh
python3 capture.py \
    --bindir  /path/to/install/JediAcademy \
    --basepath /path/to/gamedata \
    --homepath /path/to/gamedata/home \
    --out /path/to/gamedata/screenshots \
    --renderer rd-vulkan

# Just a subset:
python3 capture.py --bindir ... --basepath ... --homepath ... --out ... --renderer rd-vulkan --filter sp_academy1
```

**Always pass `--renderer`.** `cl_renderer` is `CVAR_ARCHIVE` - once set, it
persists in `--homepath`'s own saved config across every future run against
that homepath, and a *fresh* `--homepath` (nothing saved yet) silently falls
back to the engine's compiled-in default (`rdsp-vanilla` for the `sp`
binary) - in both cases with no error, regardless of which renderer
`--bindir` was actually built for. This is exactly the bug that produced a
run of false-positive "no crash, verified" results during `rd-vulkan`
development: several checkpoints' capture runs used freshly-created
homepaths without `--renderer`, so every one of them silently exercised
`rdsp-vanilla` instead of the renderer actually being tested - not a rare
edge case, the default behavior with no `--renderer` flag. `--renderer` was
added specifically to make this impossible to get wrong by omission; there
is no scenario where skipping it is actually safer than passing it.

To run under ASan/UBSan, point `--bindir` at a build compiled with
`-fsanitize=address,undefined` and set `ASAN_OPTIONS`/`UBSAN_OPTIONS` in
the environment before invoking - the script inherits the parent
environment. The script scans each scene's log for sanitizer report
markers and flags it as `SANITIZER` in the summary even if the process
otherwise exited cleanly.

### Known gotcha

`make install` places the game/renderer `.so`s in `<prefix>/OpenJK/`
alongside the executables, but the engine's mod search path looks for
them under `fs_basepath/OpenJK/` or `fs_basepath/base/` - not next to the
executable. Copy them into your `fs_basepath`'s `base/` (or `OpenJK/`)
directory alongside the `.pk3`s, e.g.:

```sh
cp install/JediAcademy/OpenJK/jagamex86_64.so   gamedata/base/
cp install/JediAcademy/rdsp-vanilla_x86_64.so   gamedata/base/
cp install/JediAcademy/OpenJK/jampgamex86_64.so gamedata/base/
cp install/JediAcademy/OpenJK/cgamex86_64.so    gamedata/base/
cp install/JediAcademy/OpenJK/uix86_64.so       gamedata/base/
cp install/JediAcademy/rd-vanilla_x86_64.so     gamedata/base/
```

## Scene manifest (`scenes.json`)

Each entry: `id` (used for filenames), `binary` (`sp` or `mp`, selects
which executable/renderer), `map` (BSP name, or `null` for a menu-only
scene), a settle time before the screenshot (`wait_ms` for any scene with
a `map` - see below for why `wait_frames` isn't enough for those - or
`wait_frames` for a menu-only scene, where there's no map-load/ICARUS
timing to get wrong), optional `extra_set` (cvar overrides), optional
`commands` (console commands after the settle time, each a separate
`+command` on the command line), optional `script` (console lines written
to `rr_<id>.cfg` in the homepath and `exec`'d after `commands` - for
anything longer than a few lines, since the engine keeps only 32
`+command` entries and the fixed settings already use about 20), and
`notes` describing what it's meant to exercise. The starter set covers: UI/2D-only,
indoor+outdoor static geometry with a skeletal NPC, snow/outdoor terrain,
foliage/vegetation, dark atmospheric lighting/fog, and both the SP and MP
renderer code copies (`code/rd-vanilla` vs `codemp/rd-vanilla` are
separate, independently-maintained copies of the same renderer).

**`fixedtime` was reset at map load.** `fixedtime` is a cheat cvar. When
the client joins a server that doesn't report `helpUsObi` (SP's cheat
switch), `CL_SystemInfoChanged` (`client/cl_parse.cpp`) and `CL_InitCGame`
(`client/cl_cgame.cpp`) call `Cvar_SetCheatState`, which resets every
cheat cvar to its default. `+devmap` doesn't set `helpUsObi`, so the
startup `+set fixedtime 16` lasted only until the map loaded. Found by
logging simulated time per frame: frames of 14, 15 and 17 ms after load
instead of 16, differently in every run. capture.py now passes
`+set helpusobi 1` before the map for every map scene; with it, the
per-frame trace of two runs is identical, and so is the sequence of random
draws the game and effect system make (`Q_flrand`/`Q_irand`, which
nothing seeds - they start from the same constant every run). The scenes'
own `helpusobi 1` commands (needed for `setviewpos` etc.) predate this and
are now redundant but harmless.

**Every map-based scene sets `fixedtime` (currently `16`, i.e. a fixed
16ms/frame simulated timestep) via `extra_set`** - this is what makes
`wait_frames` mean something comparable across two different renderer
builds/binaries at all. Without it, `wait_frames` counts *rendered client
frames*, not elapsed simulated game time: a slower renderer (any software
rasterizer, or one still early in development) takes longer per frame in
real wall-clock time, so by the time it's rendered its Nth frame, real-
time-paced content (NPC animations, scripted camera cuts, ICARUS cutscene
timing) has advanced far less than it has for a faster renderer at that
same `wait_frames` value - the two screenshots end up capturing genuinely
different moments of the scene, not the same moment rendered two ways.
`fixedtime` forces every frame, regardless of how long it actually took
to render, to advance the simulated clock by exactly that many
milliseconds - making `wait_frames × fixedtime` a precise, renderer-
speed-independent target instead. This was found and verified empirically,
not assumed: see `code/rd-vulkan/README.md`'s "Testing headlessly" and
"Live animation" sections for the investigation (a case where two
renderers landed on unrelated moments of the same hoth2 cutscene at an
identical `wait_frames` without this, and matched closely with it) that
led to adding it here. If you add a scene with a `map`, set it too, unless
the scene is deliberately testing something time-*independent* (a static
frame-0-equivalent snapshot) where simulated time genuinely doesn't matter.

**The cvar's real name is `fixedtime`, not `com_fixedtime`** (its C++
variable is `com_fixedtime` in `qcommon/common.cpp`, but the string
actually passed to `Cvar_Get` - what `+set`/`extra_set` must use - is
`"fixedtime"`). `scenes.json` used the wrong key (`com_fixedtime`) from
the point this section was first added until it was caught during a later
animation-comparison investigation - `+set com_fixedtime 16` silently
creates a brand new, unrelated, never-read cvar (`+set` auto-vivifies
unknown cvars) rather than erroring, so every capture taken with the wrong
key ran at genuinely uncontrolled `wait_frames`-counts-real-frames timing
the whole time, with nothing in the tool's output to suggest otherwise.
See `code/rd-vulkan/README.md`'s "A capture-harness bug that invalidated a
run of 'verified' claims" section (the *second* one - the earlier
harness-bug section covers a different, `cl_renderer`-related mistake) for
the full account and what it changed once actually fixed. If you're
scripting captures directly rather than through `scenes.json`, double-check
you're typing `+set fixedtime <ms>`, not `+set com_fixedtime <ms>`.

**Even with the cvar name fixed, `wait_frames` still isn't enough for a
scene with a `map` - use `wait_ms` (see the "waittime" console command,
`qcommon/cmd.cpp`) instead.** This is a *third*, deeper timing bug, found
by tracing a specific character's pose directly (not just diffing pixels)
after a user reported it still looked wrong even with `fixedtime` correctly
named: `wait <N>` counts real `Cbuf_Execute` calls (one per engine frame),
regardless of how much simulated time each one represents. `fixedtime`
makes *that part* deterministic - but `devmap`'s own map load, before
`wait <N>` even starts counting, can itself consume a real-time-dependent,
renderer-speed-dependent number of those calls (loading-screen ticks,
precache retries, whatever the underlying cause on a given build). Two
renderer builds that take a different number of frames to get through
*that* land at genuinely different absolute simulated times by the time
`wait <N>` finishes, even though `fixedtime` is correctly set and named -
confirmed empirically at ~3.4 seconds apart between two builds at an
identical `wait_frames: 300`, by comparing each renderer's own internal
animation-frame accounting (not screenshots) for the literal same NPC.
`waittime <ms>` (the console command backing `scenes.json`'s `wait_ms`
field) fixes this by targeting an *absolute* point on the engine's own
`com_fixedSimTime` clock - which only ever advances via each frame's real,
`fixedtime`-forced `msec` (`qcommon/common.cpp`'s `Com_Frame`) - rather
than a fixed frame count from wherever the script happened to already be.
Whatever `com_fixedSimTime` already is when `waittime` runs (whether the
map loaded in 100 frames or 400), the result always lands at exactly
`com_fixedSimTime + ms`, so two renderer builds converge to the same
absolute simulated time regardless of how differently their loading
performed. Verified: re-running the same two builds with `waittime 8000`
instead of an equivalent `wait_frames`, both landed within 6ms of each
other (down from the ~3.4 second gap) at the same command. `wait_frames`
is still fine, and preferred, for a scene with no `map` (nothing to load,
so nothing for this to apply to).

### Comparing two renderers (`diff.py`)

Run `capture.py` twice - once per renderer, into separate `--out`
directories, each with the matching `--renderer` - then compare:

```sh
pip install pillow   # only needed for diff.py, not capture.py itself

python3 capture.py --bindir ... --renderer rdsp-vanilla --out screenshots-vanilla ...
python3 capture.py --bindir ... --renderer rd-vulkan    --out screenshots-vulkan  ...

python3 diff.py --a screenshots-vanilla --b screenshots-vulkan --out diffs
```

For each scene present in both directories, this prints a per-pixel mean
difference and a "% of pixels visibly changed" figure, classifies it as
`MATCH` / `MINOR_DIFF` / `MAJOR_DIFF`, and writes an amplified difference
image (`<scene>.diff.png`) so mismatches are visible at a glance rather than
having to eyeball two screenshots side by side. Exits non-zero if anything
isn't a `MATCH`, so it's usable as a regression gate once a renderer is far
enough along that `MATCH` is actually the expected outcome for most scenes -
right now, with `rd-vulkan`'s `.shader`-script gap (see
`code/rd-vulkan/README.md`), expect `MAJOR_DIFF` on most non-trivial scenes
and treat the diff image as a diagnostic, not a pass/fail signal.

**A `MAJOR_DIFF` is only informative if both screenshots are actually of
the same moment** - see the `fixedtime` and `wait_ms`/`waittime` notes
above. Scene captures taken before `fixedtime` was added *and correctly
named*, or before map-based scenes switched from `wait_frames` to
`wait_ms`, in `scenes.json` can't be trusted to isolate genuine rendering
differences from these timing confounds; a
`MAJOR_DIFF` on an old capture pair may partly or entirely be "two
different points in the same cutscene," not a rendering bug. Re-capture
with the current `scenes.json` before drawing conclusions from a diff on
any scene with a `map`.

This is a simple mean-pixel-difference metric, not perceptual/SSIM - good
enough to catch "obviously broken" (wrong colors, missing geometry, a blank
screen) and to see at a glance where two renders diverge, not a claim of
pixel-perfect parity.

### Save games (`load` scenes and `savediff.py`)

A scene can load a save game instead of a map: put the `.sav` in
`<homepath>/base/saves/` and use `"commands": ["load <name>", "waittime
3000"]` with `fixedtime` in `extra_set`. `capture.py` sets `helpusobi` for
such scenes too, as for map scenes, so `fixedtime` survives the load; wait
with `waittime`, not `wait`. Without both, the game runs on the real clock
after the load, and a slower renderer takes its screenshot later in game
time (in one case after the game had already removed a corpse that the
faster renderer still showed).

Long command sequences belong in a `.cfg` that the scene `exec`s: the engine
keeps only the first 32 `+command` entries of a command line
(`MAX_CONSOLE_LINES`, `code/qcommon/common.cpp`) and drops the rest
silently, the screenshot included.

`savediff.py a.sav b.sav` compares two saves chunk by chunk: whether the
chunk ids and sizes match, and the first differing 32-bit words of each
chunk whose content differs. Use it to check that two renderers write the
same format for the same moment of a scripted scene.
