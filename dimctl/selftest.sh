#!/usr/bin/env bash
#
# dimctl/selftest.sh - does the dim overlay actually cover the whole screen?
#
# This exists because of a real bug: labwc reserves the panel strip as an
# exclusive zone, so a layer surface sized to the "usable" area left the top
# ~48 px at full brightness -- visible as a bright band above the dimmed
# desktop.  It was found by eye and only fixed by accident.  A compositor
# update can bring it back, and nothing in the test suite would notice.
#
# Three checks:
#
#   geometry              Start a throwaway daemon on a private runtime dir with
#                         DIMCTL_VERBOSE=1 and read the size the compositor
#                         actually configured.  Must be at least the full mode,
#                         which is what the overscan trick buys.  Nothing
#                         visible: it stays at level 1.0, i.e. alpha 0.
#
#                         Necessary but NOT sufficient.  Measured with
#                         DIMCTL_OVERSCAN=0 (the bug turned back on): configure
#                         still reported the full 1920x1080 -- the surface was
#                         the right size, it just sat below the panel's
#                         exclusive zone, leaving rows 0-16 at ratio 1.000.
#
#   live daemon env       Ask the daemon that is actually running what overscan
#                         it is using ("status" reports it) and compare with the
#                         default.  A daemon inherits the environment of
#                         whatever first spawned it and then lives for days, so
#                         a DIMCTL_OVERSCAN exported by some long-finished test
#                         session keeps quietly dimming the wrong rectangle.
#                         This happened for real: a bright sliver across the top
#                         with a healthy-looking overlay count.
#
#   photometric (default) Photograph the real screen with grim at full and at
#                         30% dim, and require every row with signal to sit near
#                         the median.  This is the only check that sees reality:
#                         position, painting, a second layer on top.  The screen
#                         visibly dims for about two seconds and your previous
#                         level is restored afterwards.  Skip it with
#                         --geometry-only.
#
# Usage: dimctl/selftest.sh [--geometry-only] [-o OUTPUT] [-v]
#
set -uo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(dirname "$here")
verbose=0
photometric=1
output=""

while [ $# -gt 0 ]; do
    case "$1" in
        --geometry-only) photometric=0 ;;
        --photometric)   photometric=1 ;;      # still accepted, now the default
        -o)            output=$2; shift ;;
        -v|--verbose)  verbose=1 ;;
        -h|--help)     sed -n '2,42p' "$0"; exit 0 ;;
        *)             echo "unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done

fails=0
note() { [ "$verbose" = 1 ] && echo "  info  $*"; }
pass() { echo "  ok    $*"; }
fail() { echo "  FAIL  $*"; fails=$((fails + 1)); }

# dimctl binary: prefer the installed one, fall back to the build tree
DIMCTL=${DIMCTL:-$HOME/.local/bin/dimctl}
[ -x "$DIMCTL" ] || DIMCTL=$here/dimctl
[ -x "$DIMCTL" ] || { echo "dimctl binary not found; run 'make -C dimctl'" >&2; exit 2; }

rt_real=${XDG_RUNTIME_DIR:-/run/user/$(id -u)}
display=${WAYLAND_DISPLAY:-}
if [ -z "$display" ] || [ ! -e "$rt_real/$display" ]; then
    echo "needs a Wayland session (WAYLAND_DISPLAY=$display)" >&2
    exit 2
fi

mode_dims=$(wlr-randr 2>/dev/null | awk -v want="$output" '
    /^[A-Za-z]/ { name = $1; sel = (want == "" || want == name) }
    sel && /current/ && $1 ~ /^[0-9]+x[0-9]+$/ { split($1, a, "x"); print a[1], a[2]; exit }')
if [ -z "$mode_dims" ]; then
    echo "could not read the current mode from wlr-randr${output:+ for $output}" >&2
    exit 2
fi
set -- $mode_dims; mode_w=$1; mode_h=$2

echo "dimctl coverage selftest  (output=${output:-first}, mode=${mode_w}x${mode_h})"

# --------------------------------------------------------------------------
# 1. geometry: what size did the compositor hand the overlay?
# --------------------------------------------------------------------------

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
ln -s "$rt_real/$display" "$tmp/$display"

# -o also selects the output; without it dimctl picks the first one, and wlr-randr
# above picked the first one with a current mode, so they agree by construction.
XDG_RUNTIME_DIR="$tmp" DIMCTL_VERBOSE=1 "$DIMCTL" --daemon >/dev/null 2>"$tmp/log" &
pid=$!

i=0
while [ ! -S "$tmp/dimctl.sock" ] && [ $i -lt 100 ]; do sleep 0.05; i=$((i + 1)); done
if [ ! -S "$tmp/dimctl.sock" ]; then
    fail "throwaway daemon did not come up: $(head -c 200 "$tmp/log")"
else
    sleep 0.4                                   # let configure land
    conf=$(grep -o 'configure [0-9]*x[0-9]*' "$tmp/log" | tail -1 | awk '{print $2}')
    kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null
    if [ -z "$conf" ]; then
        fail "no 'configure WxH' in verbose log -- cannot judge coverage"
    else
        set --; conf_w=${conf%x*}; conf_h=${conf#*x}
        note "compositor configured ${conf_w}x${conf_h}"
        if [ "$conf_w" -ge "$mode_w" ] && [ "$conf_h" -ge "$mode_h" ]; then
            pass "overlay covers the full mode (${conf} >= ${mode_w}x${mode_h})"
        else
            fail "overlay is smaller than the mode ($conf < ${mode_w}x${mode_h}): a strip of the screen will stay undimmed -- raise DIMCTL_OVERSCAN (currently ${DIMCTL_OVERSCAN:-96})"
        fi
        note "passing here does not prove coverage; use --photometric"
    fi
fi

# --------------------------------------------------------------------------
# 2. the daemon that is actually running: what overscan did it inherit?
# --------------------------------------------------------------------------

expected_overscan=${DIMCTL_OVERSCAN:-96}
if live=$("$DIMCTL" status 2>/dev/null); then
    live_ovl=$(echo "$live" | grep -o 'overscan [0-9]*' | awk '{print $2}')
    if [ -z "$live_ovl" ]; then
        fail "running daemon does not report its overscan -- too old to self-inspect; restart it"
    elif [ "$live_ovl" != "$expected_overscan" ]; then
        fail "running daemon uses overscan $live_ovl but the default here is $expected_overscan: it inherited an environment that no longer applies (kill $(pgrep -x dimctl) to pick up ${expected_overscan})"
    else
        pass "running daemon uses overscan $live_ovl, as expected"
    fi
    note "live daemon: $live"
else
    echo "  note  no daemon running (one is spawned on demand) -- nothing to inspect"
fi

# --------------------------------------------------------------------------
# 3. photometric: photograph the real screen, compare row by row
# --------------------------------------------------------------------------

if [ "$photometric" = 1 ]; then
    if ! command -v grim >/dev/null; then
        fail "grim not installed -- skipping the photometric check"
    else
        if ! "$DIMCTL" status >/dev/null 2>&1; then
            echo "  note  no live daemon to photograph (one is spawned on demand) -- skipping"
        else
        before=$("$DIMCTL" status 2>/dev/null | grep -o 'level [0-9.]*' | awk '{print $2}')
        parked_before=0
        dimctl status 2>/dev/null | grep -q "(parked)" && parked_before=1
        note "restoring to level=${before:-1.0} parked=$parked_before"

        restore() {
            [ -n "${before:-}" ] && "$DIMCTL" "$(awk -v b="$before" 'BEGIN{printf "%.4f", b*100}')" >/dev/null 2>&1
            [ "$parked_before" = 1 ] && "$DIMCTL" hide >/dev/null 2>&1
        }
        trap 'restore; rm -rf "$tmp"' EXIT

        echo "  ... dimming the screen for ~2s"
        "$DIMCTL" 100 >/dev/null 2>&1; sleep 0.5
        grim -t ppm "$tmp/base.ppm" 2>/dev/null
        "$DIMCTL" 30 >/dev/null 2>&1; sleep 0.7
        grim -t ppm "$tmp/dim.ppm" 2>/dev/null

        if [ ! -s "$tmp/base.ppm" ] || [ ! -s "$tmp/dim.ppm" ]; then
            fail "grim capture failed"
        else
            python3 - "$tmp/base.ppm" "$tmp/dim.ppm" <<'PY'
import sys

def read_ppm(path):
    with open(path, "rb") as f:
        if f.readline().strip() != b"P6":
            raise ValueError("not a P6 ppm: " + path)
        line = f.readline()
        while line.startswith(b"#"):
            line = f.readline()
        w, h = map(int, line.split())
        maxv = int(f.readline())
        data = f.read()
    assert maxv == 255, "expected 8-bit ppm"
    return w, h, data

bw, bh, bd = read_ppm(sys.argv[1])
dw, dh, dd = read_ppm(sys.argv[2])
if (bw, bh) != (dw, dh):
    print(f"  FAIL  captures differ in size: {bw}x{bh} vs {dw}x{dh}")
    sys.exit(1)

stride = bw * 3
# every 8th row, sampled every 4th pixel: fast, and still 100+ rows of coverage
rows, skipped = [], 0
for y in range(0, bh, 8):
    base = dim = 0
    n = 0
    off = y * stride
    for x in range(0, bw * 3, 12):
        base += bd[off + x] + bd[off + x + 1] + bd[off + x + 2]
        dim  += dd[off + x] + dd[off + x + 1] + dd[off + x + 2]
        n += 3
    b, d = base / n, dim / n
    if b < 8:                     # black rows carry no information
        skipped += 1
        continue
    rows.append((y, d / b))

if len(rows) < 8:
    print(f"  FAIL  only {len(rows)} rows had signal -- put something bright on screen")
    sys.exit(1)

vals = sorted(r for _, r in rows)
median = vals[len(vals) // 2]
lo, hi = vals[0], vals[-1]
top = [r for y, r in rows if y < 64]

print(f"  info  {len(rows)} rows judged, {skipped} skipped as black")
print(f"  info  ratio at 30% dim: min {lo:.3f}  median {median:.3f}  max {hi:.3f}")
if top:
    print(f"  info  top 64px (panel strip): {' '.join(f'{r:.3f}' for r in top[:6])}")

bad = [f"{y}:{r:.3f}" for y, r in rows if abs(r - median) > 0.15 * median]
if len(rows) - skipped >= 8 and not (median > 0.15 and median < 0.55):
    print(f"  FAIL  median ratio {median:.3f} is not near the requested 0.30 "
          "-- the overlay is not dimming by the amount asked for")
    sys.exit(1)
if bad:
    shown = ", ".join(bad[:8]) + (", ..." if len(bad) > 8 else "")
    print(f"  FAIL  {len(bad)} row(s) deviate >15% from the median: {shown}")
    print("        uneven dim: part of the screen is escaping the overlay")
    sys.exit(1)
print("  ok    every judged row dims uniformly (within 15% of median)")
PY
            [ $? -eq 0 ] || fails=$((fails + 1))
        fi
        fi
    fi
else
    echo "  note  photometric check skipped (--geometry-only); it is the check that sees reality"
fi

echo "=================================================="
if [ "$fails" = 0 ]; then
    echo "overlay covers the screen"
else
    echo "$fails failure(s)"
fi
exit "$fails"
