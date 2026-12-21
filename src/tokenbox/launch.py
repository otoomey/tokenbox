"""Open a terminal window running a coding-agent CLI (triggered by shaking the display)."""

from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import sys
import time

COMMANDS = {"claude": "claude", "codex": "codex", "antigravity": "agy", "opencode": "opencode"}
NAMES = {"claude": "Claude Code", "codex": "Codex", "antigravity": "Antigravity", "opencode": "OpenCode"}


def _session_env() -> dict:
    """Our env plus the graphical session vars from the systemd user manager.

    The service may have started before the desktop exported DISPLAY etc., so
    read them fresh at launch time.
    """
    env = dict(os.environ)
    if sys.platform == "darwin":
        return env
    try:
        out = subprocess.run(["systemctl", "--user", "show-environment"], capture_output=True, text=True, timeout=3).stdout
        for line in out.splitlines():
            k, _, v = line.partition("=")
            if k in ("DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "DBUS_SESSION_BUS_ADDRESS", "XDG_RUNTIME_DIR", "PATH"):
                env[k] = v
    except Exception:
        pass
    return env


def _terminal_argv(cmd: str, workdir: str, terminal: str | None) -> list[str]:
    if terminal:  # user template, e.g. "kitty --directory {cwd} {cmd}"
        return [a.format(cmd=cmd, cwd=workdir) for a in terminal.split()]
    if shutil.which("ghostty"):
        return ["ghostty", f"--working-directory={workdir}", "-e", cmd]
    if shutil.which("gnome-terminal"):
        return ["gnome-terminal", f"--working-directory={workdir}", "--", cmd]
    if shutil.which("x-terminal-emulator"):
        return ["x-terminal-emulator", "-e", cmd]
    raise RuntimeError("no terminal emulator found")


def _launch_macos(cmd: str, workdir: str) -> None:
    """A new window in Ghostty if installed, otherwise in Terminal.

    macOS asks once to let tokenbox control the terminal app.
    """
    # Paths are passed as script arguments so they need no AppleScript quoting.
    ghostty = """on run argv
  tell application "Ghostty"
    set cfg to new surface configuration
    set command of cfg to item 1 of argv
    set initial working directory of cfg to item 2 of argv
    new window with configuration cfg
    activate
  end tell
end run"""
    terminal = """on run argv
  tell application "Terminal"
    do script item 1 of argv
    activate
  end tell
end run"""
    if any(os.path.isdir(os.path.expanduser(f"{d}/Ghostty.app")) for d in ("/Applications", "~/Applications")):
        args = [ghostty, shlex.quote(cmd), workdir]
    else:
        args = [terminal, f"cd {shlex.quote(workdir)} && exec {shlex.quote(cmd)}"]
    # Long timeout: the first launch waits for the user to answer the permission prompt.
    r = subprocess.run(["osascript", "-e", *args], capture_output=True, text=True, timeout=60)
    if r.returncode != 0:
        raise RuntimeError(r.stderr.strip() or "osascript failed")


class Launcher:
    def __init__(self, workdir: str | None = None, terminal: str | None = None, cooldown: float = 4.0):
        self.workdir = os.path.expanduser(workdir or "~")
        self.terminal = terminal
        self.cooldown = cooldown
        self.last = 0.0

    def launch(self, tool: str) -> str:
        """Start the terminal; returns a short status message for the display."""
        if time.time() - self.last < self.cooldown:
            return ""
        self.last = time.time()
        tool = tool if tool in COMMANDS else "claude"
        if tool == "antigravity" and sys.platform == "darwin":
            if any(os.path.isdir(os.path.expanduser(f"{d}/Antigravity.app")) for d in ("/Applications", "~/Applications")):
                subprocess.run(["open", "-a", "Antigravity"], check=True, timeout=10)
                return f"opening {NAMES[tool]}"
        env = _session_env()
        cmd = shutil.which(COMMANDS[tool], path=env.get("PATH"))
        if not cmd:
            return f"{COMMANDS[tool]} not found"
        if sys.platform == "darwin" and not self.terminal:
            _launch_macos(cmd, self.workdir)
            return f"opening {NAMES[tool]}"
        # Fast path: ask the already-running Ghostty to open a window (no
        # cold start; the window belongs to Ghostty, not to this service).
        if not self.terminal and shutil.which("ghostty"):
            try:
                r = subprocess.run(["ghostty", "+new-window", f"--working-directory={self.workdir}", "-e", cmd],
                                   cwd=self.workdir, env=env, stdin=subprocess.DEVNULL, capture_output=True, timeout=5)
                if r.returncode == 0:
                    return f"opening {NAMES[tool]}"
            except subprocess.TimeoutExpired:
                pass
        argv = _terminal_argv(cmd, self.workdir, self.terminal)
        # Own scope unit: otherwise the window lives in tokenbox.service's
        # cgroup and a service restart would kill the session.
        if shutil.which("systemd-run"):
            argv = ["systemd-run", "--user", "--scope", "--quiet", "--collect", f"--unit=tokenbox-{tool}-{int(time.time())}", *argv]
        subprocess.Popen(argv, cwd=self.workdir, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL, start_new_session=True)
        return f"opening {NAMES[tool]}"
