#!/usr/bin/env bash
# Checks rd-vulkan on real hardware and packs everything for review into one
# archive. Linux. Runs the game several times (windowed 800x600 plus one
# fullscreen run); expect 10-30 minutes. Don't use the computer meanwhile -
# windows open and close on their own - unless you pass --nested.
#
# Usage:
#   tests/render-regression/laptop_check.sh [--nested[=WxH]] <bindir> <basepath> [outdir]
#
#   --nested  run every game window in an invisible nested Wayland session
#             (kwin_wayland --virtual, else weston's headless backend), so
#             no window opens on your desktop or grabs the mouse and the
#             computer stays usable. The game still renders on your GPU.
#             WxH is the nested screen size, used by the fullscreen run
#             (default: your current resolution, else 1920x1080).
#
#   bindir    the directory with openjk_sp.x86_64, jagamex86_64.so,
#             rd-vulkan_x86_64.so and rdsp-vanilla_x86_64.so (your build's
#             install dir, e.g. build/JediAcademy)
#   basepath  the directory that contains base/assets0.pk3 ... assets3.pk3
#   outdir    where to write results (default: ./laptop-check-<date>)
#
# What it collects (no game assets; screenshots and logs only):
#   system.txt     OS, GPU, Vulkan/GL drivers, display server, resolution
#   shots/         the reference scenes in both renderers (+ logs)
#   check.txt      rd-vulkan's screenshots against the committed references
#   perf.txt       ms per frame on three maps, both renderers
#   fullscreen/    a fullscreen run at the desktop resolution with rd-vulkan
#   summary.txt    warnings, validation messages, crashes found in the logs
# and packs it as <outdir>.tar.gz. Send that file back.
#
# Not covered, please look yourself: brightness on screen. Vanilla brightens
# through the display's gamma ramp, which screenshots don't capture.
set -u

here="$(cd "$(dirname "$0")" && pwd)"
nested=""
case "${1:-}" in
	--nested) nested=auto; shift ;;
	--nested=*) nested="${1#--nested=}"; shift ;;
esac
if [ $# -lt 2 ]; then
	sed -n '2,33p' "$0"
	exit 1
fi

# --nested: run this script again inside an invisible compositor.
if [ -n "$nested" ] && [ -z "${LAPTOP_CHECK_NESTED_INNER:-}" ]; then
	size="$nested"
	if [ "$size" = auto ]; then
		size=$(xrandr --current 2>/dev/null | grep -o -m1 "current [0-9]* x [0-9]*" | awk '{print $2"x"$4}')
		[ -n "$size" ] || size=1920x1080
	fi
	w="${size%x*}"; h="${size#*x}"
	socket="laptop-check-$$"
	# Absolute paths: the compositor may start the inner run elsewhere.
	args=("$(cd "$1" && pwd)" "$(cd "$2" && pwd)" "${3:-$PWD/laptop-check-$(date +%Y%m%d-%H%M)}")
	case "${args[2]}" in /*) ;; *) args[2]="$PWD/${args[2]}" ;; esac
	inner=(env LAPTOP_CHECK_NESTED_INNER="$size" SDL_VIDEODRIVER=wayland WAYLAND_DISPLAY="$socket" DISPLAY= \
		"$here/$(basename "$0")" "${args[@]}")
	echo "running nested at ${w}x${h} (no windows on your desktop)"
	if command -v kwin_wayland >/dev/null; then
		# kwin starts one program: a wrapper that runs the inner script.
		wrapper=$(mktemp "${TMPDIR:-/tmp}/laptop-check-XXXXXX.sh")
		{ echo "#!/usr/bin/env bash"; printf '%q ' "${inner[@]}"; echo; } > "$wrapper"
		chmod +x "$wrapper"
		WAYLAND_DISPLAY= kwin_wayland --virtual --width "$w" --height "$h" --no-lockscreen --no-global-shortcuts \
			--socket "$socket" --exit-with-session "$wrapper" 2>/dev/null
		rc=$?
		rm -f "$wrapper"
		exit $rc
	elif command -v weston >/dev/null; then
		weston --backend=headless --width="$w" --height="$h" --socket="$socket" --idle-time=0 >/dev/null 2>&1 &
		wpid=$!
		for _ in $(seq 50); do [ -S "${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/$socket" ] && break; sleep 0.1; done
		"${inner[@]}"; rc=$?
		kill "$wpid" 2>/dev/null
		exit $rc
	fi
	echo "--nested needs kwin_wayland or weston"
	exit 1
fi
bindir="$(cd "$1" && pwd)" || exit 1
basepath="$(cd "$2" && pwd)" || exit 1
out="${3:-$PWD/laptop-check-$(date +%Y%m%d-%H%M)}"
mkdir -p "$out" || exit 1
out="$(cd "$out" && pwd)"
exe="$bindir/openjk_sp.x86_64"

for f in openjk_sp.x86_64 jagamex86_64.so rd-vulkan_x86_64.so rdsp-vanilla_x86_64.so; do
	if [ ! -e "$bindir/$f" ]; then
		echo "missing $bindir/$f"
		exit 1
	fi
done
if [ ! -e "$basepath/base/assets0.pk3" ]; then
	echo "missing $basepath/base/assets0.pk3"
	exit 1
fi
command -v python3 >/dev/null || { echo "python3 is needed"; exit 1; }

log() { echo "[$(date +%H:%M:%S)] $*" | tee -a "$out/progress.txt"; }

# A fresh homepath with the game module, per run.
fresh_home() {
	rm -rf "$1"
	mkdir -p "$1/base"
	cp "$bindir/jagamex86_64.so" "$1/base/"
}

# ---- 1. System -------------------------------------------------------------
log "system info"
{
	echo "== date"; date
	echo "== uname"; uname -a
	echo "== os-release"; cat /etc/os-release 2>/dev/null
	echo "== cpu"; grep -m1 "model name" /proc/cpuinfo; nproc
	echo "== memory"; free -h 2>/dev/null
	echo "== session"; echo "XDG_SESSION_TYPE=${XDG_SESSION_TYPE:-} WAYLAND_DISPLAY=${WAYLAND_DISPLAY:-} DISPLAY=${DISPLAY:-} SDL_VIDEODRIVER=${SDL_VIDEODRIVER:-}"
	echo "nested: ${LAPTOP_CHECK_NESTED_INNER:-no}"
	echo "== gpu (lspci)"; lspci 2>/dev/null | grep -Ei "vga|3d|display"
	echo "== vulkaninfo --summary"
	if command -v vulkaninfo >/dev/null; then vulkaninfo --summary 2>&1 | head -60; else echo "(not installed: package vulkan-tools)"; fi
	echo "== glxinfo -B"
	if command -v glxinfo >/dev/null; then glxinfo -B 2>&1 | head -30; else echo "(not installed: package mesa-utils)"; fi
	echo "== xrandr"
	if command -v xrandr >/dev/null; then xrandr --current 2>&1 | head -20; fi
	echo "== validation layer"; ls /usr/share/vulkan/explicit_layer.d/ 2>/dev/null
	echo "== git"; git -C "$here" log --oneline -1 2>/dev/null; git -C "$here" status --short 2>/dev/null | head
	echo "== binaries"; ls -la "$bindir"/openjk_sp.x86_64 "$bindir"/*.so
} > "$out/system.txt" 2>&1

# ---- 2. Reference scenes, both renderers ----------------------------------
sp_scenes="$out/scenes_sp.json"
python3 - "$here/scenes.json" "$sp_scenes" <<'EOF'
import json, sys
d = json.load(open(sys.argv[1]))
d["scenes"] = [s for s in d["scenes"] if s.get("binary") == "sp"]
json.dump(d, open(sys.argv[2], "w"), indent=1)
EOF
mkdir -p "$out/shots"
for r in rd-vulkan rdsp-vanilla; do
	log "reference scenes with $r (about 25 runs)"
	fresh_home "$out/home_$r"
	python3 "$here/capture.py" --bindir "$bindir" --basepath "$basepath" --homepath "$out/home_$r" \
		--out "$out/shots/$r" --renderer "$r" --timeout 300 --scenes "$sp_scenes" > "$out/shots/capture_$r.txt" 2>&1
	tail -3 "$out/shots/capture_$r.txt" | tee -a "$out/progress.txt"
done

if python3 -c "from PIL import Image" 2>/dev/null; then
	log "comparing rd-vulkan with the committed references"
	python3 "$here/reference.py" check --refs "$here/references/rd-vulkan" --shots "$out/shots/rd-vulkan" \
		--out "$out/check_diffs" > "$out/check.txt" 2>&1
	tail -1 "$out/check.txt" | tee -a "$out/progress.txt"
else
	echo "Pillow not installed (pip install pillow): no reference comparison" > "$out/check.txt"
fi

# ---- 3. Performance --------------------------------------------------------
# Two runs per map and renderer, the same apart from 20 s more game time in
# the second; at fixedtime 16 that's 1250 frames, so the difference in wall
# time is the time those frames took. Windowed 800x600, as the scenes.
run_game() { # renderer homepath logfile args...
	local r=$1 h=$2 lf=$3; shift 3
	(cd "$bindir" && "$exe" +set fs_basepath "$basepath" +set fs_homepath "$h" +set cl_renderer "$r" \
		+set r_fullscreen 0 +set r_mode -1 +set r_customwidth 800 +set r_customheight 600 \
		+set nosound 1 +set s_initsound 0 +set com_journal 0 +set in_nograb 1 +set com_maxfps 0 \
		+set r_swapInterval 0 +set cg_draw2D 0 +set fixedtime 16 +set helpusobi 1 +set sv_randomSeed 1 \
		+set com_skipIntroVideo 1 +set r_vkValidation 0 "$@" > "$lf" 2>&1)
}
mkdir -p "$out/perf"
: > "$out/perf.txt"
for map in t2_rancor t3_rift yavin1; do
	for r in rd-vulkan rdsp-vanilla; do
		log "performance: $map with $r"
		h="$out/perf/home_${r}"
		fresh_home "$h"
		t0=$(date +%s.%N); run_game "$r" "$h" "$out/perf/${map}_${r}_short.log" +devmap "$map" +waittime 4000 +quit; t1=$(date +%s.%N)
		fresh_home "$h"
		t2=$(date +%s.%N); run_game "$r" "$h" "$out/perf/${map}_${r}_long.log" +devmap "$map" +waittime 4000 \
			+set r_frameStats 250 +waittime 24000 +quit; t3=$(date +%s.%N)
		ms=$(python3 -c "print('%.2f' % (((($t3)-($t2))-(($t1)-($t0)))*1000/1250))")
		echo "$map $r: $ms ms/frame" | tee -a "$out/perf.txt" "$out/progress.txt"
		grep -a "frames:" "$out/perf/${map}_${r}_long.log" | tail -2 >> "$out/perf.txt"
	done
done

# ---- 4. Fullscreen at the desktop resolution -------------------------------
log "fullscreen (rd-vulkan, desktop resolution, about 15 s)"
mkdir -p "$out/fullscreen"
h="$out/fullscreen/home"
fresh_home "$h"
(cd "$bindir" && "$exe" +set fs_basepath "$basepath" +set fs_homepath "$h" +set cl_renderer rd-vulkan \
	+set r_fullscreen 1 +set r_mode -2 +set r_vkValidation 1 +set r_keepLastFrame 1 +set nosound 1 +set s_initsound 0 +set com_journal 0 +set fixedtime 16 \
	+set helpusobi 1 +set com_skipIntroVideo 1 +devmap t3_rift +waittime 6000 +screenshot_png fullscreen +quit \
	> "$out/fullscreen/fullscreen.log" 2>&1)
cp "$h"/base/screenshots/*.png "$out/fullscreen/" 2>/dev/null

# ---- 5. Summary ------------------------------------------------------------
log "summary"
{
	echo "== crashes / timeouts"
	grep -l -a -E "Segmentation|Aborted|signal|TIMED OUT|ERROR:" "$out"/shots/*/*.log "$out"/perf/*.log "$out"/fullscreen/*.log 2>/dev/null
	echo "== rd-vulkan validation messages (count per log)"
	grep -c -a "rd-vulkan (validation)" "$out"/shots/rd-vulkan/*.log "$out"/perf/*rd-vulkan*.log "$out"/fullscreen/*.log 2>/dev/null | grep -v ":0$"
	echo "== rd-vulkan warnings (unique)"
	cat "$out"/shots/rd-vulkan/*.log "$out"/perf/*rd-vulkan*.log "$out"/fullscreen/*.log 2>/dev/null | grep -a -i "rd-vulkan" | grep -a -i -E "warn|fail|error|not found" | sort | uniq -c | sort -rn | head -60
	echo "== rd-vulkan init lines"
	grep -a -h -E "rd-vulkan: (initialized|drawing at)" "$out"/shots/rd-vulkan/*.log "$out"/fullscreen/*.log 2>/dev/null | sort | uniq -c
	echo "== performance"; cat "$out/perf.txt"
	echo "== reference check"; cat "$out/check.txt"
} > "$out/summary.txt" 2>&1

rm -rf "$out"/home_* "$out"/perf/home_* "$out"/fullscreen/home
tar -czf "$out.tar.gz" -C "$(dirname "$out")" "$(basename "$out")"
log "done: $out.tar.gz"
