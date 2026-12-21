"""Install tokenbox to start at login and wait for the display.

A systemd user service on Linux, a launchd agent on macOS.
"""

from __future__ import annotations

import grp
import os
import plistlib
import shlex
import shutil
import subprocess
import sys
import time
from pathlib import Path

UNIT = "tokenbox.service"
UNIT_PATH = Path(os.environ.get("XDG_CONFIG_HOME", Path.home() / ".config")) / "systemd" / "user" / UNIT

TEMPLATE = """[Unit]
Description=tokenbox: stream AI coding-tool usage to the AMOLED display

[Service]
ExecStart={exec_start}
Restart=always
RestartSec=5

[Install]
WantedBy=default.target
"""

LABEL = "com.github.otoomey.tokenbox"
PLIST_PATH = Path.home() / "Library" / "LaunchAgents" / f"{LABEL}.plist"
LOG_PATH = Path.home() / "Library" / "Logs" / "tokenbox.log"
# launchd starts agents with a bare environment; carry these over from the installing shell.
KEEP_ENV = ("PATH", "CLAUDE_CONFIG_DIR", "CODEX_HOME", "ANTIGRAVITY_HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME")


def _executable() -> str:
    # Keep symlinks as-is: `uv tool install` puts a stable link in ~/.local/bin.
    exe = Path(sys.argv[0])
    if exe.name == "tokenbox" and exe.exists():
        return str(exe.absolute())
    found = shutil.which("tokenbox")
    if not found:
        sys.exit("cannot find the tokenbox executable; install with `uv tool install` or run via `uv run tokenbox`")
    return found


def _systemctl(*args: str) -> None:
    subprocess.run(["systemctl", "--user", *args], check=True)


def _check_dialout() -> None:
    try:
        members = grp.getgrnam("dialout").gr_mem
    except KeyError:
        return
    user = os.environ.get("USER", "")
    if user and user not in members and os.getgid() != grp.getgrnam("dialout").gr_gid:
        print(f"warning: {user} is not in the dialout group; the service cannot open the display's serial port.\n"
              f"  sudo usermod -aG dialout {user}   (then reboot)", file=sys.stderr)


def _install_launchd(run_args: list[str]) -> None:
    argv = [_executable(), "run", *run_args]
    PLIST_PATH.parent.mkdir(parents=True, exist_ok=True)
    LOG_PATH.parent.mkdir(parents=True, exist_ok=True)
    PLIST_PATH.write_bytes(plistlib.dumps({
        "Label": LABEL,
        "ProgramArguments": argv,
        "EnvironmentVariables": {k: os.environ[k] for k in KEEP_ENV if k in os.environ},
        "RunAtLoad": True,
        "KeepAlive": True,
        "ThrottleInterval": 5,
        "StandardOutPath": str(LOG_PATH),
        "StandardErrorPath": str(LOG_PATH),
    }))
    domain = f"gui/{os.getuid()}"
    subprocess.run(["launchctl", "bootout", f"{domain}/{LABEL}"], capture_output=True)
    # bootout returns before the old job is gone, so bootstrap may need a moment.
    for attempt in range(10):
        r = subprocess.run(["launchctl", "bootstrap", domain, str(PLIST_PATH)], capture_output=True, text=True)
        if r.returncode == 0:
            break
        time.sleep(0.5)
    else:
        sys.exit(f"launchctl bootstrap failed: {r.stderr.strip()}")
    print(f"installed {PLIST_PATH}\n  command: {shlex.join(argv)}\n  logs: tail -f {LOG_PATH}")


def install(run_args: list[str]) -> None:
    if sys.platform == "darwin":
        return _install_launchd(run_args)
    exec_start = shlex.join([_executable(), "run", *run_args])
    UNIT_PATH.parent.mkdir(parents=True, exist_ok=True)
    UNIT_PATH.write_text(TEMPLATE.format(exec_start=exec_start))
    _systemctl("daemon-reload")
    _systemctl("enable", UNIT)
    _systemctl("restart", UNIT)
    _check_dialout()
    print(f"installed {UNIT_PATH}\n  ExecStart={exec_start}\n  logs: journalctl --user -u tokenbox -f")


def uninstall() -> None:
    if sys.platform == "darwin":
        subprocess.run(["launchctl", "bootout", f"gui/{os.getuid()}/{LABEL}"], capture_output=True)
        PLIST_PATH.unlink(missing_ok=True)
        print(f"removed {PLIST_PATH}")
        return
    subprocess.run(["systemctl", "--user", "disable", "--now", UNIT])
    if UNIT_PATH.exists():
        UNIT_PATH.unlink()
    _systemctl("daemon-reload")
    print(f"removed {UNIT_PATH}")
