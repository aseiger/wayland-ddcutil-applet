#!/usr/bin/env python3
"""
test_ipc_integration.py - integration tests for the displaycontrol <-> bar
applet IPC link.

Drives the REAL C client (src/lcdstats.c, via tests/integration_client.c)
against the REAL Python server (DisplayControl/display_server.py
DisplayControlServer), on a private socket selected through the
LCDSTATS_SOCK_PATH environment variable — so these tests never touch the
live /tmp/lcdstats.sock or the running lcdstats service.

Run from anywhere:

    python3 tests/test_ipc_integration.py            # all tests
    python3 tests/test_ipc_integration.py -k view    # only matching names

The C harness is built automatically (gcc) into build/integration_client.
"""

import json
import os
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
PROJECT_ROOT = os.path.dirname(HERE)                    # .../devel/bar_applet
BUILD_DIR = os.path.join(PROJECT_ROOT, "build")

# --- locate the DisplayControl project (the server side) -----------------
DEFAULT_DC_DIRS = [
    os.environ.get("DISPLAYCONTROL_DIR", ""),           # explicit override
    os.path.abspath(os.path.join(HERE, "../../../DisplayControl")),
]


def find_displaycontrol():
    for d in DEFAULT_DC_DIRS:
        if d and os.path.isfile(os.path.join(d, "display_server.py")):
            return d
    raise SystemExit("ERROR: cannot locate DisplayControl/display_server.py "
                     "(set DISPLAYCONTROL_DIR)")


DC_DIR = None  # set in setUpModule / main

# --------------------------------------------------------------------------
# Building the C harness
# --------------------------------------------------------------------------

HARNESS_SRC = os.path.join(HERE, "integration_client.c")
CLIENT_SRC = os.path.join(PROJECT_ROOT, "src", "lcdstats.c")
HARNESS_BIN = os.path.join(BUILD_DIR, "integration_client")


def build_harness():
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        raise SystemExit("ERROR: no C compiler found to build the harness")

    need_build = (not os.path.exists(HARNESS_BIN)
                  or os.path.getmtime(HARNESS_BIN) < max(
                      os.path.getmtime(HARNESS_SRC),
                      os.path.getmtime(CLIENT_SRC),
                      os.path.getmtime(os.path.join(PROJECT_ROOT, "src", "lcdstats.h"))))

    if need_build:
        os.makedirs(BUILD_DIR, exist_ok=True)
        cmd = [gcc, "-Wall", "-Wextra", "-O2", "-pthread", "-I",
               os.path.join(PROJECT_ROOT, "src"),
               HARNESS_SRC, CLIENT_SRC, "-o", HARNESS_BIN]
        proc = subprocess.run(cmd, capture_output=True, text=True)
        if proc.returncode != 0:
            raise SystemExit("ERROR: harness build failed:\n" + proc.stderr)
    return HARNESS_BIN


# --------------------------------------------------------------------------
# The C client under test (subprocess speaking the line protocol)
# --------------------------------------------------------------------------

class ClientHarness:
    """One instance of the compiled bar-applet C client."""

    def __init__(self, socket_path):
        self.proc = subprocess.Popen(
            [HARNESS_BIN],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            env=dict(os.environ, LCDSTATS_SOCK_PATH=socket_path),
            text=True, bufsize=1,
        )
        self._buf = b""

    def cmd(self, line, timeout=8.0):
        """Send one command, return the single result line (stripped)."""
        if self.proc.poll() is not None:
            raise RuntimeError("harness died; stderr:\n" +
                               self.proc.stderr.read().decode(errors="replace"))
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()

        deadline = time.monotonic() + timeout
        while b"\n" not in self._buf:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(f"harness timed out on {line!r}; "
                                   f"got so far: {self._buf!r}")
            ready, _, _ = select.select([self.proc.stdout], [], [], min(remaining, 0.5))
            if not ready:
                continue
            chunk = os.read(self.proc.stdout.fileno(), 4096)
            if not chunk:
                raise RuntimeError("harness closed stdout; stderr:\n" +
                                   self.proc.stderr.read().decode(errors="replace"))
            self._buf += chunk

        line_bytes, self._buf = self._buf.split(b"\n", 1)
        return line_bytes.decode()

    @staticmethod
    def parse(result):
        """Parse 'key=value ...' result lines into a dict (values kept as str)."""
        out = {}
        for tok in result.split(" "):
            if "=" in tok:
                k, v = tok.split("=", 1)
                out[k] = v
        return out

    @staticmethod
    def unescape(s):
        out = []
        i = 0
        while i < len(s):
            c = s[i]
            if c == "\\" and i + 1 < len(s):
                nxt = s[i + 1]
                mapping = {"\\": "\\", "|": "|", "s": " ",
                           "n": "\n", "t": "\t"}
                out.append(mapping.get(nxt, nxt))
                i += 2
            else:
                out.append(c)
                i += 1
        return "".join(out)

    @staticmethod
    def split_unescaped(s, sep):
        """Split on `sep`, but not when it is backslash-escaped."""
        parts, cur = [], []
        i = 0
        while i < len(s):
            c = s[i]
            if c == "\\" and i + 1 < len(s):
                cur.append(c)
                cur.append(s[i + 1])
                i += 2
            elif c == sep:
                parts.append("".join(cur))
                cur = []
                i += 1
            else:
                cur.append(c)
                i += 1
        parts.append("".join(cur))
        return parts

    def views_list(self, result):
        """Parse the pipe-joined views field of a `status` line."""
        p = self.parse(result)
        raw = p.get("views", "")
        if not raw:
            return []
        return [self.unescape(v) for v in self.split_unescaped(raw, "|")]

    def close(self):
        try:
            self.cmd("quit", timeout=3.0)
        except Exception:
            pass
        try:
            self.proc.wait(timeout=2.0)
        except subprocess.TimeoutExpired:
            self.proc.kill()


# --------------------------------------------------------------------------
# Server-side helpers
# (RawClient + server factories below; the legacy-daemon used in test 6 is
# defined inline there because it needs to record 'view' messages.)
# --------------------------------------------------------------------------

def make_server(socket_path, seed_lcd=-1):
    import display_server  # noqa: imported after sys.path setup in main()
    server = display_server.DisplayControlServer(socket_path=socket_path)
    if seed_lcd >= 0:
        server.set_lcd_brightness(seed_lcd)
    return server


class RawClient:
    """Plain-protocol client used to cross-check the C client's view."""

    def __init__(self, socket_path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(5.0)
        self.sock.connect(socket_path)
        # server sends a status line on connect — grab it
        self.on_connect_status = self._read_json()

    def send(self, obj):
        self.sock.sendall((json.dumps(obj) + "\n").encode())

    def _read_json(self):
        buf = b""
        while not buf.endswith(b"\n"):
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError("server closed the connection")
            buf += chunk
        return json.loads(buf.decode().rstrip("\n"))

    def get_status(self):
        self.send({"type": "get_status"})
        return self._read_json()

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


# --------------------------------------------------------------------------
# Per-test sandbox
# --------------------------------------------------------------------------

class TestCtx:
    """One test's world: temp socket dir, C harness handle, server handles."""

    def __init__(self):
        self._tmp = tempfile.TemporaryDirectory(prefix="ipc_test_")
        self.sock_path = os.path.join(self._tmp.name, "test.sock")
        self.harness = None
        self.server = None
        self.raw_clients = []

    # -- helpers ------------------------------------------------------------

    def start_client(self):
        """Start the C harness and wait until it reports connected."""
        self.harness = ClientHarness(self.sock_path)
        res = self.harness.cmd("init")
        assert res == "ok=1", f"client init failed: {res}"
        res = self.harness.cmd("wait_state 1 9000")
        p = self.harness.parse(res)
        assert p.get("state") == "1", f"client did not connect in time: {res}"
        return self

    def client_status(self):
        """Cached status as seen by the C client."""
        res = self.harness.cmd("status")
        p = self.harness.parse(res)
        return p, self.harness.views_list(res)

    def wait_server_state(self, expected, timeout=3.0):
        """Poll server attributes until they match.

        IPC is asynchronous: the C client's send() returning ok only means the
        bytes are in the kernel buffer, not that the server has applied them
        (its select loop wakes up to ~100 ms later).  Tests must never assert
        on server state immediately after a send — they must wait for it.
        """
        deadline = time.monotonic() + timeout
        while True:
            now = {k: getattr(self.server, k) for k in expected}
            if all(abs(now[k] - v) < 0.01 for k, v in expected.items()):
                return True
            if time.monotonic() >= deadline:
                return False
            time.sleep(0.02)

    def cleanup(self):
        if self.harness:
            self.harness.close()
        for rc in self.raw_clients:
            rc.close()
        if self.server is not None:
            try:
                self.server.stop()
            except Exception:
                pass
        self._tmp.cleanup()


# --------------------------------------------------------------------------
# 1. connection + initial status (server is source of truth for views)
# --------------------------------------------------------------------------

def test_connect_and_initial_status(ctx):
    server = make_server(ctx.sock_path, seed_lcd=75)
    server.start()
    ctx.server = server

    ctx.start_client()
    p, views = ctx.client_status()

    import display_server
    assert p["brightness"] == "-1", f"expected unset brightness, got {p}"
    assert p["lcd_brightness"] == "75", f"seeded lcd brightness not seen: {p}"
    assert p["volume"] == "-1", f"expected unset volume, got {p}"
    assert p["view"] == "0", f"expected view 0, got {p}"
    # the server's registry is the source of truth — compare against it
    assert views == list(display_server.VIEWS), \
        f"views registry mismatch: {views!r}"


# --------------------------------------------------------------------------
# 2. value round-trips (C client -> server state)
# --------------------------------------------------------------------------

def test_value_roundtrip(ctx):
    server = make_server(ctx.sock_path, seed_lcd=100)
    server.start()
    ctx.server = server
    ctx.start_client()

    for cmd, attr in (("send_brightness 42", "brightness"),
                      ("send_lcd_brightness 37", "lcd_brightness"),
                      ("send_volume 55", "volume")):
        res = ctx.harness.cmd(cmd)
        assert res == "ok=1", f"{cmd} failed: {res}"

    # server-side state (direct introspection — polled: IPC is async)
    ok = ctx.wait_server_state({"brightness": 42.0,
                                "lcd_brightness": 37.0,
                                "volume": 55.0})
    assert ok, (f"server did not converge: brightness={server.brightness} "
                f"lcd={server.lcd_brightness} volume={server.volume}")

    # cross-check through a second, raw client (multi-client consistency)
    rc = RawClient(ctx.sock_path)
    ctx.raw_clients.append(rc)
    st = rc.get_status()
    assert st["brightness"] == 42.0 and st["lcd_brightness"] == 37.0 \
        and st["volume"] == 55.0, st


# --------------------------------------------------------------------------
# 3. view cycling follows the server's registry (the applet button logic)
# --------------------------------------------------------------------------

def test_view_cycle_follows_registry(ctx):
    import display_server
    server = make_server(ctx.sock_path)
    server.start()
    ctx.server = server
    ctx.start_client()

    # starting on view 0 (Dashboard), each cycle moves to the NEXT screen —
    # derive the expected labels from the registry, whatever it contains.
    # After click i (1-based) we are on view i % n.
    n_views = len(display_server.VIEWS)
    expected_labels = [display_server.VIEWS[i % n_views]
                       for i in range(1, n_views + 3)]
    for i, want_label in enumerate(expected_labels):
        res = ctx.harness.cmd("cycle_view")
        p = ctx.harness.parse(res)
        assert p.get("ok") == "1", f"cycle {i} failed: {res}"
        got_label = ClientHarness.unescape(p["label"])
        assert got_label == want_label, \
            (f"cycle {i}: expected label {want_label!r}, "
             f"got {got_label!r} ({res})")
        # the daemon's actual view must match what the applet believes
        assert server.current_view == int(p["view"]), \
            f"server view {server.current_view} != client view {p['view']}"


# --------------------------------------------------------------------------
# 4. out-of-range views clamp to the nearest registered screen (spec)
# --------------------------------------------------------------------------

def test_out_of_range_view_clamps(ctx):
    import display_server
    server = make_server(ctx.sock_path)
    server.start()
    ctx.server = server
    ctx.start_client()

    n_views = len(display_server.VIEWS)

    # above range -> clamps to the last registered screen (server is polled:
    # IPC is async)
    assert ctx.harness.cmd("send_view 99") == "ok=1"
    assert ctx.wait_server_state({"current_view": n_views - 1}), \
        f"view 99 should clamp to {n_views - 1}, got {server.current_view}"

    # below range -> clamps to the first screen
    assert ctx.harness.cmd("send_view -7") == "ok=1"
    assert ctx.wait_server_state({"current_view": 0}), \
        f"view -7 should clamp to 0, got {server.current_view}"

    # float values must not crash the server either
    assert ctx.harness.cmd("send_view 2.9") == "ok=1"
    assert ctx.wait_server_state({"current_view": 2}), \
        f"view 2.9 should become 2, got {server.current_view}"

    # cross-check through a raw client (state has settled by now)
    rc = RawClient(ctx.sock_path)
    ctx.raw_clients.append(rc)
    st = rc.get_status()
    assert st["view"] == 2 and "views" in st, st


# --------------------------------------------------------------------------
# 5. reconnect after daemon restart re-sends last values (state restore)
# --------------------------------------------------------------------------

def test_reconnect_resends_last_values(ctx):
    server1 = make_server(ctx.sock_path, seed_lcd=100)
    server1.start()
    ctx.server = server1
    ctx.start_client()

    for cmd in ("send_brightness 42", "send_lcd_brightness 37", "send_volume 55"):
        assert ctx.harness.cmd(cmd) == "ok=1", cmd

    # daemon restart: stop the old one and wait for the client to notice
    server1.stop()
    res = ctx.harness.cmd("wait_state 0 3000")
    p = ctx.harness.parse(res)
    assert p.get("state") == "0", f"client did not notice the drop: {res}"

    # bring up a fresh server on the same path (different seed on purpose);
    # the client's 5s retry backoff means reconnect takes ~5s — realistic for
    # a daemon restart, and must re-send the last values on connect.
    server2 = make_server(ctx.sock_path, seed_lcd=5)
    server2.start()
    ctx.server = server2

    res = ctx.harness.cmd("wait_state 1 9000")
    p = ctx.harness.parse(res)
    assert p.get("state") == "1", f"no reconnect: {res}"
    assert int(p["elapsed_ms"]) <= 8000, f"reconnect too slow: {res}"

    # the fresh daemon must have received the re-sent values (state restore)
    deadline = time.monotonic() + 3.0
    while time.monotonic() < deadline:
        if abs(server2.brightness - 42.0) < 0.01 \
                and abs(server2.lcd_brightness - 37.0) < 0.01 \
                and abs(server2.volume - 55.0) < 0.01:
            break
        time.sleep(0.1)
    assert abs(server2.brightness - 42.0) < 0.01, \
        f"brightness not restored after reconnect ({server2.brightness})"
    assert abs(server2.lcd_brightness - 37.0) < 0.01, \
        f"lcd brightness not restored ({server2.lcd_brightness})"
    assert abs(server2.volume - 55.0) < 0.01, \
        f"volume not restored ({server2.volume})"

    # and the client's cache reflects the NEW daemon's state (not a stale one)
    res = ctx.harness.cmd("get_status_request")
    assert res == "ok=1", res
    p, _views = ctx.client_status()
    assert p["brightness"] == "42" and p["lcd_brightness"] == "37", p


# --------------------------------------------------------------------------
# 6. legacy daemon (no 'views' field) -> applet falls back gracefully
# --------------------------------------------------------------------------

def test_legacy_daemon_fallback(ctx):
    # A tiny old-protocol server: same status fields, no views registry.
    class TinyLegacy(threading.Thread):
        def __init__(self, path):
            super().__init__(daemon=True)
            self.path = path
            self.seen_views = []      # {"type":"view","value":N} messages seen
            self.current_view = 0     # like the old daemon: two screens, 0/1
            self.stop_evt = threading.Event()
            try:
                os.unlink(path)
            except FileNotFoundError:
                pass
            self.lsnr = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            self.lsnr.bind(path)
            os.chmod(path, 0o777)
            self.lsnr.listen(4)
            self.lsnr.settimeout(0.15)

        def status(self):
            return (json.dumps({"type": "status", "brightness": -1.0,
                                "lcd_brightness": -1.0, "volume": -1.0,
                                "view": self.current_view}) + "\n").encode()

        def run(self):
            while not self.stop_evt.is_set():
                try:
                    conn, _ = self.lsnr.accept()
                except socket.timeout:
                    continue
                except OSError:
                    break
                t = threading.Thread(target=self._serve, args=(conn,), daemon=True)
                t.start()

        def _serve(self, conn):
            conn.settimeout(0.5)
            try:
                conn.sendall(self.status())
                buf = b""
                while not self.stop_evt.is_set():
                    ready, _, _ = select.select([conn], [], [], 0.3)
                    if not ready:
                        continue
                    chunk = conn.recv(4096)
                    if not chunk:
                        return
                    buf += chunk
                    while b"\n" in buf:
                        line, buf = buf.split(b"\n", 1)
                        try:
                            msg = json.loads(line.decode())
                        except (ValueError, UnicodeDecodeError):
                            continue
                        if msg.get("type") == "view":
                            # old daemon clamped to its two hardcoded screens
                            self.seen_views.append(int(msg["value"]))
                            self.current_view = max(0, min(1,
                                                           int(msg["value"])))
                        elif msg.get("type") == "get_status":
                            conn.sendall(self.status())
            except OSError:
                pass

        def stop(self):
            self.stop_evt.set()
            try:
                self.lsnr.close()
            except OSError:
                pass

    legacy = TinyLegacy(ctx.sock_path)
    legacy.start()

    ctx.harness = ClientHarness(ctx.sock_path)
    assert ctx.harness.cmd("init") == "ok=1"
    res = ctx.harness.cmd("wait_state 1 9000")
    assert ctx.harness.parse(res).get("state") == "1", res

    # no registry -> view_count must be -1 (not a bogus count)
    p, views = ctx.client_status()
    assert p["view_count"] == "-1", f"expected no registry, got {p}"
    assert views == [], f"expected empty names, got {views!r}"
    # legacy protocol carries no sdr state either
    assert p.get("sdr") == "0", f"expected no sdr state, got {p}"

    # cycling falls back to the legacy 2-view wrap and generic labels
    for i, want_label in enumerate(("View 1", "View 0", "View 1")):
        res = ctx.harness.cmd("cycle_view")
        p = ctx.harness.parse(res)
        assert p.get("ok") == "1", res
        got_label = ClientHarness.unescape(p["label"])
        assert got_label == want_label, \
            (f"legacy cycle {i}: expected {want_label!r}, "
             f"got {got_label!r} ({res})")

    legacy.stop()


# --------------------------------------------------------------------------
# 7. multi-client: changes by one client are visible to the applet client
# --------------------------------------------------------------------------

def test_multi_client_consistency(ctx):
    server = make_server(ctx.sock_path, seed_lcd=100)
    server.start()
    ctx.server = server
    ctx.start_client()

    rc = RawClient(ctx.sock_path)
    ctx.raw_clients.append(rc)

    # raw client changes state; the C client must see it on next request.
    # (Settle server state first — the two clients are separate connections,
    # so there is no ordering guarantee between them.)
    rc.send({"type": "brightness", "value": 61})
    rc.send({"type": "view", "value": 2})
    assert ctx.wait_server_state({"brightness": 61.0, "current_view": 2}), \
        dict(brightness=server.brightness, view=server.current_view)

    import display_server
    res = ctx.harness.cmd("get_status_request")
    assert res == "ok=1", res
    p, views = ctx.client_status()
    assert p["brightness"] == "61" and p["view"] == "2", p
    assert views == list(display_server.VIEWS), views

    # back the other way: C client changes state, raw client sees it
    res = ctx.harness.cmd("send_volume 73")
    assert res == "ok=1", res
    assert ctx.wait_server_state({"volume": 73.0}), server.volume
    st = rc.get_status()
    assert st["volume"] == 73.0, st


# --------------------------------------------------------------------------
# 8. malformed messages must not kill the server (or desync clients)
# --------------------------------------------------------------------------

def test_malformed_messages_do_not_kill_server(ctx):
    server = make_server(ctx.sock_path)
    server.start()
    ctx.server = server
    ctx.start_client()

    rc = RawClient(ctx.sock_path)
    ctx.raw_clients.append(rc)

    garbage = [
        b"this is not json at all\n",
        b'{"type": "brightness", "value": "abc"}\n',   # wrong type for value
        b'["a", "list"]\n',                            # not an object
        b'"just a string"\n',                          # not an object
        b'{"type": "brightness", "value": null}\n',    # explicit null
        b'{"type": "totally_unknown", "value": 1}\n',
        b'\x00\x01\x02 binary junk \xff\n',
        b'{"type": "sdr", "action": 42}\n',           # wrong action type
        b'{"type": "sdr"}\n',                          # no action at all
        b'{"type": "sdr", "action": "tune", "delta_hz": "abc"}\n',
    ]
    for g in garbage:
        rc.sock.sendall(g)
    time.sleep(0.5)

    # server thread must still be alive and answering
    st = rc.get_status()
    assert st["type"] == "status", f"server died or desynced: {st}"

    # ...and the C client is still fully functional through the same server
    res = ctx.harness.cmd("send_brightness 23")
    assert res == "ok=1", res
    res = ctx.harness.cmd("get_status_request")
    assert res == "ok=1", res
    p, _ = ctx.client_status()
    assert p["brightness"] == "23", p


# --------------------------------------------------------------------------
# 9. escaped view names round-trip through the C parser exactly
# --------------------------------------------------------------------------

def test_escaped_view_names_roundtrip(ctx):
    import display_server
    original_views = list(display_server.VIEWS)
    weird = ['Qu"ote', "Back\\slash", "Tab\there", "New\nLine"]
    try:
        display_server.VIEWS[:] = weird
        server = make_server(ctx.sock_path)
        server.start()
        ctx.server = server

        ctx.harness = ClientHarness(ctx.sock_path)
        assert ctx.harness.cmd("init") == "ok=1"
        res = ctx.harness.cmd("wait_state 1 9000")
        assert ctx.harness.parse(res).get("state") == "1", res

        _p, views = ctx.client_status()
        assert views == weird, f"name round-trip mismatch: {views!r} != {weird!r}"
    finally:
        display_server.VIEWS[:] = original_views


# --------------------------------------------------------------------------
# 10. more views than the client can store -> capped, no crash/overflow
# --------------------------------------------------------------------------

def test_view_count_capped_at_storage_limit(ctx):
    import display_server
    original_views = list(display_server.VIEWS)
    many = [f"Screen {i}" for i in range(12)]          # > LCDSTATS_MAX_VIEWS (8)
    try:
        display_server.VIEWS[:] = many
        server = make_server(ctx.sock_path)
        server.start()
        ctx.server = server

        ctx.harness = ClientHarness(ctx.sock_path)
        assert ctx.harness.cmd("init") == "ok=1"
        res = ctx.harness.cmd("wait_state 1 9000")
        assert ctx.harness.parse(res).get("state") == "1", res

        p, views = ctx.client_status()
        assert p["view_count"] == "8", \
            f"count must be capped at storage limit: {p}"
        assert len(views) == 8, views
        assert views == many[:8], views

        # cycling within the capped set must stay in bounds
        for _ in range(9):
            res = ctx.harness.cmd("cycle_view")
            p2 = ctx.harness.parse(res)
            assert p2.get("ok") == "1", res
            assert 0 <= int(p2["view"]) < 8, f"out-of-bounds view: {res}"
    finally:
        display_server.VIEWS[:] = original_views


# --------------------------------------------------------------------------
# 11. SDR tuning state is advertised in status (daemon -> applet)
# --------------------------------------------------------------------------

def test_sdr_state_in_status(ctx):
    server = make_server(ctx.sock_path)
    server.start()
    ctx.server = server
    ctx.start_client()

    # A fresh daemon has not reported SDR tuning state yet: null in the JSON,
    # sdr=0 in the C client's cache.
    p, _views = ctx.client_status()
    assert p["sdr"] == "0", f"expected no sdr state yet: {p}"

    rc = RawClient(ctx.sock_path)
    ctx.raw_clients.append(rc)
    st = rc.get_status()
    assert st.get("sdr") is None, f"expected null sdr field: {st}"

    # The daemon's render loop seeds the initial tuning state at startup.
    server.set_sdr_state(910_525_000, 25.0, 2_000_000, False)

    st = rc.get_status()
    assert st["sdr"] == {"center_hz": 910525000.0, "gain_db": 25.0,
                         "rate_sps": 2000000.0, "agc": False}, st

    res = ctx.harness.cmd("get_status_request")
    assert res == "ok=1", res
    p, _views = ctx.client_status()
    assert p["sdr"] == "1" and p["center_hz"] == "910525000" \
        and p["gain_db"] == "25" and p["rate_sps"] == "2000000" \
        and p["agc"] == "0", f"sdr state not parsed by C client: {p}"

    # A later change (e.g. after a tuning click is applied) must propagate too.
    server.set_sdr_state(910_550_000, 26.0, 3_200_000, True)
    res = ctx.harness.cmd("get_status_request")
    assert res == "ok=1", res
    p, _views = ctx.client_status()
    assert p["center_hz"] == "910550000" and p["gain_db"] == "26" \
        and p["rate_sps"] == "3200000" and p["agc"] == "1", \
        f"updated sdr state not seen: {p}"


# --------------------------------------------------------------------------
# 12. applet tuning clicks arrive at the render loop as queued events
# --------------------------------------------------------------------------

def test_sdr_tune_events_queued(ctx):
    server = make_server(ctx.sock_path)
    server.start()
    ctx.server = server
    ctx.start_client()

    # The real C client's send path (what the tuning buttons/entries call).
    assert ctx.harness.cmd("send_sdr_tune 25000") == "ok=1"
    assert ctx.harness.cmd("send_sdr_gain -1") == "ok=1"
    assert ctx.harness.cmd("send_sdr_set_freq 910750000") == "ok=1"
    assert ctx.harness.cmd("send_sdr_set_bw 3200000") == "ok=1"
    assert ctx.harness.cmd("send_sdr_agc 1") == "ok=1"

    # The server only queues — the daemon's render loop applies them.  Poll
    # until all five have landed (IPC is async), then drain and verify.
    deadline = time.monotonic() + 3.0
    while len(server._sdr_events) < 5:
        assert time.monotonic() < deadline, \
            f"events not queued yet: {server._sdr_events}"
        time.sleep(0.02)

    evs = server.drain_sdr_events()
    assert [e["action"] for e in evs] == [
        "tune", "gain", "freq", "bandwidth", "agc"], evs
    assert float(evs[0]["delta_hz"]) == 25000.0, evs
    assert float(evs[1]["delta_db"]) == -1.0, evs
    assert float(evs[2]["hz"]) == 910750000.0, evs
    assert int(float(evs[3]["rate_sps"])) == 3_200_000, evs
    assert evs[4]["on"] is True, evs
    assert server.drain_sdr_events() == [], "events must be consumed once"


# --------------------------------------------------------------------------
# Runner
# --------------------------------------------------------------------------

ALL_TESTS = [
    ("connect_and_initial_status", test_connect_and_initial_status),
    ("value_roundtrip", test_value_roundtrip),
    ("view_cycle_follows_registry", test_view_cycle_follows_registry),
    ("out_of_range_view_clamps", test_out_of_range_view_clamps),
    ("reconnect_resends_last_values", test_reconnect_resends_last_values),
    ("legacy_daemon_fallback", test_legacy_daemon_fallback),
    ("multi_client_consistency", test_multi_client_consistency),
    ("malformed_messages_do_not_kill_server",
     test_malformed_messages_do_not_kill_server),
    ("escaped_view_names_roundtrip", test_escaped_view_names_roundtrip),
    ("view_count_capped_at_storage_limit", test_view_count_capped_at_storage_limit),
    ("sdr_state_in_status", test_sdr_state_in_status),
    ("sdr_tune_events_queued", test_sdr_tune_events_queued),
]


def main(argv):
    global DC_DIR

    # --- locate + import the server module BEFORE building/running -------
    dc_dir = find_displaycontrol()
    sys.path.insert(0, dc_dir)
    import display_server  # noqa: F401 (proves it imports cleanly)
    print(f"# server under test : {dc_dir}/display_server.py")

    build_harness()
    print(f"# client under test : {PROJECT_ROOT}/src/lcdstats.c "
          f"(harness: {HARNESS_BIN})\n")

    selected = argv or [None]
    failures = 0
    for name, fn in ALL_TESTS:
        if selected[0] not in (None, "-k") and selected[0] not in name:
            continue
        print(f"RUN   {name}", flush=True)
        ctx = TestCtx()
        t0 = time.monotonic()
        try:
            fn(ctx)
            print(f"PASS  {name} ({time.monotonic() - t0:.2f}s)")
        except AssertionError as e:
            failures += 1
            print(f"FAIL  {name}: {e}")
        except Exception as e:  # noqa: BLE001 — report any crash as failure
            import traceback
            failures += 1
            print(f"ERROR {name}: {type(e).__name__}: {e}")
            if os.environ.get("IPC_TEST_DEBUG"):
                traceback.print_exc()
        finally:
            ctx.cleanup()

    print(f"\n{'=' * 50}\n{len(ALL_TESTS) - failures}/{len(ALL_TESTS)} passed, "
          f"{failures} failed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
