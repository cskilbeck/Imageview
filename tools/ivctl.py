#!/usr/bin/env python3
"""
ivctl - drive a running ImageView through its test automation pipe.

The app must be built with IMAGEVIEW_AUTOMATION=ON (the default) and started
with the IMAGEVIEW_AUTOMATION environment variable set - `ivctl launch` does
that, and also points the app at a separate settings registry key so tests
never touch your real settings or your normal ImageView window.

Usage:
    ivctl.py launch [--release | --exe PATH] [--fresh] [--startup-defaults] [-- app args...]
    ivctl.py kill
    ivctl.py batch [FILE]          # one command per line (shell quoting), '-' or no FILE = stdin
    ivctl.py <command> [args...]   # any automation command, e.g.
    ivctl.py help
    ivctl.py state
    ivctl.py load "E:/pics/cat.png"
    ivctl.py wait_idle 5000
    ivctl.py screenshot out.png

Global options (before the command):
    --name NAME      talk to / launch an instance with a named pipe (default: unnamed)
    --raw            print the raw JSON line instead of pretty JSON
    --timeout SEC    pipe connect timeout (default 5)

Exit code is 0 if the response had "ok": true, else 1.
"""

import contextlib
import json
import os
import shlex
import subprocess
import sys
import time
import winreg

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PIPE_BASE = r"\\.\pipe\imageview-automation"
SETTINGS_KEY_BASE = r"Software\ImageView-Automation"


def pipe_name(name):
    return PIPE_BASE + ("-" + name if name else "")


def settings_key(name):
    return SETTINGS_KEY_BASE + ("-" + name if name else "")


class Connection:
    def __init__(self, name=None, timeout=5.0):
        path = pipe_name(name)
        deadline = time.monotonic() + timeout
        last_error = None
        while True:
            try:
                self.f = open(path, "r+b", buffering=0)
                return
            except OSError as e:  # not there yet, or busy with another client
                last_error = e
                if time.monotonic() > deadline:
                    raise ConnectionError(f"can't connect to {path}: {last_error}") from None
                time.sleep(0.05)

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, tb):
        self.close()
        return False

    def request(self, *args):
        parts = []
        for a in args:
            s = str(a)
            if any(ch in s for ch in ("\t", "\r", "\n")):
                raise ValueError(f"argument contains control delimiter (tab/CR/LF): {s!r}")
            parts.append(s)
        line = "\t".join(parts) + "\n"
        self.f.write(line.encode("utf-8"))
        data = b""
        while not data.endswith(b"\n"):
            chunk = self.f.read(65536)
            if not chunk:
                raise ConnectionError("pipe closed")
            data += chunk
        return json.loads(data.decode("utf-8"))

    def close(self):
        try:
            self.f.close()
        except OSError:
            pass


def try_ping(name, timeout=0.2):
    try:
        c = Connection(name, timeout)
    except ConnectionError:
        return None
    try:
        return c.request("ping")
    finally:
        c.close()


def delete_key_tree(root, path):
    try:
        with winreg.OpenKey(root, path, 0, winreg.KEY_ALL_ACCESS) as k:
            while True:
                try:
                    sub = winreg.EnumKey(k, 0)
                except OSError:
                    break
                delete_key_tree(root, path + "\\" + sub)
        winreg.DeleteKey(root, path)
    except FileNotFoundError:
        pass


def set_settings(name, values):
    with winreg.CreateKeyEx(winreg.HKEY_CURRENT_USER, settings_key(name), 0, winreg.KEY_WRITE) as k:
        for n, v in values.items():
            winreg.SetValueEx(k, n, 0, winreg.REG_SZ, v)


def exe_path(release):
    return os.path.join(REPO, "build", "x64-Release" if release else "x64-Debug", "imageview.exe")


def cmd_launch(name, argv):
    release = False
    exe_override = None
    fresh = False
    startup_defaults = False
    app_args = []
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == "--release":
            release = True
        elif a == "--debug":
            release = False
        elif a == "--exe":
            i += 1
            if i >= len(argv):
                print(json.dumps({"ok": False, "error": "--exe requires a path argument"}))
                return 2
            exe_override = os.path.abspath(argv[i])
        elif a == "--fresh":
            fresh = True
        elif a == "--startup-defaults":
            startup_defaults = True
        elif a == "--":
            app_args = argv[i + 1:]
            break
        else:
            app_args = argv[i:]
            break
        i += 1

    existing = try_ping(name)
    if existing:
        print(json.dumps({"ok": False, "error": "an automation instance is already running", "instance": existing}))
        return 1

    exe = exe_override or exe_path(release)
    if not os.path.exists(exe):
        print(json.dumps({"ok": False, "error": f"{exe} not found - run build.cmd"}))
        return 1

    if fresh:
        delete_key_tree(winreg.HKEY_CURRENT_USER, settings_key(name))
    if not startup_defaults:
        # deterministic startup: don't paste the clipboard or reopen the last file
        set_settings(name, {"auto_paste": "false", "reload_last_file": "false"})

    env = dict(os.environ)
    env["IMAGEVIEW_AUTOMATION"] = name if name else "1"
    env["IMAGEVIEW_SETTINGS_KEY"] = settings_key(name)

    flags = subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP
    proc = subprocess.Popen([exe] + app_args, env=env, creationflags=flags, close_fds=True,
                            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                            cwd=REPO)

    deadline = time.monotonic() + 20
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            print(json.dumps({"ok": False, "error": f"app exited during startup (exit code {proc.returncode})"}))
            return 1
        r = try_ping(name, 0.2)
        if r and r.get("ok"):
            r["exe"] = exe
            print(json.dumps(r, indent=2))
            return 0
        time.sleep(0.1)
    print(json.dumps({"ok": False, "error": "timed out waiting for automation pipe", "pid": proc.pid}))
    return 1


def pid_alive(pid):
    out = subprocess.run(["tasklist", "/FI", f"PID eq {pid}", "/NH"], capture_output=True, text=True).stdout
    return str(pid) in out


def cmd_kill(name):
    r = try_ping(name, 1.0)
    if not r:
        print(json.dumps({"ok": True, "note": "no instance running"}))
        return 0
    pid = r["pid"]
    try:
        c = Connection(name, 1.0)
        c.request("quit")
        c.close()
    except (ConnectionError, OSError):
        pass
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        if not pid_alive(pid):
            print(json.dumps({"ok": True, "pid": pid, "exited": "clean"}))
            return 0
        time.sleep(0.1)
    subprocess.run(["taskkill", "/F", "/PID", str(pid)], capture_output=True)
    print(json.dumps({"ok": True, "pid": pid, "exited": "killed (did not exit within 10s)"}))
    return 0


def print_response(r, raw):
    print(json.dumps(r) if raw else json.dumps(r, indent=2, ensure_ascii=False))


def split_batch_line(line):
    tokens = shlex.split(line, posix=False)
    unquoted = []
    for tok in tokens:
        if len(tok) >= 2 and tok[0] == tok[-1] and tok[0] in ('"', "'"):
            unquoted.append(tok[1:-1])
        else:
            unquoted.append(tok)
    return unquoted


def cmd_batch(name, path, raw, timeout):
    src_ctx = contextlib.nullcontext(sys.stdin) if path in (None, "-") else open(path, encoding="utf-8")
    rc = 0
    try:
        with src_ctx as src, Connection(name, timeout) as c:
            for line in src:
                line = line.strip()
                if not line or line.startswith("#"):
                    continue
                args = split_batch_line(line)
                r = c.request(*args)
                print(f"> {line}")
                print_response(r, raw)
                if not r.get("ok"):
                    rc = 1
                    break
    except (ConnectionError, ValueError, OSError) as e:
        print(json.dumps({"ok": False, "error": str(e)}))
        return 1
    return rc


def main(argv):
    name = os.environ.get("IVCTL_NAME") or None
    raw = False
    timeout = 5.0
    while argv and argv[0].startswith("--"):
        opt = argv.pop(0)
        if opt == "--name":
            if not argv:
                print("--name requires a value", file=sys.stderr)
                return 2
            name = argv.pop(0)
        elif opt == "--raw":
            raw = True
        elif opt == "--timeout":
            if not argv:
                print("--timeout requires a value", file=sys.stderr)
                return 2
            try:
                timeout = float(argv.pop(0))
            except ValueError:
                print("--timeout must be a number", file=sys.stderr)
                return 2
        else:
            print(f"unknown option {opt}", file=sys.stderr)
            return 2
    if not argv:
        print(__doc__)
        return 2

    cmd, rest = argv[0], argv[1:]
    if cmd == "launch":
        return cmd_launch(name, rest)
    if cmd == "kill":
        return cmd_kill(name)
    if cmd == "batch":
        return cmd_batch(name, rest[0] if rest else None, raw, timeout)

    try:
        with Connection(name, timeout) as c:
            r = c.request(cmd, *rest)
    except (ConnectionError, ValueError, OSError) as e:
        print(json.dumps({"ok": False, "error": str(e)}))
        return 1
    print_response(r, raw)
    return 0 if r.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
