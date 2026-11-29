# bar_applet – wf-panel-pi Display Settings Plugin

A lightweight **wf-panel-pi** plugin for **Raspberry Pi OS** (Wayland) that
provides quick access to **brightness** and **volume** controls directly from
the taskbar, using **DDC/CI** to talk to the monitor over I²C.

## Features

- **Brightness slider** – extended-range main-display brightness. One slider
  drives *both* dimming mechanisms: the monitor's own DDC/CI backlight
  (VCP `0x10`) down to its hardware floor, then a compositor overlay below it,
  so you can go darker than the panel's minimum and with fractional steps
  instead of 101 integers. See [Extended brightness](#extended-brightness).
- **LCD brightness slider** – sets the SPI LCD display's backlight via the
  `lcdstats` daemon (socket-only; the daemon applies it to the display).
  Bottoms out at duty **1**, not 0: at duty 0 the little panel goes fully
  black and looks dead.
- **Linked brightness** – a "Link LCD to main brightness" checkbox. The
  backlight leg carries the link (dragging through the DDC range walks the LCD
  over nearly its whole bar); once only the compositor overlay is left, the LCD
  just creeps across its bottom few percent. Bidirectional, echo-safe,
  remembered in `~/.cache/bar_applet/link`.
- **Volume slider** – reads/writes the monitor's built-in speaker volume via
  DDC/CI (VCP feature `0x62`) using `ddcutil`.
- **View switcher** – a single button that cycles the daemon's screen views;
  the screen list and names come from the display server (the `views` field
  of status messages, its source of truth) and are refreshed after every
  cycle click; the label reflects the current view.
- **SDR tuning** – controls for the RTL-SDR waterfall: step buttons
  (±25 kHz / ±250 kHz, manual gain ±1 dB), text entries to set the center
  frequency and the bandwidth (= sample rate) directly, and an AGC toggle.
  The section is shown **only while the daemon's active view is the SDR
  screen**, identified by its registered *name* ("SDR") from the server's
  `views` registry — never by hardcoded index, and hidden on daemons without
  a registry or when disconnected. A readout shows the current center
  frequency + gain/AGC as reported in status (`sdr` field), refreshed after
  every commit; bandwidth is re-shown at the *effective* rate if the dongle
  clamps what was requested, and the manual-gain buttons are dimmed while AGC
  is on.
- **lcdstats integration** – talks to a local `lcdstats` daemon over a Unix
  domain socket (`/tmp/lcdstats.sock`) using a JSON Lines protocol, keeping an
  external LCD status display in sync. A background thread keeps the link
  alive (retries every 5s while the daemon is down, reconnects after 2s on a
  drop) and a connection indicator shows the current state.
- Single-click popup that auto-dismisses on click-outside.
- Minimal dependencies – GTKmm 3.0 and the wf-panel-pi SDK.

## Prerequisites

Install the build dependencies on your Raspberry Pi:

```bash
sudo apt update
sudo apt install build-essential pkg-config wf-panel-pi-dev libgtkmm-3.0-dev ddcutil libddcutil-dev
```
`libddcutil-dev` is optional but recommended: it enables the in-process DDC/CI
backend (no process spawning per read/write).  Without it the applet still
works, falling back to launching the `ddcutil` CLI as before.

The extended brightness range (everything below the "panel min" mark) also
needs the `dimctl/` daemon in this repo, which builds against Wayland:

```bash
sudo apt install libwayland-dev libwayland-bin wayland-protocols
```

## Building

```bash
make
```

This produces `libbar_applet.so` in the project root.

```bash
make -C dimctl            # the overlay daemon (builds into dimctl/dimctl)
```

The plugin itself does not link against it -- it talks to it over a unix socket
and spawns it on demand -- so the panel builds without Wayland, but the dim
region below the panel's hardware floor needs the binary installed.

## Testing

```bash
make integration-test              # full IPC suite (real C client <-> real server)
IPC_TEST_FILTER=reconnect make integration-test   # run one test by name fragment
make dimap-check                   # brightness mapping: monotonicity, endpoints,
                                   # pos <-> (DDC, overlay) round trip
make contract-test                 # dimctl socket protocol: command words match on
                                   # both sides, and hide parks rather than exits
make selftest                      # does the overlay cover the whole screen?
                                   # (photographs it -- screen dims ~2s)
./dimctl/selftest.sh --geometry-only   # quiet version, nothing visible
```

`contract-test` exists because the applet and the overlay daemon are joined by
four bare strings over a socket (`level`, `hide`, `off`, `status`). Nothing
links those words, so renaming one on either side used to fail *silently*: the
brightness bar keeps moving and only the range below the panel's floor dies. It
cross-checks the two source files, then drives a private daemon instance (own
`XDG_RUNTIME_DIR`, near-transparent level, so nothing visibly dims) to pin the
behaviour the applet relies on: `hide` parks the surfaces but keeps the process
alive, and a later `level` re-shows it without paying a respawn.

`selftest.sh` guards coverage of the dim region, in three layers. The cheap
geometry check reads the size a throwaway daemon was configured -- but measured
with `DIMCTL_OVERSCAN=0`, i.e. with the original top-sliver bug switched back on,
it still reported the full 1920x1080 while grim showed the first two rows at
ratio 1.000 (the surface was sized right and merely positioned below the panel's
exclusive zone). So it photographs reality by default: `grim` at full brightness
and at 30%, every row with signal required within 15% of the median, previous
level restored afterwards.

The middle layer exists because of a second, dumber failure: a daemon inherits
the environment of whatever first spawned it and then lives for days. A stray
`DIMCTL_OVERSCAN=0` exported by a finished test session kept the top sliver at
full brightness while the overlay count looked perfectly healthy. `status`
therefore reports its effective overscan, and the selftest compares it with what
the current environment implies:

```
FAIL  running daemon uses overscan 96 but the default here is 99: it inherited
      an environment that no longer applies (kill 143218 to pick up 99)
```

The suite (`tests/test_ipc_integration.py`) drives the **real** `src/lcdstats.c`
client — built into a small line-oriented harness — against the **real**
`DisplayControl/display_server.py` (located via `DISPLAYCONTROL_DIR`, or
auto-detected at `../../../DisplayControl`). Servers run in-process on private
sockets in a temp dir, so the suite is safe to run alongside the live
`lcdstats.service`; it never touches `/tmp/lcdstats.sock`.

The C client honours an optional override for its socket path, which is what
makes isolated testing possible:

```bash
LCDSTATS_SOCK_PATH=/tmp/other.sock   # default: /tmp/lcdstats.sock
```

Covered: connect + initial status, brightness/LCD/volume round-trips, view
cycling against the server's `views` registry, out-of-range clamping,
disconnect/reconnect with state resend, legacy daemons without a `views`
field (graceful 2-view fallback), multi-client consistency, malformed
messages (server must survive), escaped view names in status output, and
SDR tuning — the `sdr` state field in status messages (parse + updates)
and the tune/gain event path from the client to the server's queue.
The daemon-side tuning logic itself is covered by DisplayControl's own
offline suite (`tests/test_sdr_tuning.py`, no hardware needed).

## Installing

```bash
sudo make install
make -C dimctl install    # -> ~/.local/bin/dimctl, no sudo needed
```

Then restart the panel:

```bash
killall wf-panel-pi; wf-panel-pi &
```

Add `bar_applet` to your panel configuration to see the **Display Settings**
icon in the taskbar.

## Uninstalling

```bash
sudo make uninstall
killall wf-panel-pi; wf-panel-pi &
```

## Project Structure

```
bar_applet/
├── data/
│   └── bar_applet.desktop    # Plugin descriptor
├── src/
│   ├── bar_applet.cpp        # Main plugin (UI, wf-panel-pi integration)
│   ├── ddc.c                 # DDC/CI backend: libddcutil in-process + CLI fallback
│   ├── ddc.h
│   ├── brightness.c          # Brightness backend (DDC/CI via ddcutil)
│   ├── brightness.h
│   ├── lcdstats.c            # lcdstats daemon client (Unix socket, JSON)
│   ├── lcdstats.h
│   ├── volume.c              # Volume backend (DDC/CI via ddcutil)
│   └── volume.h
├── Makefile
└── README.md
```

## Extended brightness

The panel (a "KEB display" over HDMI) exposes its backlight only through
DDC/CI VCP `0x10`, range 0-100 — coarse, and it stops at whatever minimum the
vendor chose. Two facts about this hardware shape the design:

- **No gamma path.** The Pi 5's vc4 display pipeline exposes no `GAMMA_LUT`
  property on any CRTC (only `VRR_ENABLED`), so `wlr-gamma-control` — what
  redshift/gammastep use — can only ever answer `failed`. labwc advertises the
  protocol, but nothing can satisfy it. `make -C dimctl probe && ./dimctl/probe`
  lists the CRTC properties if you want to re-check.
- **An overlay does work.** A fullscreen layer-shell surface painted
  premultiplied black makes the compositor compute `dst*(1-a)` — an exact
  multiply of everything under it, including the panel strip. That dims past
  the backlight floor with 256 alpha steps; measured against grim captures:
  set 50% -> 0.495, 25% -> 0.266, 8% -> 0.079, 1% -> 0.015. The daemon is
  `dimctl` (**vendored in this repo as `dimctl/`**, installed to
  `~/.local/bin/dimctl`).
- **Covering the panel strip needs overscan.** A layer surface anchored on all
  four edges is placed inside the *usable* area, so wf-panel-pi's 28 px
  reservation left a bright sliver across the top: rows 0–27 measured 72.8
  while everything below was 0.0. `dimctl` now asks for `mode_h + 96` with
  `margin.top = -96`, which labwc configures as 1920x1176 at `y=-96` — full
  coverage either way the panel is docked. Re-verified per row at 30%:
  min 0.290, median 0.293, max 0.294 across all rows with content.

`src/dimap.c` maps one slider position onto the two mechanisms, **log-uniform
in light output** so every step is an equal perceived change:

| slider | mechanism | example |
|---|---|---|
| 100 -> 64.6 | DDC backlight 100 -> 0, overlay off | 90 -> DDC 57 |
| 64.6 ("panel min" mark) | backlight floor, light ≈ 25% of max | |
| 64.6 -> **40** | DDC pinned at 0, overlay 1.0 -> 0.38 | 50 -> overlay 0.57 |

The bar stops at **40** rather than 0. That is already ~9.6% of full light —
well under the panel's own 25% floor — and it means a swipe to the end cannot
leave you staring at a black screen. `BAR_APPLET_DIM_POS_MIN=0` gives the full
range back.

Notes on behaviour:

- Positions are fractional (0.25 steps = 240 stops across the bar) and persist
  in `~/.cache/bar_applet/pos`, because DDC alone cannot represent them. A
  saved value below the current floor is clamped up on load.
- The slider is the applet's own state: a rounded `brightness` echoed back by
  the `lcdstats` daemon will *not* snap it, unless the applet has no local
  state yet.
- **Overlay first, backlight second.** The overlay answers in ~1 ms; a DDC/CI
  write can sit on this I2C bus for hundreds of ms, longer when libddcutil
  retries. Applying the backlight first made the dim region feel dead on
  entry, so `apply_extended_pos()` now sets the overlay before writing VCP
  `0x10`.
- **The daemon is parked, not killed, in the DDC range.** Moving above the
  "panel min" mark used to send `off`, which exited the daemon -- so every
  entry into the dim region paid a fresh spawn. It now sends `hide`: surfaces
  go away (no compositing cost, direct scan-out still possible) but the process
  and socket stay up, and re-entry is ~12 ms instead of ~250 ms. `dimctl off`
  still tears it down completely.
- If labwc restarts, the overlay surface disappears; the poll loop pings
  `dimctl` a few times a minute and re-applies, so the panel cannot sit
  brighter than the slider claims.
- An external backlight change (panel OSD, a stray `ddcutil`) must read back
  the same value on **two** consecutive poll cycles before it is mirrored into
  the slider. One stale read -- write still in flight, or a bus retry -- used
  to be able to yank the position back after the 1.5 s suppression window.
- Tunables (optional env): `BAR_APPLET_DIM_POS_MIN` (bottom of the bar,
  default 40), `BAR_APPLET_DIM_FLOOR` (relative light at DDC=0, default 0.25),
  `BAR_APPLET_DIM_MIN` (darkest reachable, default 0.02). If the crossover is
  visible in practice, nudge `DIM_FLOOR` to match the panel.
- The overlay is part of the composited image, so screen captures and the
  wayvnc stream show the dimming too (deliberate: remote view matches the
  panel).

## Linking the two displays

The two legs of the main slider are not comparable things — one moves real
backlight, the other multiplies pixels after the panel has bottomed out — so a
link that is uniform along the slider feels wrong: it drags the LCD most of the
way down while the screen is still bright, then keeps dragging it after the
panel has nothing left to give.

Instead the link is weighted by what each leg does (`dim_lcd_for_pos()` /
`dim_pos_for_lcd()` in `dimap.c`):

```
backlight leg   duty = knee + (100 - knee) * (ddc/100)     strong, ~90 duty points
overlay leg     duty = LCD_MIN .. knee                     a nudge, ~9 points
```

| main slider | LCD duty | main light output | leg |
|---|---|---|---|
| 100 | 100 | 100% | backlight |
| 90 | 61 | 68% | backlight |
| 80 | 35 | 46% | backlight |
| 70 | 17 | 31% | backlight |
| **64.6** ("panel min") | **10** | 25% | crossover |
| 60 | 8 | 21% | overlay |
| 55 | 5 | 17% | overlay |
| 50 | 4 | 14% | overlay |
| **40** (slider floor) | **1** | 9.6% | overlay |

The bottom of the main bar and the bottom of the LCD are tied by construction:
`dim_lcd_for_pos(dim_pos_min())` is `DIM_LCD_MIN` (duty 1), so moving the
slider floor moves the linked LCD floor with it -- no second constant to keep
in step.

`BAR_APPLET_LINK_KNEE` sets the duty at the crossover, i.e. how much of the
LCD's range the overlay leg gets — default 10. Raise it if the LCD still drops
too much below the panel's floor; lower it toward 1 to make the overlay leg
almost inert (at which point the link effectively means "follow the backlight",
and the LCD only moves when the panel is really dimming).

Details worth knowing:

- **Bidirectional.** Dragging the LCD bar moves the main slider via
  `dim_pos_for_lcd()`. The follow-up uses `set_slider_value()`, which is
  echo-suppressed, so the two cannot oscillate.
- Turning the link **on** ties them immediately: the LCD snaps to where the
  main bar says it belongs. Turning it **off** leaves both where they are.
- A linked move of the main slider stamps `last_local_brightness`, so the poll
  loop does not mistake our own backlight write for someone else changing it
  and mirror it back.
- Only *user* moves propagate. Daemon status echo and external-backlight
  mirroring update displays but never drag the other bar, so a stray `ddcutil`
  run cannot dim the SPI panel behind your back.
- Below the crossover the LCD bar only has ~9 duty points, so dragging *it*
  moves the main slider in coarse (~4 position) jumps. That is inherent to the
  overlay leg being a small part of the link; `make dimap-check` pins the
  tolerances (±1 above the crossover, ±4.5 below).

## How It Works

| Component  | Mechanism |
|------------|-----------|
| Brightness | DDC/CI VCP 0x10 (0–100) via libddcutil in-process when available (`src/ddc.c`), else `ddcutil getvcp/setvcp 10`. |
| Volume     | DDC/CI VCP 0x62 (0–100) via libddcutil in-process when available, else `ddcutil getvcp/setvcp 62`. |
| LCD brightness | `{"type": "lcd_brightness", "value": N}` over the socket — the daemon applies it to the SPI LCD. |
| View switch | `{"type": "view", "value": N}` over the socket; the applet cycles views locally and confirms the active view via `get_status`. |
| SDR tuning  | `{"type": "sdr", ...}` over the socket — `tune` (±Hz), `freq` (absolute Hz), `bandwidth` (`rate_sps`; device may clamp, effective value reported back), `gain` (±dB) and `agc` (`on`). The daemon applies each to the waterfall (live or on next open); status carries `{"center_hz": …, "gain_db": …, "rate_sps": …, "agc": …}`. Controls appear only while the active view's registered name is “SDR”. |
| lcdstats   | Newline-delimited JSON over a Unix stream socket at `/tmp/lcdstats.sock`. On connect the daemon sends a `status` message (brightness, lcd_brightness, volume, view); the applet re-sends its last values to restore state. A background thread keeps the link alive (5s retry / 2s reconnect). |

### DDC/CI Permissions

DDC/CI goes over the `/dev/i2c-*` device nodes (libddcutil opens them
directly; the CLI fallback does the same).  By default these are accessible
only to root. To allow your user without `sudo`, add yourself to the `i2c`
group:

```bash
sudo usermod -aG i2c $USER
```

Then log out and back in (or reboot). Verify with:

```bash
ddcutil detect
```

## License

MIT
