"""tokenbox: push AI coding-tool usage to AMOLED displays over USB or Bluetooth.

  tokenbox run          poll local usage and stream it to all connected displays (default)
  tokenbox devices      list known/connected displays and their assigned tools
  tokenbox assign       pin a display to specific tool(s) (e.g. claude, codex, antigravity, all)
  tokenbox dump         print one snapshot as JSON (no device needed)
  tokenbox statusline   Claude Code statusLine command; saves rate limits for the display
  tokenbox service      start at login (systemd or launchd)
  tokenbox update       install the newest release now
  tokenbox firmware     flash connected display(s) with firmware over USB/BLE
"""

from __future__ import annotations

import argparse
import json
import os
import queue
import sys
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path

from . import ble, collect, devices, ota
from . import update
from .update import Updater

ESPRESSIF_VID = 0x303A


def find_ports(serial_number: str | None = None) -> list[tuple[str, str | None]]:
    """All Espressif USB serial ports as (device_path, serial_number)."""
    from serial.tools import list_ports

    out: list[tuple[str, str | None]] = []
    for p in list_ports.comports():
        if p.vid != ESPRESSIF_VID:
            continue
        if serial_number and (p.serial_number or "").lower() != serial_number.lower():
            continue
        out.append((p.device, p.serial_number))
    return out


def find_port(serial_number: str | None = None) -> str | None:
    """First Espressif USB serial port, or the one with this USB serial number (the chip's MAC)."""
    ports = find_ports(serial_number)
    return ports[0][0] if ports else None


def open_port(dev: str):
    import serial

    # The ESP32-S3 USB-Serial/JTAG resets the chip whenever RTS is high while
    # DTR is low. The kernel raises both on open, and pyserial then applies
    # DTR before RTS, so lowering both would pass through exactly that state.
    # Keep DTR high and drop only RTS: (1,1) -> (1,0), never a reset.
    s = serial.Serial()
    s.port = dev
    s.baudrate = 115200
    s.timeout = 0
    s.write_timeout = 2
    s.dtr = True
    s.rts = False
    s.open()
    return s


def power_ok(dev: dict, min_battery: int) -> bool:
    return dev.get("vbus") == 1 or dev.get("bat", -1) >= min_battery


def flash_firmware(ser, image: bytes, label: str = "") -> bool:
    """Push an image; True if the display took it (it reboots). False: it stays as it was."""
    last = [-1]
    prefix = f"[{label}] " if label else ""

    def progress(done: int, total: int) -> None:
        if done * 10 // total != last[0]:
            last[0] = done * 10 // total
            print(f"{prefix}firmware: {done * 100 // total}%", file=sys.stderr)

    link_type = "Bluetooth" if isinstance(ser, ble.BleLink) else "USB"
    print(f"{prefix}flashing {len(image) // 1024} KiB of display firmware over {link_type}", file=sys.stderr)
    try:
        ota.push(ser, image, progress)
    except ota.OtaError as e:
        print(f"{prefix}firmware update failed: {e}", file=sys.stderr)
        return False
    print(f"{prefix}firmware updated; the display restarts", file=sys.stderr)
    return True


@dataclass
class DisplayConn:
    key: str
    link: object
    where: str
    transport: str  # "usb" or "ble"
    port: str | None = None
    serial: str | None = None
    ble_name: str | None = None
    buf: bytes = b""
    dev: dict = field(default_factory=dict)
    last_send: float = 0.0
    fw_tried: float = 0.0
    last_tools: list[str] | None = None
    pending_select: str | None = None


def _filter_snapshot(base_snap: dict, tool_ids: list[str] | None, select: str | None = None) -> dict:
    tools = base_snap["tools"]
    if tool_ids:
        by_id = {t["id"]: t for t in tools}
        tools = [by_id[tid] for tid in tool_ids if tid in by_id]
    payload = {
        "t": base_snap["t"],
        "v": base_snap["v"],
        "now": int(time.time()),
        "tz": base_snap["tz"],
        "tools": tools,
    }
    if select:
        payload["select"] = select
    return payload


def _start_ble_worker(
    stop_event: threading.Event,
    wanted_fn,
    ready_q: queue.Queue,
) -> threading.Thread:
    """Background BLE discovery/connect thread so Bluetooth never stalls USB displays."""

    def _worker() -> None:
        backoff: dict[str, float] = {}
        while not stop_event.is_set():
            now = time.time()
            wanted = {n for n in wanted_fn() if now >= backoff.get(n, 0.0)}
            if not wanted:
                stop_event.wait(2.0)
                continue
            try:
                found = ble.discover_names(wanted, timeout=4.0)
            except Exception as e:
                print(f"Bluetooth scan failed: {e!r}", file=sys.stderr)
                stop_event.wait(5.0)
                continue
            for name in sorted(found):
                if stop_event.is_set() or name not in wanted_fn():
                    continue
                try:
                    link = ble.BleLink(name)
                except Exception as e:
                    print(f"Bluetooth connect to {name} failed: {e!r}", file=sys.stderr)
                    backoff[name] = time.time() + 15.0
                else:
                    ready_q.put((name, link))
            stop_event.wait(3.0)

    t = threading.Thread(target=_worker, daemon=True)
    t.start()
    return t


def run(args) -> None:
    import signal

    from .launch import Launcher

    cli_tools = devices.parse_tool_spec(args.tools) if args.tools else None
    sources = collect.default_sources()
    launcher = None if args.no_launch else Launcher(args.workdir, args.terminal)
    updater = Updater(not args.no_update)
    conns: dict[str, DisplayConn] = {}
    conns_lock = threading.Lock()
    ble_ready_q: queue.Queue = queue.Queue()
    stop_event = threading.Event()

    def _close_conn(c: DisplayConn, send_bye: bool = False) -> None:
        if send_bye:
            try:
                c.link.write(b'{"t":"bye"}\n')
                c.link.flush()
            except Exception:
                pass
        try:
            c.link.close()
        except Exception:
            pass

    def stop(signum, frame):
        stop_event.set()
        with conns_lock:
            for c in list(conns.values()):
                _close_conn(c, send_bye=True)
            conns.clear()
        sys.exit(0)

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)

    def _wanted_ble() -> set[str]:
        if args.no_ble or args.port or args.serial:
            return set()
        known = set(ble.known_names())
        if not known:
            return set()
        s2b = devices.serial_to_ble()
        active_ble: set[str] = set()
        with conns_lock:
            for c in conns.values():
                if c.ble_name:
                    active_ble.add(c.ble_name)
                if c.serial and c.serial.upper() in s2b:
                    active_ble.add(s2b[c.serial.upper()])
        return known - active_ble

    if not args.no_ble and not args.port and not args.serial:
        _start_ble_worker(stop_event, _wanted_ble, ble_ready_q)

    assignments = devices.load_assignments()
    assign_mtime = devices.assignments_mtime()
    last_poll = 0.0
    last_usb_scan = 0.0
    last_fw_check = 0.0
    snap = None
    waiting_logged = False
    demo_add: dict = {}
    usb_fail_until: dict[str, float] = {}

    while True:
        updater.poll()
        if updater.updated:
            print(f"updated to {updater.updated}; restarting", file=sys.stderr)
            stop(0, None)

        now = time.time()

        # Live-reload ~/.config/tokenbox/displays.json whenever it changes.
        mt = devices.assignments_mtime()
        if mt != assign_mtime:
            assign_mtime = mt
            assignments = devices.load_assignments()
            print(f"reloaded display assignments: {assignments or 'all tools'}", file=sys.stderr)
            with conns_lock:
                for c in conns.values():
                    new_tools = devices.tools_for_device(assignments, ble_name=c.ble_name, serial=c.serial) or cli_tools
                    if new_tools != c.last_tools:
                        c.last_send = 0
                        if new_tools:
                            c.pending_select = new_tools[0]

        # 1. Discover and open all Espressif USB displays.
        if now - last_usb_scan >= 1.5:
            last_usb_scan = now
            usb_targets = [(args.port, None)] if args.port else find_ports(args.serial)
            s2b = devices.serial_to_ble()
            for port, ser_num in usb_targets:
                key = f"usb:{port}"
                if key in conns or now < usb_fail_until.get(port, 0.0):
                    continue
                try:
                    link = open_port(port)
                except Exception as e:
                    print(f"open {port} failed: {e}", file=sys.stderr)
                    usb_fail_until[port] = now + 3.0
                    continue
                known_ble = s2b.get(ser_num.upper()) if ser_num else None
                with conns_lock:
                    # USB takes over from Bluetooth if the same display was linked over BLE.
                    if known_ble and f"ble:{known_ble}" in conns:
                        old = conns.pop(f"ble:{known_ble}")
                        _close_conn(old)
                    c = DisplayConn(
                        key=key,
                        link=link,
                        where=port,
                        transport="usb",
                        port=port,
                        serial=ser_num,
                        ble_name=known_ble,
                    )
                    conns[key] = c
                if ser_num or known_ble:
                    devices.remember_device(ble_name=known_ble, serial=ser_num, port=port, transport="usb")
                suffix = f" ({known_ble})" if known_ble else f" ({ser_num})" if ser_num else ""
                print(f"connected to {port}{suffix}", file=sys.stderr)
                waiting_logged = False
                last_poll = 0

        # 2. Accept newly connected Bluetooth displays from background worker.
        while True:
            try:
                bname, blink = ble_ready_q.get_nowait()
            except queue.Empty:
                break
            bkey = f"ble:{bname}"
            s2b = devices.serial_to_ble()
            with conns_lock:
                usb_owns = any(
                    c.transport == "usb" and (c.ble_name == bname or (c.serial and s2b.get(c.serial.upper()) == bname))
                    for c in conns.values()
                )
                if usb_owns or bkey in conns:
                    try:
                        blink.close()
                    except Exception:
                        pass
                    continue
                conns[bkey] = DisplayConn(
                    key=bkey,
                    link=blink,
                    where=f"{bname} (Bluetooth)",
                    transport="ble",
                    ble_name=bname,
                )
            devices.remember_device(ble_name=bname, transport="ble")
            print(f"connected to {bname} (Bluetooth)", file=sys.stderr)
            waiting_logged = False
            last_poll = 0

        if not conns:
            if not waiting_logged:
                print("waiting for display...", file=sys.stderr)
                waiting_logged = True
            time.sleep(0.5)
            continue

        # 3. Poll local usage logs once for all connected displays.
        if now - last_poll >= args.poll:
            for s in sources:
                try:
                    s.poll()
                except Exception as e:
                    print(f"[{s.id}] poll error: {e}", file=sys.stderr)
            new = collect.snapshot(sources)
            if args.demo:
                demo_add = _demo(new, demo_add)
            changed = snap is None or {**new, "now": 0} != {**snap, "now": 0}
            snap = new
            last_poll = now
            if changed:
                for c in conns.values():
                    c.last_send = 0

        # 4. Check manual OTA firmware request (shared across displays).
        manual_ota: tuple[bytes | None, str | None] | None = None
        if now - last_fw_check >= 3:
            last_fw_check = now
            if update.REQUEST_FILE.exists():
                try:
                    req = json.loads(update.REQUEST_FILE.read_text() or "{}")
                except ValueError:
                    req = {}
                update.REQUEST_FILE.unlink(missing_ok=True)
                target_dev = req.get("device")
                print("firmware update requested", file=sys.stderr)
                try:
                    img = Path(req["file"]).read_bytes() if req.get("file") else update.latest_firmware()
                    manual_ota = (img, target_dev)
                except Exception as e:
                    print(f"firmware update failed: {e}", file=sys.stderr)

        # 5. Service each connected display.
        dropped: list[str] = []
        for key, c in list(conns.items()):
            if key in dropped:
                continue
            label = c.ble_name or c.where
            try:
                chunk = c.link.read(4096)
                if chunk:
                    c.buf += chunk
                    while b"\n" in c.buf:
                        line, c.buf = c.buf.split(b"\n", 1)
                        line = line.strip()
                        if line.startswith(b"{"):
                            try:
                                msg = json.loads(line)
                            except ValueError:
                                continue
                            b = str(msg.get("ble", ""))
                            if b.startswith("tokenbox-"):
                                is_new_on_conn = c.ble_name != b
                                c.ble_name = b
                                ble.remember(b)
                                # If this USB display just told us its BLE name, drop any duplicate BLE link.
                                if c.transport == "usb" and f"ble:{b}" in conns:
                                    with conns_lock:
                                        old = conns.pop(f"ble:{b}", None)
                                    if old:
                                        _close_conn(old)
                                    dropped.append(f"ble:{b}")
                                if is_new_on_conn:
                                    c.last_send = 0
                            if "fw" in msg and msg["fw"] != c.dev.get("fw"):
                                print(f"[{c.ble_name or c.where}] display firmware {msg['fw']}", file=sys.stderr)
                            prev_dev = dict(c.dev)
                            c.dev.update({k: msg[k] for k in ("fw", "vbus", "bat") if isinstance(msg.get(k), int)})
                            if c.dev != prev_dev or b.startswith("tokenbox-"):
                                devices.remember_device(
                                    ble_name=c.ble_name,
                                    serial=c.serial,
                                    port=c.port,
                                    transport=c.transport,
                                    fw=c.dev.get("fw"),
                                    bat=c.dev.get("bat"),
                                    vbus=c.dev.get("vbus"),
                                )
                            if args.verbose and msg.get("t") == "ack":
                                print(f"[{label}] device ack: {msg}", file=sys.stderr)
                            if msg.get("t") == "shake" and launcher:
                                try:
                                    note = launcher.launch(str(msg.get("tool", "claude")))
                                except Exception as e:
                                    note = "launch failed"
                                    print(f"[{label}] launch failed: {e}", file=sys.stderr)
                                if note:
                                    print(f"[{label}] shake -> {note}", file=sys.stderr)
                                    c.link.write(json.dumps({"t": "toast", "msg": note}).encode() + b"\n")
                            if msg.get("t") in ("hello", "req"):
                                if args.verbose:
                                    print(f"[{label}] device: {msg}", file=sys.stderr)
                                last_poll = 0
                                c.last_send = 0
                        elif args.verbose and line:
                            print(f"[{label}] device> " + line.decode(errors="replace"), file=sys.stderr)

                # OTA update check for this display
                if manual_ota and c.dev.get("fw"):
                    img, target_dev = manual_ota
                    matches = not target_dev or target_dev.lower() in {
                        (c.ble_name or "").lower(),
                        (c.serial or "").lower(),
                        (c.port or "").lower(),
                    }
                    if matches and img:
                        if c.dev["fw"] < 2:
                            print(f"[{label}] cannot update over the air: flash over USB", file=sys.stderr)
                        elif not power_ok(c.dev, 30):
                            print(f"[{label}] firmware update refused: low battery", file=sys.stderr)
                        elif flash_firmware(c.link, img, label):
                            _close_conn(c)
                            dropped.append(key)
                            continue
                elif (
                    c.dev.get("fw")
                    and updater.firmware
                    and c.dev["fw"] >= 2
                    and updater.firmware[1]["fw"] > c.dev["fw"]
                    and power_ok(c.dev, 50)
                    and now - c.fw_tried > 3600
                ):
                    c.fw_tried = now
                    tag, m = updater.firmware
                    print(f"[{label}] display firmware {c.dev['fw']} -> {m['fw']} ({tag})", file=sys.stderr)
                    try:
                        img = update.download_firmware(tag, m)
                    except Exception as e:
                        print(f"[{label}] firmware download failed: {e}", file=sys.stderr)
                    else:
                        if flash_firmware(c.link, img, label):
                            _close_conn(c)
                            dropped.append(key)
                            continue

                # Push usage snapshot tailored to this display's tool assignment
                if snap and time.time() - c.last_send >= args.interval:
                    tool_ids = devices.tools_for_device(assignments, ble_name=c.ble_name, serial=c.serial) or cli_tools
                    select = c.pending_select
                    if tool_ids != c.last_tools and tool_ids and not select:
                        select = tool_ids[0]
                    payload = _filter_snapshot(snap, tool_ids, select=select)
                    c.link.write(json.dumps(payload, separators=(",", ":")).encode() + b"\n")
                    c.last_send = time.time()
                    c.last_tools = tool_ids
                    c.pending_select = None
                    if args.verbose:
                        t = {x["id"]: x["today"]["in"] + x["today"]["out"] + x["today"]["cw"] for x in payload["tools"]}
                        print(f"[{label}] sent snapshot today={t}", file=sys.stderr)
            except Exception as e:
                print(f"[{label}] link error: {e}; reconnecting", file=sys.stderr)
                _close_conn(c)
                dropped.append(key)

        if dropped:
            with conns_lock:
                for k in dropped:
                    conns.pop(k, None)
        time.sleep(0.05)


def _demo(snap: dict, added: dict) -> dict:
    """--demo: pretend each tool is busy by adding random bursts of output tokens."""
    import random

    for t in snap["tools"]:
        if not t["ok"]:
            continue
        if random.random() < 0.4:
            added[t["id"]] = added.get(t["id"], 0) + random.choice([random.randint(50, 900), random.randint(1000, 30000)])
        for w in ("h5", "today", "d7"):
            t[w]["out"] += added.get(t["id"], 0)
    return added


def dump(args) -> None:
    tool_ids = devices.parse_tool_spec(args.tools) if args.tools else None
    sources = collect.default_sources()
    for s in sources:
        s.poll()
    print(json.dumps(collect.snapshot(sources, tool_ids=tool_ids), indent=None if args.compact else 2))


def list_devices_cmd(args) -> None:
    known = devices.load_devices()
    assignments = devices.load_assignments()
    usb_now = {(ser or "").upper(): port for port, ser in find_ports()}
    # Ensure any newly attached USB board not yet in cache still appears
    for ser, port in usb_now.items():
        if ser and not any((e.get("serial") or "").upper() == ser for e in known.values()):
            known[ser] = {"serial": ser, "port": port, "transport": "usb"}
    if not known:
        print("No tokenbox displays found yet. Plug a display in over USB-C.")
        return
    now = int(time.time())
    print(f"{'DISPLAY':<16} {'SERIAL':<19} {'LINK':<22} {'FW':<4} {'BAT':<5} {'TOOLS'}")
    for key, e in sorted(known.items()):
        ble_name = e.get("ble") or key
        ser = (e.get("serial") or "-").upper()
        if ser in usb_now:
            link = f"USB {usb_now[ser]}"
        elif e.get("last_seen") and now - int(e["last_seen"]) < 60:
            link = f"{(e.get('transport') or 'ble').upper()} (active)"
        else:
            link = "offline"
        fw = str(e.get("fw", "-"))
        bat = f"{e['bat']}%" if isinstance(e.get("bat"), int) and e["bat"] >= 0 else "-"
        assigned = devices.tools_for_device(assignments, ble_name=e.get("ble"), serial=e.get("serial"))
        tools_str = ",".join(assigned) if assigned else "all (swipeable)"
        print(f"{ble_name:<16} {ser:<19} {link:<22} {fw:<4} {bat:<5} {tools_str}")


def assign_cmd(args) -> None:
    try:
        tool_ids = devices.parse_tool_spec(args.tools)
        key, saved = devices.set_assignment(args.device, tool_ids)
    except ValueError as e:
        sys.exit(str(e))
    desc = ", ".join(saved) if saved else "all (claude, codex, antigravity, opencode)"
    print(f"{key} -> {desc}")
    print(f"saved to {devices.DISPLAYS_FILE} (running service applies it within ~1s)")


def statusline(args) -> None:
    """Claude Code statusLine command.

    Saves rate_limits from Claude Code's stdin JSON for `tokenbox run`, then
    prints a status line (or, with --passthrough CMD, the output of another
    statusline command fed the same stdin).
    """
    raw = sys.stdin.read()
    try:
        d = json.loads(raw)
    except ValueError:
        d = {}
    rl = d.get("rate_limits")
    if rl:
        collect.CACHE_DIR.mkdir(parents=True, exist_ok=True)
        tmp = collect.CLAUDE_LIMITS_FILE.with_suffix(".tmp")
        tmp.write_text(json.dumps({"rate_limits": rl, "saved_at": int(time.time())}))
        os.replace(tmp, collect.CLAUDE_LIMITS_FILE)
    if args.passthrough:
        import subprocess

        r = subprocess.run(args.passthrough, shell=True, input=raw, text=True, capture_output=True)
        sys.stdout.write(r.stdout)
        return
    model = (d.get("model") or {}).get("display_name", "")
    parts = [model] if model else []
    for key, label in (("five_hour", "5h"), ("seven_day", "7d")):
        w = (rl or {}).get(key)
        if w and w.get("used_percentage") is not None:
            parts.append(f"{label} {w['used_percentage']:.0f}%")
    print(" · ".join(parts))


def main() -> None:
    ap = argparse.ArgumentParser(prog="tokenbox", description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd")
    r = sub.add_parser("run", help="stream usage to all connected displays")
    r.add_argument("--port", help="restrict to one serial port (default: all connected USB + BLE displays)")
    r.add_argument("--serial", help="restrict to the Espressif device with this USB serial number (e.g. its MAC)")
    r.add_argument("--tools", help="default comma-separated tools (e.g. claude,codex,antigravity or codex)")
    r.add_argument("--no-update", action="store_true", help="do not look for new releases")
    r.add_argument("--no-ble", action="store_true", help="only use USB")
    r.add_argument("--poll", type=float, default=1, help="seconds between log scans")
    r.add_argument("--interval", type=float, default=10, help="heartbeat: max seconds between sends when nothing changes")
    r.add_argument("-v", "--verbose", action="store_true")
    r.add_argument("--workdir", default="~", help="directory new sessions open in (shake to launch)")
    r.add_argument("--terminal", help='terminal command template, e.g. "kitty --directory {cwd} {cmd}"')
    r.add_argument("--no-launch", action="store_true", help="ignore shake gestures")
    r.add_argument("--demo", action="store_true", help="add fake token bursts (to preview the animation)")

    sub.add_parser("devices", aliases=["list"], help="list known/connected displays and assigned tools")
    asg = sub.add_parser("assign", help="pin a display to specific tool(s) or 'all'")
    asg.add_argument("device", help="display BLE name (e.g. tokenbox-c7f9), suffix (c7f9), or USB serial")
    asg.add_argument("tools", help="tool(s): claude, codex, antigravity (or agy), opencode, comma-list, or 'all'")

    d = sub.add_parser("dump", help="print one snapshot")
    d.add_argument("--compact", action="store_true")
    d.add_argument("--tools", help="comma-separated tools to include")
    sub.add_parser("update", help="install the newest release now")
    fwp = sub.add_parser("firmware", help="flash connected display(s) with firmware now")
    fwp.add_argument("--file", help="flash this app image (build/tokenbox.ino.bin) instead")
    fwp.add_argument("--device", help="only flash this display (BLE name, USB serial, or port)")
    st = sub.add_parser("statusline", help="Claude Code statusLine command")
    st.add_argument("--passthrough", help="another statusline command to run and show instead")
    sv = sub.add_parser("service", help="start at login (systemd or launchd)")
    sv_sub = sv.add_subparsers(dest="action", required=True)
    sv_sub.add_parser(
        "install",
        help="install, enable and start; extra options are passed to `tokenbox run` (e.g. --workdir ~/code)",
    )
    sv_sub.add_parser("uninstall", help="stop, disable and remove")
    args, extra = ap.parse_known_args()
    if extra and not (args.cmd == "service" and args.action == "install"):
        ap.error(f"unrecognized arguments: {' '.join(extra)}")
    if args.cmd in (None, "run"):
        if args.cmd is None:
            args = r.parse_args([])
        run(args)
    elif args.cmd in ("devices", "list"):
        list_devices_cmd(args)
    elif args.cmd == "assign":
        assign_cmd(args)
    elif args.cmd == "update":
        if not update.managed():
            sys.exit("not installed from GitHub with `uv tool install git+https://github.com/otoomey/tokenbox`")
        tag = update.check_and_install()
        print(f"updated to {tag}; restart the service to use it" if tag else "already up to date")
    elif args.cmd == "firmware":
        collect.CACHE_DIR.mkdir(parents=True, exist_ok=True)
        file = str(Path(args.file).expanduser().resolve()) if args.file else None
        if file and not Path(file).is_file():
            sys.exit(f"{file}: no such file")
        update.REQUEST_FILE.write_text(json.dumps({"file": file, "device": args.device}))
        print("requested: the running service flashes the display within a few seconds (watch its log)")
    elif args.cmd == "dump":
        dump(args)
    elif args.cmd == "statusline":
        statusline(args)
    elif args.cmd == "service":
        from . import service

        if args.action == "install":
            r.parse_args(extra)  # validate before writing the unit
            service.install(extra)
        else:
            service.uninstall()


if __name__ == "__main__":
    main()
