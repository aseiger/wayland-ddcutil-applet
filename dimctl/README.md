# dimctl — dim past the panel's backlight floor

Fullscreen layer-shell dimmer. The bar applet's brightness bar drives DDC/CI
down to the panel's hardware floor and this for everything below it.

```bash
make
make install          # -> ~/.local/bin/dimctl
```

The applet talks to it over a unix socket and spawns it on demand, so no
autostart entry is needed — but `make install` *is* needed: without the binary
on `PATH`, everything below the "panel min" mark silently does nothing.

## Why this exists

The panel (a "KEB display" on HDMI) has no kernel backlight interface
(`/sys/class/backlight` is empty), so brightness is whatever DDC/CI VCP `0x10`
says — integer 0-100, stopping at the vendor's minimum. Two ways to go further:

| method | works here? | why |
|---|---|---|
| gamma LUT (`wlr-gamma-control`, redshift/gammastep) | **no** | the Pi 5's vc4 pipeline exposes no `GAMMA_LUT` property on any CRTC — only `VRR_ENABLED`. labwc advertises `zwlr_gamma_control_manager_v1`, but wlroots can only answer `failed`. `dimmer.c` here demonstrates that. |
| layer-shell overlay (this tool) | **yes** | a surface painted premultiplied black makes the compositor compute `dst*(1-a)` — an exact multiply of everything under it, applied *after* the backlight, so it keeps going below the floor. |

Check for yourself:

```bash
make probe && ./probe /dev/dri/card1   # lists CRTC properties; no GAMMA_LUT
```

## Usage

```bash
dimctl <percent>     # 0.1 .. 100 relative brightness; fractional is fine
dimctl 25            # a quarter as bright as the panel can independently go
dimctl 37.5          # resolution the DDC-only path cannot express
dimctl status
dimctl park          # remove the overlay, keep the daemon warm for instant re-entry
dimctl off           # remove the overlay and exit
```

The first call spawns a background daemon (pidfile + socket in
`$XDG_RUNTIME_DIR`) that holds the layer surface. The surface has an empty
input region and `keyboard-interactivity none`, so every click and keypress
falls through to whatever is underneath.

The applet **parks** rather than exits when the slider is in its DDC-only
range: `hide` keeps the process and socket alive with no surfaces mapped, so
dipping back below the panel's backlight floor costs ~12 ms instead of a fresh
spawn (~250 ms).

## Verified behaviour

Measured with `grim` against the composited output (framebuffer values are
exactly what the overlay changes):

| set | measured ratio | set | measured ratio |
|---|---|---|---|
| 50% | 0.495 | 8% | 0.079 |
| 25% | 0.266 | 1% | 0.015 |

Covering the whole output took two things:

- ask for the mode size explicitly — `set_size(0, 0)` means "whatever is left
  after exclusive zones", which hands back 1920x1052 and leaves the wf-panel-pi
  strip bright;
- **overscan** — even a 1080px request lands at `y=28`, because an all-edge
  anchored surface is positioned inside the *usable* area. So the surface asks
  for `mode_h + OVERSCAN` (96 px) with `margin.top = -OVERSCAN`; labwc then
  configures 1920x1176 at `y=-96`, covering the output whichever edge the panel
  reserves. The overhang is clipped.

Per-row verification at 30% (dimmed/undimmed ratio for every row with content):
min 0.290, median 0.293, max 0.294 — rows 0-27 included. Before the overscan
fix those rows measured 72.8 while everything below sat at 0.0.

Tuning: `DIMCTL_OVERSCAN=<px>` (default 96) if a taller panel bar ever shows a
sliver again; `DIMCTL_VERBOSE=1` logs the geometry the compositor configured.

## Caveats

- **Captures include it.** The overlay multiplies the composited image, so
  screenshots and any VNC/stream view look like the panel does.
- **The cursor is not dimmed** — the compositor draws it above layer surfaces.
- **No power saving below the floor.** Below DDC 0 the backlight is already at
  minimum; the overlay only darkens the pixels. Use the DDC leg for the upper
  range, which is what the applet does.
- At 100% the surface is *removed*, not made transparent, so the compositor can
  scan out the primary plane directly instead of blending a full-screen layer
  every frame.

- The daemon inherits the environment of whatever first spawned it, and it lives
  until killed.  A `DIMCTL_OVERSCAN` exported by some test session that has long
  since ended therefore keeps taking effect -- seen for real as a bright sliver
  across the top with a healthy overlay count.  `status` reports the effective
  value so this is visible without guessing:

  ```
  $ dimctl status
  level 0.5484 overlays 1 overscan 96
  ```

## Checking it works

```bash
./selftest.sh                      # geometry + live daemon env + grim photometry
                                   # (the screen visibly dims for ~2s)
./selftest.sh --geometry-only      # quiet: no captures, nothing on screen changes
python3 ../tests/dimctl_contract.py   # every command the plugin sends is handled
```

Photometry is on by default because it is the only check that sees reality.
Geometry alone is not sufficient: with `DIMCTL_OVERSCAN=0` it still reports a
correct 1920x1080 while the top two rows stay at full brightness.

## Files

- `dimctl.c` — the overlay daemon + CLI (layer-shell, wl_shm, control socket)
- `dimmer.c` — gamma-LUT attempt; kept because "why not" is a useful answer
- `probe2.c` — dumps DRM CRTC/connector/plane properties (the gamma-LUT check)
- `protocol/` — the two Wayland XMLs, vendored so the build needs no network
  (`wlr-layer-shell` is not shipped by `wayland-protocols`)
