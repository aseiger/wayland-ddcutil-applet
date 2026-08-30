# bar_applet – wf-panel-pi Display Settings Plugin

A lightweight **wf-panel-pi** plugin for **Raspberry Pi OS** (Wayland) that
provides quick access to **brightness** and **volume** controls directly from
the taskbar, using **DDC/CI** to talk to the monitor over I²C.

## Features

- **Brightness slider** – reads/writes the monitor's brightness via DDC/CI
  (VCP feature `0x10`) using `ddcutil`.
- **LCD brightness slider** – sets the SPI LCD display's backlight via the
  `lcdstats` daemon (socket-only; the daemon applies it to the display).
- **Volume slider** – reads/writes the monitor's built-in speaker volume via
  DDC/CI (VCP feature `0x62`) using `ddcutil`.
- **View switcher** – a single button that cycles the daemon's screen views;
  the screen list and names come from the display server (the `views` field
  of status messages, its source of truth) and are refreshed after every
  cycle click; the label reflects the current view.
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

## Building

```bash
make
```

This produces `libbar_applet.so` in the project root.

## Testing

```bash
make integration-test              # full IPC suite (real C client <-> real server)
IPC_TEST_FILTER=reconnect make integration-test   # run one test by name fragment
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
messages (server must survive), and escaped view names in status output.

## Installing

```bash
sudo make install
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

## How It Works

| Component  | Mechanism |
|------------|-----------|
| Brightness | DDC/CI VCP 0x10 (0–100) via libddcutil in-process when available (`src/ddc.c`), else `ddcutil getvcp/setvcp 10`. |
| Volume     | DDC/CI VCP 0x62 (0–100) via libddcutil in-process when available, else `ddcutil getvcp/setvcp 62`. |
| LCD brightness | `{"type": "lcd_brightness", "value": N}` over the socket — the daemon applies it to the SPI LCD. |
| View switch | `{"type": "view", "value": N}` over the socket; the applet cycles views locally and confirms the active view via `get_status`. |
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
