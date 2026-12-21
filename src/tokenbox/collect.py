"""Collect token usage from local Claude Code, Codex, Antigravity and OpenCode data.

Everything is read from files on this machine; nothing is sent anywhere
except to the display over USB or Bluetooth.
"""

from __future__ import annotations

import glob
import json
import os
import sqlite3
import time
from dataclasses import dataclass, field
from datetime import datetime
from pathlib import Path

HOME = Path.home()
CACHE_DIR = Path(os.environ.get("XDG_CACHE_HOME", HOME / ".cache")) / "tokenbox"
CLAUDE_LIMITS_FILE = CACHE_DIR / "claude_limits.json"

KEEP_S = 8 * 86400  # events older than this are dropped
HIST_BINS = 24  # hourly bins over the last 24h


@dataclass
class Event:
    ts: float
    model: str
    inp: int = 0  # fresh (uncached) input
    out: int = 0  # output incl. reasoning
    cr: int = 0  # cache read
    cw: int = 0  # cache write


def _iso(ts: str) -> float:
    return datetime.fromisoformat(ts.replace("Z", "+00:00")).timestamp()


class JsonlTail:
    """Reads only the new complete lines appended to a set of JSONL files."""

    def __init__(self) -> None:
        self.offsets: dict[str, int] = {}

    def new_lines(self, paths: list[str]):
        cutoff = time.time() - KEEP_S
        for p in paths:
            try:
                st = os.stat(p)
            except OSError:
                continue
            if st.st_mtime < cutoff:
                continue
            off = self.offsets.get(p, 0)
            if st.st_size < off:  # truncated / rewritten
                off = 0
            if st.st_size == off:
                continue
            with open(p, "rb") as f:
                f.seek(off)
                data = f.read()
            end = data.rfind(b"\n")
            if end < 0:
                continue
            self.offsets[p] = off + end + 1
            for line in data[: end + 1].splitlines():
                if line.strip():
                    yield p, line


class Source:
    id = ""
    name = ""

    def __init__(self) -> None:
        self.events: list[Event] = []
        self.limits: list[dict] = []
        self.present = False

    def poll(self) -> None:
        raise NotImplementedError

    def prune(self) -> None:
        cutoff = time.time() - KEEP_S
        self.events = [e for e in self.events if e.ts >= cutoff]


class ClaudeSource(Source):
    id, name = "claude", "Claude Code"

    def __init__(self) -> None:
        super().__init__()
        self.root = Path(os.environ.get("CLAUDE_CONFIG_DIR", HOME / ".claude")) / "projects"
        self.tail = JsonlTail()
        self.by_key: dict[str, Event] = {}

    def prune(self) -> None:
        super().prune()
        cutoff = time.time() - KEEP_S
        self.by_key = {k: e for k, e in self.by_key.items() if e.ts >= cutoff}

    def poll(self) -> None:
        self.present = self.root.is_dir()
        paths = glob.glob(str(self.root / "**" / "*.jsonl"), recursive=True)
        for _, line in self.tail.new_lines(paths):
            if b'"usage"' not in line:
                continue
            try:
                d = json.loads(line)
            except ValueError:
                continue
            if d.get("type") != "assistant":
                continue
            msg = d.get("message") or {}
            u = msg.get("usage")
            model = msg.get("model") or "?"
            if not u or model == "<synthetic>":
                continue
            # Claude Code writes a response several times (once per content
            # block, sometimes mid-stream); later copies carry the final
            # counts, so keep the largest value seen for each field.
            key = f"{msg.get('id')}:{d.get('requestId')}"
            try:
                ts = _iso(d["timestamp"])
            except (KeyError, ValueError):
                continue
            ev = self.by_key.get(key)
            if ev is None:
                ev = self.by_key[key] = Event(ts, model)
                self.events.append(ev)
            ev.inp = max(ev.inp, u.get("input_tokens") or 0)
            ev.out = max(ev.out, u.get("output_tokens") or 0)
            ev.cr = max(ev.cr, u.get("cache_read_input_tokens") or 0)
            ev.cw = max(ev.cw, u.get("cache_creation_input_tokens") or 0)
        self.limits = self._read_limits()

    @staticmethod
    def _read_limits() -> list[dict]:
        """Rate limits saved by `tokenbox statusline` (Claude Code's statusLine hook)."""
        try:
            d = json.loads(CLAUDE_LIMITS_FILE.read_text())
        except (OSError, ValueError):
            return []
        now = time.time()
        out = []
        for key, label in (("five_hour", "5h"), ("seven_day", "week")):
            w = (d.get("rate_limits") or {}).get(key)
            if not w or w.get("used_percentage") is None:
                continue
            reset = w.get("resets_at") or 0
            pct = float(w["used_percentage"]) if reset == 0 or reset > now else 0.0
            out.append({"label": label, "pct": round(pct, 1), "reset": int(reset), "at": int(d.get("saved_at", 0))})
        return out


class CodexSource(Source):
    id, name = "codex", "Codex"

    def __init__(self) -> None:
        super().__init__()
        self.root = Path(os.environ.get("CODEX_HOME", HOME / ".codex")) / "sessions"
        self.tail = JsonlTail()
        self.totals: dict[str, dict] = {}  # file -> last cumulative usage
        self.models: dict[str, str] = {}
        self.latest_rl: tuple[float, dict] | None = None

    def poll(self) -> None:
        self.present = self.root.is_dir()
        paths = glob.glob(str(self.root / "**" / "*.jsonl"), recursive=True)
        for path, line in self.tail.new_lines(paths):
            if b'"token_count"' not in line and b'"turn_context"' not in line:
                continue
            try:
                d = json.loads(line)
            except ValueError:
                continue
            p = d.get("payload") or {}
            if d.get("type") == "turn_context":
                self.models[path] = p.get("model") or "?"
                continue
            if p.get("type") != "token_count":
                continue
            try:
                ts = _iso(d["timestamp"])
            except (KeyError, ValueError):
                continue
            rl = p.get("rate_limits")
            if rl and (self.latest_rl is None or ts >= self.latest_rl[0]):
                self.latest_rl = (ts, rl)
            tot = ((p.get("info") or {}).get("total_token_usage")) or None
            if not tot:
                continue
            prev = self.totals.get(path, {})
            self.totals[path] = tot
            delta = {k: (tot.get(k) or 0) - (prev.get(k) or 0) for k in ("input_tokens", "cached_input_tokens", "output_tokens")}
            if all(v <= 0 for v in delta.values()):
                continue  # duplicate event
            cached = max(delta["cached_input_tokens"], 0)
            self.events.append(
                Event(
                    ts,
                    self.models.get(path, "?"),
                    inp=max(delta["input_tokens"] - cached, 0),
                    out=max(delta["output_tokens"], 0),
                    cr=cached,
                )
            )
        self.limits = self._limits()

    def _limits(self) -> list[dict]:
        if not self.latest_rl:
            return []
        at, rl = self.latest_rl
        now = time.time()
        out = []
        for key in ("primary", "secondary"):
            w = rl.get(key)
            if not w:
                continue
            mins = w.get("window_minutes") or 0
            label = "5h" if mins == 300 else "week" if mins == 10080 else f"{mins // 60}h"
            reset = w.get("resets_at") or 0
            pct = float(w.get("used_percent") or 0) if reset == 0 or reset > now else 0.0
            out.append({"label": label, "pct": round(pct, 1), "reset": int(reset), "at": int(at)})
        return out


class AntigravitySource(Source):
    """Antigravity stores per-step token counts in brain/*/.system_generated/logs/transcript.jsonl."""

    id, name = "antigravity", "Antigravity"

    def __init__(self) -> None:
        super().__init__()
        self.root = Path(os.environ.get("ANTIGRAVITY_HOME", HOME / ".gemini" / "antigravity")) / "brain"
        self.tail = JsonlTail()
        self.by_key: dict[str, Event] = {}

    def prune(self) -> None:
        super().prune()
        cutoff = time.time() - KEEP_S
        self.by_key = {k: e for k, e in self.by_key.items() if e.ts >= cutoff}

    def poll(self) -> None:
        self.present = self.root.is_dir()
        if not self.present:
            return
        paths = glob.glob(str(self.root / "*" / ".system_generated" / "logs" / "transcript.jsonl"))
        for path, line in self.tail.new_lines(paths):
            if b'"input_tokens"' not in line and b'"output_tokens"' not in line:
                continue
            try:
                d = json.loads(line)
            except ValueError:
                continue
            inp = d.get("input_tokens") or 0
            out = d.get("output_tokens") or 0
            cr = d.get("cache_read_tokens") or 0
            if inp <= 0 and out <= 0 and cr <= 0:
                continue
            ca = d.get("created_at")
            if not ca:
                continue
            try:
                ts = _iso(ca)
            except (TypeError, ValueError):
                continue
            model = d.get("model") or "?"
            key = f"{path}:{d.get('step_index')}"
            ev = self.by_key.get(key)
            if ev is None:
                ev = self.by_key[key] = Event(ts, model)
                self.events.append(ev)
            elif ev.model == "?" and model != "?":
                ev.model = model
            ev.inp = max(ev.inp, inp)
            ev.out = max(ev.out, out)
            ev.cr = max(ev.cr, cr)


class OpenCodeSource(Source):
    """OpenCode stores messages either as JSON files (older) or in SQLite (newer)."""

    id, name = "opencode", "OpenCode"

    def __init__(self) -> None:
        super().__init__()
        base = Path(os.environ.get("XDG_DATA_HOME", HOME / ".local" / "share")) / "opencode"
        self.base = base
        self.seen: set[str] = set()
        self.file_mtimes: dict[str, float] = {}
        self.db_mtime = 0.0

    def _add(self, d: dict) -> None:
        if d.get("role") != "assistant":
            return
        mid = d.get("id")
        if not mid or mid in self.seen:
            return
        tok = d.get("tokens") or {}
        created = ((d.get("time") or {}).get("created")) or 0
        if not tok or not created or not ((d.get("time") or {}).get("completed")):
            return  # still streaming; pick it up when complete
        self.seen.add(mid)
        cache = tok.get("cache") or {}
        self.events.append(
            Event(
                created / 1000.0,
                d.get("modelID") or "?",
                inp=tok.get("input") or 0,
                out=(tok.get("output") or 0) + (tok.get("reasoning") or 0),
                cr=cache.get("read") or 0,
                cw=cache.get("write") or 0,
            )
        )

    def poll(self) -> None:
        self.present = self.base.is_dir()
        if not self.present:
            return
        cutoff = time.time() - KEEP_S
        for p in glob.glob(str(self.base / "storage" / "message" / "*" / "*.json")):
            try:
                m = os.path.getmtime(p)
            except OSError:
                continue
            if m < cutoff or self.file_mtimes.get(p) == m:
                continue
            self.file_mtimes[p] = m
            try:
                self._add(json.loads(Path(p).read_text()))
            except (OSError, ValueError):
                pass
        db = self.base / "opencode.db"
        if db.exists():
            m = db.stat().st_mtime
            wal = Path(str(db) + "-wal")
            if wal.exists():
                m = max(m, wal.stat().st_mtime)
            if m != self.db_mtime:
                self.db_mtime = m
                self._poll_db(db, cutoff)

    def _poll_db(self, db: Path, cutoff: float) -> None:
        try:
            con = sqlite3.connect(f"file:{db}?mode=ro", uri=True, timeout=2)
            try:
                cols = {r[1] for r in con.execute("PRAGMA table_info(message)")}
                if "data" not in cols:
                    return
                q = "SELECT id, data FROM message"
                if "time_created" in cols:
                    q += f" WHERE time_created >= {int(cutoff * 1000)}"
                for mid, data in con.execute(q):
                    try:
                        d = json.loads(data)
                    except (TypeError, ValueError):
                        continue
                    d.setdefault("id", mid)
                    self._add(d)
            finally:
                con.close()
        except sqlite3.Error:
            pass


def _sum(events: list[Event]) -> dict:
    s = {"in": 0, "out": 0, "cr": 0, "cw": 0, "n": 0}
    for e in events:
        s["in"] += e.inp
        s["out"] += e.out
        s["cr"] += e.cr
        s["cw"] += e.cw
        s["n"] += 1
    return s


def _short_model(m: str) -> str:
    return m.removeprefix("claude-").split("[")[0][:22]


def snapshot(sources: list[Source], tool_ids: list[str] | None = None) -> dict:
    now = time.time()
    lt = time.localtime(now)
    midnight = time.mktime((lt.tm_year, lt.tm_mon, lt.tm_mday, 0, 0, 0, 0, 0, -1))
    by_id = {s.id: s for s in sources}
    if tool_ids:
        ordered = [by_id[tid] for tid in tool_ids if tid in by_id]
    else:
        ordered = list(sources)
    tools = []
    for s in ordered:
        s.prune()
        ev = s.events
        hist = [0] * HIST_BINS
        for e in ev:
            age_h = int((now - e.ts) // 3600)
            if 0 <= age_h < HIST_BINS:
                hist[HIST_BINS - 1 - age_h] += e.inp + e.out + e.cw  # cache reads would swamp the chart
        last = max((e.ts for e in ev), default=0)
        recent = [e for e in ev if e.ts >= now - 86400]
        model = ""
        if recent:
            counts: dict[str, int] = {}
            for e in recent:
                if e.model and e.model != "?":
                    counts[e.model] = counts.get(e.model, 0) + max(e.out, 1)
            if counts:
                model = _short_model(max(counts, key=counts.get))
        tools.append(
            {
                "id": s.id,
                "name": s.name,
                "ok": s.present,
                "h5": _sum([e for e in ev if e.ts >= now - 5 * 3600]),
                "today": _sum([e for e in ev if e.ts >= midnight]),
                "d7": _sum([e for e in ev if e.ts >= now - 7 * 86400]),
                "hist": hist,
                "limits": s.limits,
                "model": model,
                "last": int(last),
            }
        )
    return {"t": "usage", "v": 1, "now": int(now), "tz": lt.tm_gmtoff, "tools": tools}


def default_sources() -> list[Source]:
    return [ClaudeSource(), CodexSource(), AntigravitySource(), OpenCodeSource()]
