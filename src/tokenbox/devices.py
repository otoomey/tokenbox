"""Known display registry and per-display tool assignments.

Known displays (auto-learned over USB/BLE) live in ~/.cache/tokenbox/devices.json.
User tool assignments live in ~/.config/tokenbox/displays.json so a single
`tokenbox run` service can drive multiple displays simultaneously — each either
showing all swipeable tools or pinned to specific tool(s) in a chosen order.
"""

from __future__ import annotations

import json
import os
import time
from pathlib import Path

from . import collect

CONFIG_DIR = Path(os.environ.get("XDG_CONFIG_HOME", Path.home() / ".config")) / "tokenbox"
DISPLAYS_FILE = CONFIG_DIR / "displays.json"
DEVICES_FILE = collect.CACHE_DIR / "devices.json"
LEGACY_BLE_FILE = collect.CACHE_DIR / "ble_name"

VALID_TOOLS = ("claude", "codex", "antigravity", "opencode")
TOOL_ALIASES = {
    "claude": "claude",
    "claude-code": "claude",
    "claudecode": "claude",
    "cc": "claude",
    "codex": "codex",
    "openai": "codex",
    "antigravity": "antigravity",
    "anti-gravity": "antigravity",
    "agy": "antigravity",
    "ag": "antigravity",
    "opencode": "opencode",
}


def parse_tool_spec(spec: str) -> list[str] | None:
    """Parse a comma-separated tool spec. Returns None for 'all'/'*' (unrestricted)."""
    raw = [s.strip().lower() for s in spec.split(",") if s.strip()]
    if not raw or raw in (["all"], ["*"], ["default"]):
        return None
    out: list[str] = []
    for item in raw:
        tid = TOOL_ALIASES.get(item)
        if not tid:
            valid = ", ".join(VALID_TOOLS)
            raise ValueError(f"unknown tool {item!r} (valid: {valid}, or 'all')")
        if tid not in out:
            out.append(tid)
    return out


def _read_json(path: Path) -> dict:
    try:
        d = json.loads(path.read_text())
        return d if isinstance(d, dict) else {}
    except (OSError, ValueError):
        return {}


def _write_json(path: Path, data: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n")
    os.replace(tmp, path)


def load_devices() -> dict[str, dict]:
    """Return known devices keyed by canonical ID (BLE name when known, else USB serial)."""
    devs = _read_json(DEVICES_FILE)
    try:
        legacy = LEGACY_BLE_FILE.read_text().strip()
    except OSError:
        legacy = ""
    if legacy and legacy not in devs:
        devs[legacy] = {"ble": legacy}
    return devs


def remember_device(
    *,
    ble_name: str | None = None,
    serial: str | None = None,
    port: str | None = None,
    transport: str | None = None,
    fw: int | None = None,
    bat: int | None = None,
    vbus: int | None = None,
) -> tuple[str | None, bool]:
    """Upsert a device in devices.json. Returns (canonical_id, is_new_ble)."""
    devs = load_devices()
    serial_norm = serial.upper() if serial else None
    key = ble_name or serial_norm
    if not key:
        return None, False

    # Merge any earlier serial-only entry once the device tells us its BLE name.
    entry: dict = {}
    if ble_name and serial_norm and serial_norm in devs and serial_norm != ble_name:
        entry.update(devs.pop(serial_norm))
    if key in devs:
        entry.update(devs[key])

    is_new_ble = bool(ble_name and entry.get("ble") != ble_name)
    if ble_name:
        entry["ble"] = ble_name
    if serial_norm:
        entry["serial"] = serial_norm
    if port is not None:
        entry["port"] = port
    if transport is not None:
        entry["transport"] = transport
    if fw is not None:
        entry["fw"] = fw
    if bat is not None:
        entry["bat"] = bat
    if vbus is not None:
        entry["vbus"] = vbus
    entry["last_seen"] = int(time.time())
    devs[key] = entry
    _write_json(DEVICES_FILE, devs)
    return key, is_new_ble


def serial_to_ble() -> dict[str, str]:
    """Map uppercase USB serial -> remembered BLE name."""
    out: dict[str, str] = {}
    for entry in load_devices().values():
        s = (entry.get("serial") or "").upper()
        b = entry.get("ble") or ""
        if s and b:
            out[s] = b
    return out


def known_ble_names() -> list[str]:
    names: list[str] = []
    for key, entry in load_devices().items():
        b = entry.get("ble") or (key if key.startswith("tokenbox-") else "")
        if b and b not in names:
            names.append(b)
    return names


def load_assignments() -> dict[str, list[str]]:
    raw = _read_json(DISPLAYS_FILE)
    out: dict[str, list[str]] = {}
    for k, v in raw.items():
        if isinstance(v, str):
            try:
                parsed = parse_tool_spec(v)
            except ValueError:
                continue
            if parsed:
                out[k] = parsed
        elif isinstance(v, list):
            cleaned = [TOOL_ALIASES[str(x).lower()] for x in v if str(x).lower() in TOOL_ALIASES]
            if cleaned:
                out[k] = cleaned
    return out


def assignments_mtime() -> float:
    try:
        return DISPLAYS_FILE.stat().st_mtime
    except OSError:
        return 0.0


def resolve_device_key(target: str) -> str:
    """Resolve a user-supplied device name/suffix/serial against known devices."""
    t = target.strip().lower()
    devs = load_devices()
    exact = []
    partial = []
    for key, entry in devs.items():
        ble = (entry.get("ble") or "").lower()
        ser = (entry.get("serial") or "").lower()
        cand = {key.lower(), ble, ser}
        if t in cand:
            exact.append(key)
        elif (ble and ble.endswith(f"-{t}")) or (ser and ser.replace(":", "").endswith(t.replace(":", ""))):
            partial.append(key)
    if len(exact) == 1:
        return exact[0]
    if len(partial) == 1:
        return partial[0]
    if len(partial) > 1:
        raise ValueError(f"ambiguous device {target!r}: matches {', '.join(partial)}")
    return target.strip()


def set_assignment(target: str, tool_ids: list[str] | None) -> tuple[str, list[str] | None]:
    """Assign tools to a display (or clear assignment when tool_ids is None)."""
    key = resolve_device_key(target)
    data = _read_json(DISPLAYS_FILE)
    # Remove any case-variant or alias of the same known device
    devs = load_devices()
    entry = devs.get(key) or {}
    aliases = {key.lower()}
    if entry.get("ble"):
        aliases.add(entry["ble"].lower())
    if entry.get("serial"):
        aliases.add(entry["serial"].lower())
    for k in list(data.keys()):
        if k.lower() in aliases:
            del data[k]
    if tool_ids:
        data[key] = tool_ids
    _write_json(DISPLAYS_FILE, data)
    return key, tool_ids


def tools_for_device(
    assignments: dict[str, list[str]],
    *,
    ble_name: str | None = None,
    serial: str | None = None,
) -> list[str] | None:
    """Look up assigned tool list for a display by BLE name or USB serial."""
    if not assignments:
        return None
    lower_map = {k.lower(): v for k, v in assignments.items()}
    candidates = []
    if ble_name:
        candidates.append(ble_name.lower())
        if "-" in ble_name:
            candidates.append(ble_name.rsplit("-", 1)[-1].lower())
    if serial:
        candidates.append(serial.lower())
    for c in candidates:
        if c in lower_map:
            return lower_map[c]
    return None
