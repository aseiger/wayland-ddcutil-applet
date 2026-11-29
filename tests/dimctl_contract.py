#!/usr/bin/env python3
"""
dimctl_contract.py - pin the socket protocol between the plugin and dimctl.

Why this exists: bar_applet talks to the overlay daemon over a unix socket with
bare command words ("level", "hide", "off", "status"). Nothing links those
strings, so renaming one on either side fails silently -- the worst kind of
regression, because the brightness bar still moves and only the dim region
below the panel's floor quietly stops working (or re-pays a daemon spawn every
time it is entered).

Two checks:

  1. static   every command word the client sends is one the daemon handles
  2. dynamic  a private daemon instance actually behaves as documented:
              hide parks (surfaces gone, process alive), and a later "level"
              re-shows without a respawn

The dynamic run uses its own XDG_RUNTIME_DIR so it never touches the live
socket, and only ever sets a near-transparent level, so nothing visibly dims.

Usage:  python3 tests/dimctl_contract.py [-v]
"""

import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DAEMON_SRC = os.path.join(ROOT, "dimctl", "dimctl.c")
CLIENT_SRC = os.path.join(ROOT, "src", "dimctl_client.c")
DAEMON_BIN = os.path.join(ROOT, "dimctl", "dimctl")

fails = []
verbose = "-v" in sys.argv


def check(ok, msg):
    if ok:
        if verbose:
            print(f"  ok    {msg}")
    else:
        fails.append(msg)
        print(f"  FAIL  {msg}")


# --------------------------------------------------------------------------
# 1. static: client commands must all be handled by the daemon
# --------------------------------------------------------------------------

def client_commands():
    """Command words src/dimctl_client.c sends."""
    src = open(CLIENT_SRC).read()
    cmds = set(re.findall(r'xchg\(\s*"([a-z]+)"', src))
    # "level ..." is built with snprintf, so it does not appear as a bare word
    if re.search(r'"level %', src):
        cmds.add("level")
    return cmds


def daemon_commands():
    """Command words dimctl.c dispatches."""
    src = open(DAEMON_SRC).read()
    cmds = set(re.findall(r'!strcmp\(line,\s*"([a-z]+)"\)', src))
    cmds |= set(re.findall(r'!strncmp\(line,\s*"([a-z]+)\s', src))
    return cmds


def static_check():
    sent = client_commands()
    handled = daemon_commands()

    check(sent, f"client sends commands: {sorted(sent)}")
    check(handled, f"daemon handles commands: {sorted(handled)}")
    missing = sent - handled
    check(not missing,
          f"every command the client sends is handled by the daemon"
          f"{'' if not missing else f' (missing: {sorted(missing)})'}")

    # the applet depends on these specific words; renaming them is a protocol
    # change even if both sides stay internally consistent
    for word in ("level", "hide", "off", "status"):
        check(word in sent and word in handled, f"protocol word '{word}' present on both sides")


# --------------------------------------------------------------------------
# 2. dynamic: private daemon behaves as documented
# --------------------------------------------------------------------------

def send(sock_path, cmd, timeout=3.0):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    s.connect(sock_path)
    s.sendall((cmd + "\n").encode())
    buf = b""
    try:
        while not buf.endswith(b"\n"):
            chunk = s.recv(256)
            if not chunk:
                break
            buf += chunk
    except socket.timeout:
        pass
    s.close()
    return buf.decode(errors="replace").strip()


def wait_socket(path, timeout=5.0):
    end = time.time() + timeout
    while time.time() < end:
        if os.path.exists(path):
            return True
        time.sleep(0.05)
    return False


def dynamic_check():
    if not os.path.exists(DAEMON_BIN):
        subprocess.run(["make", "-C", os.path.join(ROOT, "dimctl")],
                       check=True, stdout=subprocess.DEVNULL)

    # A private XDG_RUNTIME_DIR keeps this instance off the live socket. It also
    # hides the Wayland socket, which libwayland looks up as $XDG_RUNTIME_DIR/
    # $WAYLAND_DISPLAY -- so link it back in.
    real_rt = os.environ.get("XDG_RUNTIME_DIR", "/run/user/%d" % os.getuid())
    display = os.environ.get("WAYLAND_DISPLAY")
    if not display or not os.path.exists(os.path.join(real_rt, display)):
        print("  skip  dynamic check needs a running Wayland session"
              f" (WAYLAND_DISPLAY={display!r})")
        return

    rt = tempfile.mkdtemp(prefix="dimctl-contract-")
    os.symlink(os.path.join(real_rt, display), os.path.join(rt, display))
    env = dict(os.environ, XDG_RUNTIME_DIR=rt)
    sock = os.path.join(rt, "dimctl.sock")

    # level 1.0 by default -> alpha 0 -> fully transparent, nothing on screen
    proc = subprocess.Popen([DAEMON_BIN, "--daemon"], env=env,
                            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    try:
        bound = wait_socket(sock)
        check(bound, "private daemon comes up and binds its socket")
        if not bound:
            err = proc.stderr.read(400).decode(errors="replace").strip()
            print(f"        daemon said: {err or '(nothing), exit ' + str(proc.poll())}")
            return

        st = send(sock, "status")
        check(st.startswith("level"), f"status answers with a level ('{st}')")

        # near-transparent: 1 - 0.999 rounds to alpha 0, so no visible flash
        r = send(sock, "level 0.999")
        check(r.startswith("ok"), f"'level' accepted ('{r}')")
        st = send(sock, "status")
        check("overlays" in st and "parked" not in st and
              int(re.search(r"overlays (\d+)", st).group(1)) >= 1,
              f"level shows a surface ('{st}')")

        # the selftest reads this to spot a daemon that inherited a stale
        # DIMCTL_OVERSCAN from a long-finished shell session
        m = re.search(r"overscan (\d+)", st)
        want = int(os.environ.get("DIMCTL_OVERSCAN", "96"))
        check(m is not None and int(m.group(1)) == want,
              f"status reports its effective overscan ({want}) ('{st}')")

        r = send(sock, "hide")
        check("hidden" in r, f"'hide' parks the overlay ('{r}')")
        st = send(sock, "status")
        check("(parked)" in st and
              int(re.search(r"overlays (\d+)", st).group(1)) == 0,
              f"status reports parked with no surfaces ('{st}')")
        check(proc.poll() is None, "daemon stays alive while parked (this is the whole point)")

        r = send(sock, "level 0.999")
        st = send(sock, "status")
        check(r.startswith("ok") and
              int(re.search(r"overlays (\d+)", st).group(1)) >= 1,
              f"a later 'level' re-shows without a respawn ('{st}')")

        r = send(sock, "off")
        deadline = time.time() + 3
        while proc.poll() is None and time.time() < deadline:
            time.sleep(0.05)
        check("off" in r and proc.returncode is not None,
              f"'off' tears the daemon down ('{r}')")
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
        for f in (sock, os.path.join(rt, "dimctl.pid"), display):
            try:
                os.unlink(os.path.join(rt, f)) if f != display else os.unlink(os.path.join(rt, f))
            except OSError:
                pass
        shutil.rmtree(rt, ignore_errors=True)


def main():
    print("dimctl socket protocol contract")
    static_check()
    dynamic_check()
    print("=" * 50)
    if fails:
        print(f"{len(fails)} failure(s)")
        return 1
    print("protocol contract holds")
    return 0


if __name__ == "__main__":
    sys.exit(main())
