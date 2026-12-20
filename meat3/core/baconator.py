"""Wendy's Double Baconator (the WDB alternate-frame-rendering Vulkan layer): the daemon's pure parts.

Settings whitelist and validation, the layer's config file (render_conf), the GPU pairing rule, the
parser for the layer's log lines and the per-game state they add up to, and the Scanner that finds
running games with the layer loaded and tails their logs through /proc. No Qt, stdlib only; the mock
daemon shares the validation and the response body with meat3d. Spec: wdb/docs/MEAT3.md.

Everything read from /proc/<pid> and from a log belongs to another user and is treated as hostile:
reads are bounded, no path is ever taken from a file's contents, and nothing is written.
"""
from __future__ import annotations

import hashlib
import json
import os
import re
import stat
import time
from typing import Any, Callable, NamedTuple, Optional

CONFIG_FILE = "/tmp/meat3/wdb.conf"
DEP_PROFILE_DIR = os.path.dirname(CONFIG_FILE)       # where the daemon writes the games' dependency profiles
LIBRARY_NAME = "libVkLayer_wdb_afr.so"
MANIFEST_NAME = "VkLayer_wdb_afr.json"
# (library, manifest) of the system-wide installs: packaging/install.sh, then the Arch package
LAYER_PATHS = (
    ("/usr/local/lib/meat3/wdb/" + LIBRARY_NAME, "/etc/vulkan/implicit_layer.d/" + MANIFEST_NAME),
    ("/usr/lib/meat3/wdb/" + LIBRARY_NAME, "/usr/share/vulkan/implicit_layer.d/" + MANIFEST_NAME),
)
AMD_VENDOR = "0x1002"

# ----------------------------------------------------------------------------- settings
MODES = ("recon", "mirror", "afr")
EXECS = ("owner", "both")
HUD_MODES = ("off", "log", "compact", "full")
HUD_POSITIONS = ("top-right", "top-left", "bottom-left", "bottom-right")
LOG_LEVELS = ("error", "warn", "info", "debug")
# Stage 2b knobs (wdb/docs/AFR.md, wdb/docs/stage2b): "auto" for depth is the layer's own default (2 with exec=owner,
# 0 with both), written as no line. Depth takes 0-3 in the layer.
DEPTHS = ("auto", "0", "1", "2", "3")
PACES = ("auto", "off")
LATENCIES = ("off", "low", "ultra")
LATENCY_SITES = ("auto", "present", "token", "none")
PRESENT_QUEUES = ("auto", "app", "own")
REPORTS = ("0", "1", "2")
# Wave 3 knobs: what the pacer evens (WDB_AFR_PACE_POLICY), dependency synchronisation between the devices
# (WDB_AFR_DEPSYNC) and the audit that checks it (WDB_AFR_AUDIT: 0 is off, n audits every n-th frame).
PACE_POLICIES = ("release", "image")
DEPSYNCS = ("off", "auto")
# Ruling 55: the swapchain's present mode (WDB_VSYNC). app leaves it to the game (the layer's default, no line written);
# off asks for no vsync (IMMEDIATE, else MAILBOX), on for vsync (FIFO). Mirror and afr mode only.
VSYNCS = ("app", "off", "on")
# Ruling 66: history images under alternate frames (WDB_AFR_HISTORY). sync copies them to the next frame's card (the layer's
# default, no line written); own lets each card keep the history it wrote itself (no copy; may shimmer or ghost, by game);
# own_pairs (ruling 68.10) does what own does and also keeps a ping-pong pair (the usual temporal anti-aliasing history) on each
# card, copying the half a card wrote into the other half on that card (no copy between the cards; two interleaved accumulations).
HISTORIES = ("sync", "own", "own_pairs")
MAX_AUDIT = 1_000_000
MAX_GAMES = 32
MAX_EXTRA = 32
MAX_EXTRA_VALUE = 256

# One entry per setting, in the order render_conf writes them. Kept in step with config.DEFAULTS["baconator"]
# (tests/test_baconator.py checks it). Two keys there are not settings: "enabled" is the master switch (SWITCH_KEY,
# changed only by baconator_switch) and "scan_always" the administrator's install-time switch (ADMIN_SCAN_KEY).
DEFAULTS: dict[str, Any] = {
    "mode": "afr",
    "gpu_a": "",
    "gpu_b": "",
    "pattern": "ab",
    "exec": "owner",
    "hud": "log",
    "hud_pos": "top-right",
    "games": [],
    "same_device": False,
    "log_level": "info",
    "depth": "auto",
    "pace": "auto",
    "pace_policy": "release",
    "latency": "off",
    "latency_site": "auto",
    "present_queue": "auto",
    "report": "0",
    # Ruling 54: a game's cross-frame images (history, exposure, ...) are synchronised unless set "off" (the layer's default too)
    "depsync": "auto",
    "audit": "0",
    # Ruling 55: the game decides vsync unless set "off" or "on" (the layer's default too)
    "vsync": "app",
    # Ruling 66: the cards copy history images between them unless set "own" (the layer's default too)
    "history": "sync",
    "extra": [],
    # not a layer knob: meat3d holds the pair's clocks up while the switch is On (meat3/core/clockhold.py, ruling 52)
    "hold_clocks": False,
}
KEYS = tuple(DEFAULTS)

# Knobs render_conf writes itself, and the three the loader / the layer take only from the environment:
# none of them may come in through `extra`.
OWN_KNOBS = frozenset({"WDB_MODE", "WDB_GPU_A", "WDB_GPU_B", "WDB_AFR_PATTERN", "WDB_AFR_EXEC", "WDB_HUD",
                       "WDB_HUD_POS", "WDB_PROCESS", "WDB_TEST_SAME_DEVICE", "WDB_TEST_B_EXEC", "WDB_LOG_LEVEL",
                       "WDB_AFR_DEPTH", "WDB_AFR_PACE", "WDB_AFR_LATENCY", "WDB_AFR_LATENCY_SITE",
                       "WDB_AFR_PRESENT_QUEUE", "WDB_AFR_REPORT",
                       "WDB_AFR_PACE_POLICY", "WDB_AFR_DEPSYNC", "WDB_AFR_AUDIT", "WDB_AFR_PROFILE", "WDB_VSYNC", "WDB_AFR_HISTORY",
                       "WDB_ENABLE", "WDB_DISABLE", "WDB_CONFIG", "WDB_LIVE"})

# PENDING: knobs meat3 writes that exist only on layer branches not merged into this tree yet. Until a branch brings the
# name into wdb/src/common/config.cpp's known-knob table AND into the allowlist marked "unmapped-file knobs" there, the
# layer ignores it ("unknown knob") or, for a game in a user namespace that does not map root, refuses it from meat3's
# file. The merge that adds a name to the allowlist must remove it from this set: tests/test_baconator.py fails while a
# name is on both sides. Empty since the wave 3 join (WDB_AFR_PACE_POLICY, WDB_AFR_DEPSYNC, WDB_AFR_AUDIT and
# WDB_AFR_PROFILE are on the layer's allowlist) and the wave 4 join (WDB_LIVE, the master switch's live half).
PENDING_LAYER_KNOBS: frozenset = frozenset()

# Tuning knobs `extra` may set, with the values each takes (wdb/src/common/config.cpp known_knobs(); the test
# suite checks every name is still there). An allowlist, not a blocklist: any meat3-group member can change these
# and every user's game reads them, so the knobs that name files or directories (WDB_LOG, WDB_LOG_DIR,
# WDB_TEST_SYSFS_ROOT), set the log size (WDB_LOG_MAX_MB) or exist only for the layer's own tests (WDB_TEST_*) are
# not on it. No value may hold a slash, so none of them can point the layer at a path.
_UINT = r"[0-9]{1,9}"
_BOOL = r"0|1|true|false|yes|no|on|off"
EXTRA_KNOBS: dict[str, str] = {
    "WDB_HIDE": r"[A-Za-z0-9_.:,+-]{0,256}",
    "WDB_PROBE": r"[A-Za-z0-9_.:,+-]{0,256}",
    "WDB_VERIFY": _BOOL,
    "WDB_RECON": _BOOL,
    "WDB_MIRROR_STRICT": _BOOL,
    "WDB_WAIT_LIMIT_MS": _UINT,
    "WDB_B_LAG_MS": _UINT,
    "WDB_B_FAIL": r"degrade|lost",
    "WDB_AFR_HANDOVER": r"host",
    "WDB_AFR_VERIFY": _BOOL,
    "WDB_AFR_TRANSPORT": r"auto|dmabuf|hostptr|memcpy",
    "WDB_AFR_XFER": r"on|off",
    "WDB_AFR_BUFWRITE": r"both|owner",  # ruling 60: owner measures what running GPU buffer writes on both devices costs (wdb/docs/AFR.md 5.4)
    "WDB_AFR_SCREEN": r"0|1|on|off",  # screen timing, measurement only (wdb/docs/AFR.md section 19; afr_screen.h parse_knob)
    "WDB_DIRTY": r"auto|uffd_async|uffd_sync|fullcopy|soft_dirty",
    "WDB_BUDGET_PCT": r"100|[1-9][0-9]?",
    "WDB_HIDE_REBAR": _BOOL,
    "WDB_VERIFY_SAMPLE": r"25[0-6]|2[0-4][0-9]|1[0-9]{2}|[1-9][0-9]?",
    "WDB_HUD_SCALE": r"auto|[1-4]",
    "WDB_HUD_PERIOD_MS": _UINT,
    "WDB_RECON_CMDS": _BOOL,
    "WDB_RECON_FRAMES": r"[0-9]{1,12}(-[0-9]{1,12})?",
    "WDB_RECON_CMDBUF": r"interesting|all|off",
    "WDB_RECON_SUBMIT_FRAMES": _UINT,
    "WDB_HOSTSHARE": r"[A-Za-z0-9_.:,+-]{0,256}",
    "WDB_SPARSE": r"mirror|hide",  # ruling 61: hide is the behaviour before (a Direct3D 12 game then cannot reach feature level 12_0)
}
EXTRA_SPLIT = re.compile(r",\s*(?=WDB_[A-Z0-9_]+=)")      # a comma inside an extra value stays part of it
_EXTRA_VALUE_RE = {k: re.compile(v) for k, v in EXTRA_KNOBS.items()}

# fullmatch everywhere: `$` would also match before a trailing newline
_PCI_RE = re.compile(r"[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]")
_PATTERN_RE = re.compile(r"[ab]{1,32}")
_GAME_RE = re.compile(r"[A-Za-z0-9._ +-]{1,64}")
_EXTRA_NAME_RE = re.compile(r"WDB_[A-Z0-9_]{1,60}")
_CONTROL_RE = re.compile(r"[\x00-\x1f\x7f-\x9f]")


def _choice(key: str, value: Any, choices: tuple) -> str:
    if isinstance(value, str) and value.strip().lower() in choices:
        return value.strip().lower()
    raise ValueError(f"{key}: expected one of {', '.join(choices)}")


def _choice_text(key: str, value: Any, choices: tuple) -> str:
    """As _choice, for a choice made of digits or words: a client may send the number 2 for "2"."""
    if isinstance(value, bool):
        raise ValueError(f"{key}: expected one of {', '.join(choices)}")
    if isinstance(value, int):
        value = str(value)
    return _choice(key, value, choices)


def _pci(key: str, value: Any) -> str:
    if not isinstance(value, str):
        raise ValueError(f"{key}: expected a PCI address such as 0000:03:00.0, or empty for automatic")
    v = value.strip().lower()
    if v in ("", "auto", "automatic"):
        return ""
    if len(v) == 7 and _PCI_RE.fullmatch("0000:" + v):     # "03:00.0" is how lspci prints it
        v = "0000:" + v
    if not _PCI_RE.fullmatch(v):
        raise ValueError(f"{key}: {value!r} is not a PCI address such as 0000:03:00.0")
    return v


def _games(value: Any) -> list:
    # a comma-separated string is what the GUI's line edit and `meat3-baconator set games=...` send
    if isinstance(value, str):
        value = [g for g in value.split(",") if g.strip()]
    if not isinstance(value, list):
        raise ValueError("games: expected a list of process names")
    out: list = []
    for g in value:
        if not isinstance(g, str) or not _GAME_RE.fullmatch(g.strip()):
            raise ValueError(f"games: {str(g)[:70]!r} is not a process name (1-64 of A-Z a-z 0-9 . _ space + -)")
        g = g.strip()
        if g not in out:
            out.append(g)
    if len(out) > MAX_GAMES:
        raise ValueError(f"games: at most {MAX_GAMES} names")
    return out


def _extra(value: Any) -> list:
    if not isinstance(value, list):
        raise ValueError("extra: expected a list of WDB_NAME=value strings")
    if len(value) > MAX_EXTRA:
        raise ValueError(f"extra: at most {MAX_EXTRA} entries")
    out: list = []
    names: set = set()
    for e in value:
        if not isinstance(e, str) or "=" not in e:
            raise ValueError(f"extra: {str(e)[:70]!r} is not WDB_NAME=value")
        if _CONTROL_RE.search(e):                   # checked on the whole entry: each one must stay one line
            raise ValueError(f"extra: {e[:70]!r} holds a line break or control characters")
        name, val = e.split("=", 1)
        if not _EXTRA_NAME_RE.fullmatch(name):
            raise ValueError(f"extra: {name[:70]!r} is not a WDB_ knob name (WDB_ and A-Z 0-9 _)")
        if name in OWN_KNOBS:
            raise ValueError(f"extra: {name} is set by meat3 itself (or only from the environment)")
        if name not in EXTRA_KNOBS:
            raise ValueError(f"extra: {name} cannot be set here: only the layer's tuning knobs listed in "
                             "docs/configuration.md, never the log's place or size or a test switch")
        if name in names:
            raise ValueError(f"extra: {name} is listed twice")
        if len(val) > MAX_EXTRA_VALUE:
            raise ValueError(f"extra: the value of {name} is longer than {MAX_EXTRA_VALUE} characters")
        val = val.strip()
        if not _EXTRA_VALUE_RE[name].fullmatch(val.lower()):
            raise ValueError(f"extra: {val[:70]!r} is not a value {name} takes")
        names.add(name)
        out.append(f"{name}={val}")
    return out


def _audit(value: Any) -> str:
    """0 (off) or n >= 1 (every n-th frame runs on both devices and is compared), as the text the layer reads."""
    if isinstance(value, bool):
        raise ValueError(f"audit: expected 0 or a frame count of 1-{MAX_AUDIT}")
    if isinstance(value, float) and value == int(value):
        value = int(value)
    if isinstance(value, int):
        value = str(value)
    if isinstance(value, str) and re.fullmatch(r"[0-9]{1,7}", value.strip()) and int(value) <= MAX_AUDIT:
        return str(int(value))
    raise ValueError(f"audit: expected 0 or a frame count of 1-{MAX_AUDIT}")


def _bool(key: str, value: Any) -> bool:
    if isinstance(value, bool):
        return value
    if value in (0, 1):
        return bool(value)
    raise ValueError(f"{key}: expected true or false")


_ADVANCED_CHOICES = {"depth": DEPTHS, "pace": PACES, "pace_policy": PACE_POLICIES, "depsync": DEPSYNCS, "vsync": VSYNCS, "history": HISTORIES, "latency": LATENCIES, "latency_site": LATENCY_SITES,
                     "present_queue": PRESENT_QUEUES, "report": REPORTS}


def _coerce(key: str, value: Any) -> Any:
    if key == "mode":
        return _choice(key, value, MODES)
    if key in ("gpu_a", "gpu_b"):
        return _pci(key, value)
    if key == "pattern":
        if isinstance(value, str) and _PATTERN_RE.fullmatch(value.strip().lower()):
            return value.strip().lower()
        raise ValueError("pattern: expected 1-32 of the letters a and b, such as ab or aab")
    if key == "exec":
        return _choice(key, value, EXECS)
    if key == "hud":
        return _choice(key, value, HUD_MODES)
    if key == "hud_pos":
        return _choice(key, value, HUD_POSITIONS)
    if key == "games":
        return _games(value)
    if key in ("same_device", "hold_clocks"):
        return _bool(key, value)
    if key == "log_level":
        return _choice(key, value, LOG_LEVELS)
    if key == "audit":
        return _audit(value)
    for k, choices in _ADVANCED_CHOICES.items():
        if key == k:
            return _choice_text(key, value, choices)
    if key == "extra":
        return _extra(value)
    raise ValueError(f"{key}: not a Wendy's Double Baconator setting")


def validate(settings: Any, gpus: Optional[list] = None) -> dict:
    """{key: value} from a client -> the normalised values, or ValueError naming every bad key.

    All or nothing: the caller writes the result only when no key failed. With an inventory, a
    GPU address must belong to a GPU in it."""
    if not isinstance(settings, dict):
        raise ValueError("settings must be an object of key: value")
    out: dict = {}
    errors: list = []
    known = {g.get("pci") for g in gpus or [] if isinstance(g, dict)}
    for key, value in settings.items():
        if key not in DEFAULTS:
            errors.append(f"{str(key)[:40]}: not a Wendy's Double Baconator setting "
                          f"(settings are {', '.join(KEYS)})")
            continue
        try:
            v = _coerce(key, value)
        except ValueError as e:
            errors.append(str(e))
            continue
        if key in ("gpu_a", "gpu_b") and v and gpus is not None and v not in known:
            errors.append(f"{key}: no GPU at {v} (found: {', '.join(sorted(a for a in known if a)) or 'none'})")
            continue
        out[key] = v
    if errors:
        raise ValueError("; ".join(errors))
    return out


def normalise(section: Any, problems: Optional[list] = None) -> dict:
    """The effective settings from the config file's `baconator` section: every key present, a value
    that does not validate (hand-edited file) replaced by its default, so render_conf never sees it.
    What was replaced is appended to `problems` when given."""
    section = section if isinstance(section, dict) else {}
    out: dict = {}
    for key, default in DEFAULTS.items():
        v = default
        if key in section:
            try:
                v = _coerce(key, section[key])
            except ValueError as e:
                if problems is not None:
                    problems.append(f"baconator.{key} in the config is not valid ({e}); using {default!r}")
        out[key] = list(v) if isinstance(v, list) else v
    return out


# ----------------------------------------------------------------------------- the master switch
# "Wendy's Double Baconator: On / Off" (docs/baconator.md "The switch"). Stored as baconator.enabled in the user's
# settings, default Off; only baconator_switch changes it. Off writes WDB_MODE=off (games started while it is Off run
# the layer as a pass-through) and WDB_LIVE=off (running games drop to one GPU within about a second); On writes the
# configured mode and WDB_LIVE=on. A profile's own "enabled" counts only while the switch is On.
# Before the switch existed, baconator.enabled was the administrator's "look for games even without a system-wide
# layer" switch: that one is now ADMIN_SCAN_KEY, and migrate_switch moves an old value over once.
SWITCH_KEY = "enabled"
ADMIN_SCAN_KEY = "scan_always"
LIVE_STATES = ("on", "off", "off_restart_needed")     # AFR_STATS / MIRROR_STATS live=


def switch_on(section: Any) -> bool:
    """The master switch of a raw `baconator` section. A section without the key (a test's bare settings dict) is
    On, so render_conf of bare settings reads as before; the daemon's merged config always holds the key (Off)."""
    if not isinstance(section, dict):
        return True
    v = section.get(SWITCH_KEY, True)
    return v is True or v == 1


def migrate_switch(user_section: Any) -> Optional[dict]:
    """The patch that moves an older install's baconator.enabled (the administrator's switch then) to
    ADMIN_SCAN_KEY and leaves the master switch Off; None when there is nothing to move. Run once by meat3d at start:
    after it the file holds ADMIN_SCAN_KEY, so a later "enabled" is the master switch the user set."""
    if not isinstance(user_section, dict) or SWITCH_KEY not in user_section or ADMIN_SCAN_KEY in user_section:
        return None
    return {ADMIN_SCAN_KEY: bool(user_section.get(SWITCH_KEY)), SWITCH_KEY: False}


def render_off(settings: dict) -> str:
    """The WDB_CONFIG file while the master switch is Off: no profile blocks (a profile cannot turn it back on);
    WDB_PROCESS stays so programs outside the games list stay untouched either way."""
    s = normalise(settings)
    lines = ["# Written by meat3d for Wendy's Double Baconator. The switch is Off: games run on one GPU. "
             "Turn it on in meat3 (the desktop app, the tray, or meat3-baconator on).",
             "WDB_MODE=off", "WDB_LIVE=off"]
    if s["games"]:
        lines.append(f"WDB_PROCESS={','.join(s['games'])}")
    return "\n".join(lines) + "\n"


def render_conf(settings: dict, dep_dir: str = DEP_PROFILE_DIR) -> str:
    """The WDB_CONFIG file for these (normalised) settings: one KEY=value per line, in table order."""
    if not switch_on(settings):
        return render_off(settings)
    s = normalise(settings)
    lines = ["# Written by meat3d for Wendy's Double Baconator. Do not edit: change the settings in meat3 "
             "(the desktop app or meat3-baconator set)."]
    lines.append(f"WDB_MODE={s['mode']}")
    lines.append("WDB_LIVE=on")                 # the master switch (a layer without the knob warns and ignores it)
    if s["gpu_a"]:
        lines.append(f"WDB_GPU_A={s['gpu_a']}")
    if s["gpu_b"]:
        lines.append(f"WDB_GPU_B={s['gpu_b']}")
    lines.append(f"WDB_AFR_PATTERN={s['pattern']}")
    lines.append(f"WDB_AFR_EXEC={s['exec']}")
    if s["hud"] != "off":
        lines.append(f"WDB_HUD={s['hud']}")
    lines.append(f"WDB_HUD_POS={s['hud_pos']}")
    if s["games"]:
        lines.append(f"WDB_PROCESS={','.join(s['games'])}")
    if s["same_device"]:
        lines.append("WDB_TEST_SAME_DEVICE=1")
        lines.append("WDB_TEST_B_EXEC=full")
    lines.append(f"WDB_LOG_LEVEL={s['log_level']}")
    # Stage 2b: a knob at the layer's own default is not written, so a file of default settings reads as before
    for key, knob in (("depth", "WDB_AFR_DEPTH"), ("pace", "WDB_AFR_PACE"), ("pace_policy", "WDB_AFR_PACE_POLICY"),
                      ("latency", "WDB_AFR_LATENCY"), ("latency_site", "WDB_AFR_LATENCY_SITE"),
                      ("present_queue", "WDB_AFR_PRESENT_QUEUE"), ("report", "WDB_AFR_REPORT"),
                      ("depsync", "WDB_AFR_DEPSYNC"), ("audit", "WDB_AFR_AUDIT"), ("vsync", "WDB_VSYNC"),
                      ("history", "WDB_AFR_HISTORY")):
        if s[key] != DEFAULTS[key]:
            lines.append(f"{knob}={s[key]}")
    lines.extend(s["extra"])
    profiles = normalise_profiles(settings)
    for key in sorted(profiles):
        lines.extend(profile_block(key, profiles[key], dep_dir))
    if profiles:
        lines.append("[all]")
    return "\n".join(lines) + "\n"


# ----------------------------------------------------------------------------- dependency profiles
# The text of one game's WDB_AFR_PROFILE file (wdb/docs/stage2b/P6-depsync-audit.md section 4.1). The layer skips a line it
# cannot read with one warning; meat3 refuses the whole text instead, naming the line, so a typo is seen when it is typed.
# A learned profile (WDB_AFR_LEARN, ruling 63) of a real engine is long: Superposition's was 20646 bytes and 96 lines, most of them
# comments and evidence (rehearsal F5, 2026-11-20); a larger game has more images.
DEP_PROFILE_MAX_BYTES = 262144
DEP_PROFILE_MAX_LINES = 4096
_DEP_POLICIES = ("transfer", "replicate", "tolerate", "discard")
_DEP_WHEN = ("written", "always")
_DEP_USAGE = frozenset({"transfer_src", "transfer_dst", "sampled", "storage", "color_attachment",
                        "depth_stencil_attachment", "input_attachment"})
_DEP_NUM_RE = re.compile(r"[0-9]{1,10}")
_DEP_NUM_OR_STAR_RE = re.compile(r"[0-9]{1,10}|\*")
_DEP_EXTENT_RE = re.compile(r"(?:[0-9]{1,6}|\*)x(?:[0-9]{1,6}|\*)(?:x(?:[0-9]{1,6}|\*))?")
_DEP_FORMAT_RE = re.compile(r"[A-Z0-9_]{1,48}|\*")
_DEP_GLOB_RE = re.compile(r"[A-Za-z0-9_.:*?\[\]-]{1,128}")
_DEP_SELECTORS = {
    "name": lambda v: 0 < len(v) <= 128,
    "sig": lambda v: bool(_DEP_GLOB_RE.fullmatch(v)),
    "ord": lambda v: bool(_DEP_NUM_OR_STAR_RE.fullmatch(v)),
    "format": lambda v: bool(_DEP_FORMAT_RE.fullmatch(v)),
    "extent": lambda v: bool(_DEP_EXTENT_RE.fullmatch(v)),
    "mips": lambda v: bool(_DEP_NUM_RE.fullmatch(v)),
    "layers": lambda v: bool(_DEP_NUM_RE.fullmatch(v)),
    "samples": lambda v: bool(_DEP_NUM_RE.fullmatch(v)),
    "usage_has": lambda v: bool(v) and all(f in _DEP_USAGE for f in v.split(",")),
    "recon": lambda v: v in ("persistent", "unknown", "any"),
}
_DEP_ACTIONS = {"policy": lambda v: v in _DEP_POLICIES, "when": lambda v: v in _DEP_WHEN}
_DEP_RECON_KEYS = {"sig": _DEP_SELECTORS["sig"], "ord": _DEP_SELECTORS["ord"], "name": _DEP_SELECTORS["name"],
                   "bytes": lambda v: bool(_DEP_NUM_RE.fullmatch(v)),
                   "class": lambda v: v in ("persistent", "unknown", "transient")}


def _dep_tokens(line: str) -> list:
    """The tokens of one profile line: split at spaces and tabs, a value may be double-quoted (\" and \\ escape),
    # starts a comment outside quotes. A token is (text, was_quoted). ValueError on an open quote or a bad escape."""
    out: list = []
    i, n = 0, len(line)
    while i < n:
        c = line[i]
        if c in " \t":
            i += 1
            continue
        if c == "#":
            break
        buf, quoted = [], False
        while i < n and line[i] not in " \t":
            c = line[i]
            if c == '"':
                quoted = True
                i += 1
                while True:
                    if i >= n:
                        raise ValueError("a quote is not closed")
                    c = line[i]
                    if c == "\\":
                        if i + 1 >= n or line[i + 1] not in '"\\':
                            raise ValueError('only \\" and \\\\ may follow a backslash in quotes')
                        buf.append(line[i + 1])
                        i += 2
                    elif c == '"':
                        i += 1
                        break
                    else:
                        buf.append(c)
                        i += 1
            elif c == "#":
                break
            else:
                buf.append(c)
                i += 1
        out.append(("".join(buf), quoted))
    return out


def _dep_pairs(toks: list, allowed: dict, what: str) -> dict:
    pairs: dict = {}
    for text, _ in toks:
        k, sep, v = text.partition("=")
        if not sep:
            raise ValueError(f"{text[:40]!r} is not key=value")
        if k not in allowed:
            raise ValueError(f"unknown {what} {k[:30]!r}")
        if not allowed[k](v):
            raise ValueError(f"bad value for {k}")
        pairs[k] = v
    return pairs


def parse_dep_profile(value: Any) -> str:
    """A game's dependency profile text -> the text to keep (line ends \n, no trailing blanks, one final newline;
    "" for none), or ValueError. Size and line limits, printable characters only (tab and newline allowed), and the
    rule grammar of P6 section 4.1: `version 1` first, then `image` rules, at most one `default`, `buffer` lines
    (ignored by the layer) and `recon` lines."""
    if value is None:
        return ""
    if not isinstance(value, str):
        raise ValueError("dep_profile: expected text")
    text = value.replace("\r\n", "\n").replace("\r", "\n")
    if not text.strip():
        return ""
    if len(text.encode("utf-8", "replace")) > DEP_PROFILE_MAX_BYTES:
        raise ValueError(f"dep_profile: at most {DEP_PROFILE_MAX_BYTES} bytes")
    if any(not (c.isprintable() or c in "\t\n") for c in text):
        raise ValueError("dep_profile: printable characters only (no control characters)")
    lines = [ln.rstrip() for ln in text.split("\n")]
    while lines and not lines[-1]:
        lines.pop()
    if len(lines) > DEP_PROFILE_MAX_LINES:
        raise ValueError(f"dep_profile: at most {DEP_PROFILE_MAX_LINES} lines")
    seen_version = seen_default = False
    rules = 0
    for no, ln in enumerate(lines, 1):
        try:
            toks = _dep_tokens(ln)
            if not toks:
                continue
            head, rest = toks[0][0], toks[1:]
            if not seen_version:
                if head != "version" or [t for t, _ in rest] != ["1"]:
                    raise ValueError("the first line must be: version 1")
                seen_version = True
                continue
            if head == "version":
                raise ValueError("version comes once, first")
            if head == "buffer":
                continue
            if head == "image":
                acts = {"policy": _DEP_ACTIONS["policy"], "when": _DEP_ACTIONS["when"]}
                pairs = _dep_pairs(rest, {**_DEP_SELECTORS, **acts}, "key")
                if "policy" not in pairs:
                    raise ValueError("an image rule needs policy=")
                if not set(pairs) - set(acts):
                    raise ValueError("an image rule needs a selector (name=, sig=, ord=, ...)")
                rules += 1
                if rules > 4096:
                    raise ValueError("at most 4096 rules")
            elif head == "default":
                if seen_default:
                    raise ValueError("only one default line")
                pairs = _dep_pairs(rest, _DEP_ACTIONS, "key")
                if "policy" not in pairs:
                    raise ValueError("default needs policy=")
                seen_default = True
            elif head == "recon":
                pairs = _dep_pairs(rest, _DEP_RECON_KEYS, "key")
                if not {"sig", "ord", "class"} <= set(pairs):
                    raise ValueError("recon needs sig=, ord= and class=")
            else:
                raise ValueError(f"unknown directive {head[:30]!r}")
        except ValueError as e:
            raise ValueError(f"dep_profile line {no}: {e}") from None
    if not seen_version:
        raise ValueError("dep_profile: the first line must be: version 1")
    return "\n".join(lines) + "\n"


def dep_profile_path(key: str, text: str, dep_dir: str = DEP_PROFILE_DIR) -> str:
    """Where the daemon puts one game's profile file: named by a hash of the game key and the text, so a changed
    text is a new file (a game running now keeps reading the one it opened) and the name holds no user input."""
    h = hashlib.sha256(f"{key}\0{text}".encode("utf-8", "replace")).hexdigest()[:16]
    return f"{dep_dir.rstrip('/')}/wdb-dep-{h}.txt"


# ----------------------------------------------------------------------------- per-game profiles
# settings "baconator.profiles": {key: profile}, key = the Steam app id when known, else the executable name. A profile
# names the processes it applies to and overrides only the settings it holds; the rest come from the global settings.
# render_conf writes each as a "[process <names>]" block of the layer's config file (wdb/docs/MEAT3.md section 2.1).
PROFILE_MODES = ("off",) + MODES
# The settings a profile may override (the global setting of the same key is the default), and their layer knobs.
PROFILE_KNOBS = {"mode": "WDB_MODE", "pattern": "WDB_AFR_PATTERN", "exec": "WDB_AFR_EXEC", "hud": "WDB_HUD",
                 "depth": "WDB_AFR_DEPTH", "pace": "WDB_AFR_PACE", "pace_policy": "WDB_AFR_PACE_POLICY",
                 "latency": "WDB_AFR_LATENCY", "latency_site": "WDB_AFR_LATENCY_SITE",
                 "present_queue": "WDB_AFR_PRESENT_QUEUE", "report": "WDB_AFR_REPORT",
                 "depsync": "WDB_AFR_DEPSYNC", "audit": "WDB_AFR_AUDIT", "vsync": "WDB_VSYNC",
                 "history": "WDB_AFR_HISTORY"}
# "dep_profile" is the game's dependency profile: a text of rules (wdb/docs/stage2b/P6-depsync-audit.md section 4).
# The layer reads it from a file (WDB_AFR_PROFILE=<path>), so the daemon writes the text to DEP_PROFILE_DIR and the
# game's block names that file (dep_profile_path). Only per game: it names the game's own images.
PROFILE_FIELDS = ("name", "processes", "enabled") + tuple(PROFILE_KNOBS) + ("dep_profile",)
MAX_PROFILES = 64
MAX_PROFILE_PROCESSES = 8
_PROFILE_KEY_RE = re.compile(r"[0-9]{1,12}|[A-Za-z0-9._ +-]{1,64}")
_PROFILE_NAME_MAX = 80


def profile_key(key: Any) -> str:
    """A profile's key, checked: a Steam app id or an executable name (the characters a process name may hold)."""
    if isinstance(key, int) and not isinstance(key, bool):
        key = str(key)
    if not isinstance(key, str) or _CONTROL_RE.search(key) or not _PROFILE_KEY_RE.fullmatch(key.strip()):
        raise ValueError(f"profile key {str(key)[:70]!r}: expected a Steam app id or an executable name "
                         "(1-64 of A-Z a-z 0-9 . _ space + -)")
    return key.strip()


def _profile_field(key: str, value: Any) -> Any:
    if key == "name":
        if not isinstance(value, str) or _CONTROL_RE.search(value) or len(value.strip()) > _PROFILE_NAME_MAX:
            raise ValueError(f"name: expected up to {_PROFILE_NAME_MAX} printable characters")
        return value.strip()
    if key == "processes":
        try:
            names = _games(value)
        except ValueError as e:
            raise ValueError(str(e).replace("games:", "processes:", 1)) from None
        if not names:
            raise ValueError("processes: a profile needs at least one process name (the game's .exe under Proton)")
        if len(names) > MAX_PROFILE_PROCESSES:
            raise ValueError(f"processes: at most {MAX_PROFILE_PROCESSES} names")
        return names
    if key == "enabled":
        return _bool(key, value)
    if key == "mode":
        return _choice(key, value, PROFILE_MODES)
    if key == "dep_profile":
        return parse_dep_profile(value)
    if key in PROFILE_KNOBS:
        return _coerce(key, value)
    raise ValueError(f"{str(key)[:40]}: not a profile setting (profile settings are {', '.join(PROFILE_FIELDS)})")


def validate_profile(patch: Any, current: Optional[dict] = None) -> dict:
    """A client's profile patch over `current` (the stored profile, or None for a new one) -> the profile, or
    ValueError naming every bad field. A field given as None (or "") goes back to the global setting; name,
    processes and enabled cannot be removed. All or nothing."""
    if not isinstance(patch, dict):
        raise ValueError("profile must be an object of setting: value")
    out = dict(current or {})
    errors: list = []
    for key, value in patch.items():
        if (key in PROFILE_KNOBS or key == "dep_profile") and (value is None or value == ""):
            out.pop(key, None)
            continue
        try:
            out[key] = _profile_field(key, value)
        except ValueError as e:
            errors.append(str(e))
    if "processes" not in out and not errors:
        errors.append("processes: a profile needs at least one process name (the game's .exe under Proton)")
    if errors:
        raise ValueError("; ".join(errors))
    out.setdefault("name", "")
    out.setdefault("enabled", True)
    return {k: out[k] for k in PROFILE_FIELDS if k in out}


def normalise_profiles(section: Any, problems: Optional[list] = None) -> dict:
    """The stored profiles, each re-validated; one that does not validate (hand-edited file) is left out whole, so
    render_conf never writes half of it. A setting this version does not know (saved by a newer meat3d) is left out
    alone, and the rest of the profile kept. What was left out is appended to `problems` when given."""
    raw = section.get("profiles") if isinstance(section, dict) else None
    out: dict = {}
    if not isinstance(raw, dict):
        return out
    for key, prof in raw.items():
        try:
            k = profile_key(key)
            if isinstance(prof, dict):
                unknown = [str(x)[:40] for x in prof if x not in PROFILE_FIELDS]
                if unknown:
                    prof = {x: v for x, v in prof.items() if x in PROFILE_FIELDS}
                    if problems is not None:
                        problems.append(f"baconator.profiles.{str(key)[:40]}: {', '.join(unknown)} not known to this "
                                        "version; left out")
            out[k] = validate_profile(prof)
        except ValueError as e:
            if problems is not None:
                problems.append(f"baconator.profiles.{str(key)[:40]} in the config is not valid ({e}); left out")
        if len(out) >= MAX_PROFILES:
            break
    return out


def profile_block(key: str, prof: dict, dep_dir: str = DEP_PROFILE_DIR) -> list:
    """The config-file lines of one (validated) profile: its header, then the knobs it sets. A profile that is off
    (enabled false, or mode off) writes WDB_MODE=off: the layer knows no such mode and runs as a pass-through with
    recon not installed; its HUD is switched off too. One that is on names its processes in WDB_PROCESS, so the
    global games list cannot filter it out."""
    lines = [f"# profile {key}", f"[process {','.join(prof['processes'])}]"]
    if not prof.get("enabled", True) or prof.get("mode") == "off":
        return lines + ["WDB_MODE=off", "WDB_HUD=0"]
    lines.append(f"WDB_PROCESS={','.join(prof['processes'])}")
    for key_, knob in PROFILE_KNOBS.items():
        if key_ not in prof:
            continue
        v = prof[key_]
        if key_ == "hud" and v == "off":
            v = "0"
        if key_ == "depth" and v == "auto":
            v = ""                          # empty is the layer's own default (2 with exec=owner, 0 with both)
        if key_ == "depsync" and v == "auto":
            v = ""                          # empty is the layer's default auto, not a given one (ruling 54: a given auto
                                            # turns on measure-only selection and per-frame AFR_DEP lines where nothing is copied)
        lines.append(f"{knob}={v}")
    if prof.get("dep_profile"):
        lines.append(f"WDB_AFR_PROFILE={dep_profile_path(key, prof['dep_profile'], dep_dir)}")
    return lines


def dep_profile_files(settings: Any, dep_dir: str = DEP_PROFILE_DIR) -> dict:
    """{path: text} of the dependency profile files render_conf's blocks name (an active profile only: an
    off profile writes no WDB_AFR_PROFILE line)."""
    out: dict = {}
    for key, prof in normalise_profiles(settings).items():
        if prof.get("dep_profile") and prof.get("enabled", True) and prof.get("mode") != "off":
            out[dep_profile_path(key, prof["dep_profile"], dep_dir)] = prof["dep_profile"]
    return out


def match_profile(profiles: dict, tokens: list) -> str:
    """The key of the profile whose block wins for a process with these tokens (executable path, argv), or "".
    The layer applies every matching block in file order, later lines winning; render_conf writes them sorted by
    key, so the last match is the one that set the knobs it holds."""
    hit = ""
    for key in sorted(profiles):
        names = (profiles[key] or {}).get("processes") or []
        if names and filter_matches(names, tokens):
            hit = key
    return hit


def profile_command(req: dict, profiles: dict) -> tuple:
    """baconator_profile_set / baconator_profile_del (daemon and mock alike): (key, the profile to store, or None to
    delete it). ValueError for a bad request. `profiles` are the stored (normalised) profiles."""
    cmd = req.get("cmd")
    key = profile_key(req.get("key"))
    if cmd == "baconator_profile_del":
        if key not in profiles:
            raise ValueError(f"no profile {key!r}")
        return key, None
    if key not in profiles and len(profiles) >= MAX_PROFILES:
        raise ValueError(f"at most {MAX_PROFILES} profiles")
    return key, validate_profile(req.get("profile"), profiles.get(key))


def profile_patch(key: str, prof: Optional[dict]) -> dict:
    """The config.update_user patch storing `prof` under `key` (None deletes it): every field the profile does not
    hold is sent as None, so the deep merge drops what an earlier version held."""
    if prof is None:
        return {"baconator": {"profiles": {key: None}}}
    return {"baconator": {"profiles": {key: {f: prof.get(f) for f in PROFILE_FIELDS}}}}


_BAD_PATH_CHARS = "\n\r\"'$`\\ #"


def check_config_path(config_file: str) -> str:
    """The layer's config path, or ValueError when it would break the shell line or the environment.d file."""
    cfg = str(config_file or "")
    if not cfg or any(c in cfg for c in _BAD_PATH_CHARS):
        raise ValueError("the layer's config path must not be empty or contain spaces, quotes, #, $ or backslashes")
    return cfg


def launch_options(config_file: str = CONFIG_FILE) -> str:
    """The Steam launch options line (the one builder; meat3.osd.baconator re-exports it)."""
    return f"WDB_ENABLE=1 WDB_CONFIG={check_config_path(config_file)} %command%"


# ----------------------------------------------------------------------------- GPUs and the pair
def _short(name: str) -> str:
    """'AMD Radeon RX 9070 XT' -> 'RX 9070 XT' for the pairing sentence."""
    s = (name or "").strip()
    for p in ("AMD ", "Radeon "):
        if s.startswith(p):
            s = s[len(p):]
    return s or "GPU"


def choose_a(gpus: list, gpu_a: str = "") -> dict:
    """The card the layer takes as GPU A, by its own rule (choose_gpu_a in wdb/src/layer/mirror/policy.cpp, ruling 53;
    the kit's gpu_a_bdf in wdb/scripts/kit_gpus.sh is the third copy: tests/tools/test_pick_a_crosscheck.py makes
    the three agree). gpu_a when set ("knob"); else the only discrete GPU ("only_discrete"); several discrete ->
    the one with the most connected display connectors ("connected_display"), among equals the boot_vga one
    ("boot_vga_discrete"), else the lowest PCI address ("first_discrete"); none -> the boot_vga device
    ("boot_vga"), else the first ("first"). The boot display device is often the CPU's integrated GPU while
    games run on the discrete card. The layer decides among the devices the game's Vulkan instance lists;
    this predicts it from the PCI inventory (`connectors` per card: connected DRM connectors, sysfs_gpus).
    `ambiguous`: several discrete candidates, gpu_a not set and the display did not decide."""
    if gpu_a:
        return {"pci": gpu_a, "how": "knob", "candidates": [], "ambiguous": False}
    cards = sorted({g["pci"]: g for g in gpus if isinstance(g, dict) and g.get("pci")}.values(), key=lambda g: g["pci"])
    disc = [g for g in cards if not g.get("integrated")]
    cand = [g["pci"] for g in disc]
    if len(disc) == 1:
        return {"pci": disc[0]["pci"], "how": "only_discrete", "candidates": cand, "ambiguous": False}
    if disc:
        def conn(g: dict) -> int:
            n = g.get("connectors")
            return n if isinstance(n, int) and not isinstance(n, bool) and n > 0 else 0
        most = max(conn(g) for g in disc)
        pool = [g for g in disc if conn(g) == most]
        if most > 0 and len(pool) == 1:
            return {"pci": pool[0]["pci"], "how": "connected_display", "candidates": cand, "ambiguous": False}
        boot = [g for g in pool if g.get("boot_vga")]
        if boot:
            return {"pci": boot[0]["pci"], "how": "boot_vga_discrete", "candidates": cand, "ambiguous": True}
        return {"pci": pool[0]["pci"], "how": "first_discrete", "candidates": cand, "ambiguous": True}
    boot = [g for g in cards if g.get("boot_vga")]
    if boot:
        return {"pci": boot[0]["pci"], "how": "boot_vga", "candidates": [], "ambiguous": False}
    return {"pci": cards[0]["pci"] if cards else "", "how": "first", "candidates": [], "ambiguous": False}


def gpu_roles(g: dict, pair: dict) -> list:
    """["card A"] / ["card B"] (both on a one-card test) for an inventory entry, from pair(); [] otherwise. Two identical
    cards share one name: the role and the PCI address are what tell them apart on the page."""
    pci = g.get("pci") if isinstance(g, dict) else None
    if not isinstance(pci, str) or not pci or not isinstance(pair, dict):
        return []
    return [f"card {k.upper()}" for k in ("a", "b") if pair.get(k) == pci]


def pair(gpus: list, settings: dict) -> dict:
    """The two GPUs the layer will use with these settings, and a sentence for the UI. `a_how`, `a_candidates`
    and `a_ambiguous` say how A was chosen (choose_a)."""
    res = _pair(gpus, settings)
    ch = choose_a(gpus, settings.get("gpu_a") or "")
    res.update({"a_how": ch["how"], "a_candidates": ch["candidates"], "a_ambiguous": ch["ambiguous"]})
    return res


def _pair(gpus: list, settings: dict) -> dict:
    by_pci = {g["pci"]: g for g in gpus if isinstance(g, dict) and g.get("pci")}
    same = bool(settings.get("same_device"))
    want_a, want_b = settings.get("gpu_a") or "", settings.get("gpu_b") or ""
    ch = choose_a(gpus, want_a)
    a = ch["pci"]
    if not a:
        return {"a": "", "b": "", "ok": False, "reason": "No GPU found"}
    if not want_a and ch["how"] in ("boot_vga", "first") and not same:
        vendor = " AMD" if by_pci.get(a, {}).get("vendor") == AMD_VENDOR else ""
        return {"a": a, "b": "", "ok": False,
                "reason": f"Only an integrated{vendor} GPU found: alternate-frame rendering needs two discrete cards"}
    ga = by_pci.get(a)
    if ga is None:
        return {"a": a, "b": want_b, "ok": False, "reason": f"GPU A ({a}) is not in this machine"}
    b = want_b
    if not b:
        if same:
            b = a
        else:
            twin = [g for g in gpus if g.get("pci") != a and g.get("vendor") == ga.get("vendor")
                    and g.get("device") == ga.get("device")]
            b = twin[0]["pci"] if twin else ""
    model = _short(ga.get("name", ""))
    if same:
        return {"a": a, "b": b, "ok": True,
                "reason": f"Test with one card: A and B are two devices on the same {model}"}
    if not b:
        if len(by_pci) <= 1:
            return {"a": a, "b": "", "ok": False,
                    "reason": "Only one GPU: alternate-frame rendering needs a second, identical card"}
        return {"a": a, "b": "", "ok": False,
                "reason": f"Only one {model}: alternate-frame rendering needs a second, identical card"}
    gb = by_pci.get(b)
    if gb is None:
        return {"a": a, "b": b, "ok": False, "reason": f"GPU B ({b}) is not in this machine"}
    if b == a:
        return {"a": a, "b": b, "ok": False,
                "reason": "GPU A and GPU B are the same card: pick another for B, or use Test with one card"}
    if (gb.get("vendor"), gb.get("device")) != (ga.get("vendor"), ga.get("device")):
        return {"a": a, "b": b, "ok": False, "reason": "GPU B is a different model from GPU A"}
    return {"a": a, "b": b, "ok": True, "reason": f"Two {model} found"}


# AMD integrated GPUs (meat3/backends/amdgpu.py DEVICE_NAMES, the iGPU / APU entries): the sysfs fallback
# has no gpu_metrics to tell an APU from a card.
_AMD_IGPU_IDS = {0x164E, 0x13C0, 0x15BF, 0x15C8, 0x150E, 0x1586, 0x1681, 0x1638, 0x1636, 0x163F}


def _read_small(path: str, limit: int = 4096) -> Optional[str]:
    try:
        with open(path, "rb") as f:
            return f.read(limit).decode("ascii", errors="replace").strip()
    except OSError:
        return None


def _connected_connectors(dev_dir: str) -> int:
    """Connected display connectors of a PCI display device: <dev>/drm/cardN/cardN-*/status reading "connected"
    (the same count as the layer's enumerate_gpus and the kit's kit_connected_by_card)."""
    n = 0
    try:
        cards = sorted(os.listdir(os.path.join(dev_dir, "drm")))[:32]
    except OSError:
        return 0
    for card in cards:
        if not re.fullmatch(r"card[0-9]+", card):
            continue
        try:
            cons = sorted(os.listdir(os.path.join(dev_dir, "drm", card)))[:64]
        except OSError:
            continue
        for con in cons:
            if con.startswith(card + "-") and _read_small(os.path.join(dev_dir, "drm", card, con, "status")) == "connected":
                n += 1
    return n


def sysfs_gpus(sys_root: str = "/sys") -> list:
    """Every PCI display-class device (class 0x03xxxx), from sysfs alone: the fallback for cards no
    backend claimed. Names are generic; the daemon puts the backends' names over them."""
    base = os.path.join(sys_root, "bus", "pci", "devices")
    out = []
    try:
        entries = sorted(os.listdir(base))[:512]
    except OSError:
        return []
    for e in entries:
        if not _PCI_RE.fullmatch(e):
            continue
        d = os.path.join(base, e)
        cls = (_read_small(os.path.join(d, "class")) or "").lower()
        if not cls.startswith("0x03"):
            continue
        vendor = (_read_small(os.path.join(d, "vendor")) or "").lower()
        device = (_read_small(os.path.join(d, "device")) or "").lower()
        try:
            driver = os.path.basename(os.readlink(os.path.join(d, "driver")))
        except OSError:
            driver = ""
        try:
            dev_id = int(device, 16)
        except ValueError:
            dev_id = -1
        integrated = (vendor == AMD_VENDOR and dev_id in _AMD_IGPU_IDS) or \
                     (vendor == "0x8086" and e.endswith(":00:02.0"))     # Intel's iGPU sits at 00:02.0
        out.append({"pci": e, "name": f"PCI display device [{vendor[2:]}:{device[2:]}]", "vendor": vendor,
                    "device": device, "driver": driver,
                    "boot_vga": _read_small(os.path.join(d, "boot_vga")) == "1", "integrated": integrated,
                    "connectors": _connected_connectors(d)})
    return out


def layer_info(root: str = "/") -> dict:
    """Is the layer installed system-wide (section 6 paths), and which version the manifest names."""
    for lib, man in LAYER_PATHS:
        lp, mp = os.path.join(root, lib.lstrip("/")), os.path.join(root, man.lstrip("/"))
        has_lib, has_man = os.path.isfile(lp), os.path.isfile(mp)
        if not (has_lib or has_man):
            continue
        version = ""
        if has_man:
            try:
                with open(mp, "rb") as f:
                    doc = json.loads(f.read(65536).decode("utf-8", errors="replace"))
                v = (doc.get("layer") or {}).get("implementation_version", "")
                version = str(v)[:32] if isinstance(v, (str, int)) else ""
            except (OSError, ValueError, AttributeError):
                version = ""
        return {"installed": has_lib and has_man, "library": lib if has_lib else "",
                "manifest": man if has_man else "", "version": version}
    return {"installed": False, "library": "", "manifest": "", "version": ""}


def game_switch_state(game: dict, on: bool, profiles: dict, on_for_s: Optional[float] = None) -> tuple:
    """(with_it, why) for one running game: whether it renders on two GPUs now and, when not, why in one line.

    on_for_s: seconds since the switch last went On (None when unknown, e.g. after a daemon restart). A game older
    than that started while the switch was Off: the layer read WDB_MODE=off then, and only a restart changes that
    (unless the layer reports live=on again)."""
    if not on:
        return False, "off by the switch"
    prof = profiles.get(game.get("profile") or "") if isinstance(profiles, dict) else None
    if isinstance(prof, dict) and (not prof.get("enabled", True) or prof.get("mode") == "off"):
        return False, "off by its profile"
    live = game.get("live")
    if live in ("off", "off_restart_needed") or (game.get("afr") == "off" and
                                                 game.get("off_reason") == OFF_REASONS["live_off"]):
        return False, "the layer dropped it to one GPU when the switch went Off: restart the game"
    since = game.get("since_s")
    if (live != "on" and on_for_s is not None and isinstance(since, (int, float)) and since > on_for_s + 2
            and game.get("afr") != "on"):
        return False, "started while the switch was Off: restart the game"
    if game.get("afr") == "off":
        reason = str(game.get("off_reason") or "no reason given")
        return False, "the layer turned itself off: " + reason
    if game.get("mode") in ("recon", "mirror"):
        return True, game["mode"] + " mode (one GPU renders)"
    return True, ""


def switch_line(on: bool, games: list) -> str:
    """The one line under the switch: "On: 2 games running with it" / "Off" / "Off for <game> until it is restarted"."""
    if not on:
        return "Off"
    stuck = [g for g in games if isinstance(g, dict) and not g.get("with_it") and "restart" in str(g.get("why"))]
    if stuck:
        names = ", ".join(str(g.get("exe") or "?")[:40] for g in stuck[:3])
        return f"Off for {names} until it is restarted" if len(stuck) == 1 else \
            f"Off for {names} until they are restarted"
    n = sum(1 for g in games if isinstance(g, dict) and g.get("with_it"))
    return f"On: {n} game{'' if n == 1 else 's'} running with it"


def body(settings: dict, accepted: bool, can_write: bool, layer: dict, gpus: list, games: list,
         config_file: str = CONFIG_FILE, on_for_s: Optional[float] = None, clocks: Optional[dict] = None) -> dict:
    """The baconator_get response (daemon and mock alike). clocks: the clock hold's status (ClockHold.status())."""
    s = normalise(settings)
    try:
        line = launch_options(config_file)
    except ValueError:
        line = ""                       # the front ends then build the fixed line themselves
    profiles = normalise_profiles(settings)
    on = switch_on(settings) if isinstance(settings, dict) and SWITCH_KEY in settings else False
    out_games = []
    for g in games:
        g = dict(g)
        g["with_it"], g["why"] = game_switch_state(g, on, profiles, on_for_s)
        out_games.append(g)
    return {"ok": True, "accepted": bool(accepted), "can_write": bool(can_write), "settings": s,
            "profiles": profiles,
            "config_file": config_file, "launch_options": line, "layer": dict(layer),
            "gpus": [dict(g) for g in gpus], "pair": pair(gpus, s), "games": out_games,
            "switch": {"on": on, "line": switch_line(on, out_games)},
            "clocks": dict(clocks) if isinstance(clocks, dict) else
            {"active": False, "cards": [], "line": "Off: the cards' clocks follow their own power management"}}


# ----------------------------------------------------------------------------- the layer's log
# Only these messages are read (MEAT3.md section 4.5); everything else in the log is skipped unparsed.
TAGS = ("AFR_INIT", "AFR_OFF", "AFR_STATS", "MIRROR_STATS", "MIRROR_TOPOLOGY", "MIRROR_B_DEGRADED",
        "MIRROR_B_LOST", "MIRROR_FALLBACK", "HUD_LAYER", "AFR_PACE", "AFR_LAT", "AFR_RESULTS", "AFR_DEP_TOTAL",
        # wave 3: the pacer's policy, the frame-start gate, dependency synchronisation, which card became A, the NVML source
        "AFR_PACE_INIT", "AFR_GATE", "AFR_DEP_SYNC_TOTAL", "MIRROR_GPU_SELECT", "HUD_SOURCE")
MAX_LINE = 8192                 # the layer cuts its lines at 4352 bytes; anything longer is not one of them
# <CLOCK_MONOTONIC ns> T<tid>/<thread name> <LEVEL> <message>; the layer turns spaces in thread names into _
_LINE_RE = re.compile(r"^(\d{1,20}) T\d{1,10}/\S{1,64} (ERROR|WARN|INFO|DEBUG|TRACE) (.*)$")
_KV_RE = re.compile(r'([A-Za-z_][A-Za-z0-9_]{0,63})=("[^"]*"|\S*)')
INACTIVE_MARK = "process filter: INACTIVE"

OFF_REASONS = {
    "none": "",
    "record_only": "device B only records (one card with a shared address space)",
    "hetero": "GPU B is not identical to GPU A",
    "no_b": "device B could not be brought up",
    "b_degraded": "device B failed; GPU A renders every frame",
    "proxy": "the copies of the game's images on GPU B could not be made",
    "usage": "the game's swapchain does not allow the copy back to GPU A",
    "format": "the game's swapchain format is not supported",
    "handover": "a frame handover from GPU B failed",
    "b_incomplete": "too many frames could not be recorded completely on GPU B",
    "internal": "the layer could not make its own objects",
    "live_off": "the switch went Off (WDB_LIVE=off)",
}


class Record(NamedTuple):
    ns: int
    level: str
    tag: str
    fields: dict


def split_line(line: str) -> Optional[tuple]:
    """(ns, level, message) of a layer log line, or None."""
    if len(line) > MAX_LINE:
        return None
    m = _LINE_RE.match(line.rstrip("\r\n"))
    if not m:
        return None
    return int(m.group(1)), m.group(2), m.group(3)


def parse_line(line: str) -> Optional[Record]:
    """One of the TAGS lines -> Record; any other line (or a malformed one) -> None."""
    sp = split_line(line)
    if sp is None:
        return None
    ns, level, msg = sp
    tag, _, rest = msg.partition(" ")
    if tag not in TAGS or not rest:
        return None
    fields: dict = {}
    for k, v in _KV_RE.findall(rest):
        if len(v) >= 2 and v[0] == '"' and v[-1] == '"':
            v = v[1:-1]
        fields[k] = v
    return Record(ns, level, tag, fields)


def _int(v: Any) -> Optional[int]:
    if isinstance(v, str) and 0 < len(v) <= 20 and v.isdigit():
        return int(v)
    return None


def _float(v: Any) -> Optional[float]:
    if not isinstance(v, str) or not 0 < len(v) <= 24:
        return None
    try:
        f = float(v)
    except ValueError:
        return None
    return f if f == f and abs(f) < 1e15 else None


def _word(v: Any, allowed: tuple) -> Optional[str]:
    return v if isinstance(v, str) and v in allowed else None


def off_reason_text(code: Any) -> str:
    if not isinstance(code, str):
        return ""
    if code in OFF_REASONS:
        return OFF_REASONS[code]
    return re.sub(r"[^A-Za-z0-9_.:-]", "_", code)[:64]        # a newer layer's reason, shown as it is


GAME_FIELDS = ("mode", "afr", "off_reason", "b_state", "frame", "fps_a", "fps_b", "handovers", "handover_fail",
               "handover_ms_p50", "handover_ms_p99", "skipped_pct", "verify_mismatch",
               # Stage 2b, appended (contract: names never change). AFR_STATS: deferred depth, transport rung in use,
               # present thread, late results, frames queued (window mean of depth_hist), megabytes (10^6 bytes) handed
               # over per frame and per second, share of command buffers run on both devices.
               "depth", "transport", "pt", "late_results", "queued_avg", "mb_frame", "mb_s", "both_pct",
               # AFR_PACE (the busiest device): hold p99, interval unevenness (% of the mean interval, 0 = even), interval p50 / p99
               "pace_hold_ms", "pace_uneven_pct", "pace_ft_ms_p50", "pace_ft_ms_p99",
               # AFR_LAT: frame age (first submit to release) over the last second, its split, age added by AFR
               "age_p50_ms", "age_p99_ms", "age_render_ms", "age_queue_ms", "age_xfer_ms", "age_hold_ms",
               "age_other_ms", "age_added_ms",
               # AFR_RESULTS: the reason most work ran on both devices, its share of all such work (%)
               "both_top", "both_top_pct",
               # AFR_DEP_TOTAL (recon): median observed dependency bytes per frame, MB: what persists from frame to frame
               "dep_mb_frame",
               # wave 3. AFR_PACE_INIT: the pacer's policy (release | image). AFR_PACE: unevenness of the intervals at which
               # the images were complete (% of the mean, 0 = even; the on-screen cadence, from img_alt_pm). AFR_GATE: the
               # site the frame-start gate uses (present | token | none) and the share of its decisions that delayed a
               # frame. AFR_DEP_SYNC_TOTAL: megabytes and milliseconds per synchronisation between the devices (one per
               # frame whose next frame belongs to the other device). MIRROR_GPU_SELECT: which card became device A
               # (index, PCI address, name, the rule that chose it). HUD_SOURCE: the NVML source ("ok" or "unavailable:<why>").
               "pace_policy", "img_uneven_pct", "gate_site", "gate_delayed_pct", "sync_mb_frame", "sync_ms_frame",
               "gpu_a_index", "gpu_a_bdf", "gpu_a_name", "gpu_a_how", "hud_nvml",
               # AFR_STATS live=on|off (the layer's WDB_LIVE, the master switch's live half): off = dropped to one GPU
               "live")
_NAME_RE = re.compile(r"[a-z][a-z0-9_]{0,31}")
_SPLIT_PARTS = ("render", "queue", "xfer", "hold", "other")


class GameState:
    """What the log lines of one game add up to. Fields the log has not produced yet stay None."""

    def __init__(self):
        for f in GAME_FIELDS:
            setattr(self, f, None)
        self.inactive = False             # the layer's process filter left this process alone
        self._afr_seen = False
        self._prev: Optional[tuple] = None     # (ns, frames_a, frames_b) of the last AFR_STATS
        self._prev_bytes: Optional[tuple] = None    # (ns, handover_bytes)
        self._prev_hist: Optional[tuple] = None     # depth_hist counts of the last AFR_STATS
        self._pace: dict = {}                  # dev -> (releases, fields) of its last AFR_PACE
        self._gate: dict = {}                  # dev -> (decisions, fields) of its last AFR_GATE
        self._sync: dict = {}                  # dev -> (syncs, fields) of its last AFR_DEP_SYNC_TOTAL

    def feed_line(self, line: str) -> None:
        sp = split_line(line)
        if sp is not None and sp[2].startswith(INACTIVE_MARK):
            self.inactive = True
            return
        rec = parse_line(line)
        if rec is not None:
            self.feed(rec)

    def feed(self, rec: Record) -> None:
        f, tag = rec.fields, rec.tag
        if tag in ("AFR_STATS", "MIRROR_STATS"):
            # the layer's WDB_LIVE (wdb/docs/MEAT3.md section 9): on | off | off_restart_needed
            live = _word(f.get("live"), LIVE_STATES)
            if live is not None:
                self.live = live
        if tag in ("AFR_INIT", "AFR_OFF", "AFR_STATS"):
            self.mode, self._afr_seen = "afr", True
            if tag != "AFR_OFF":
                self._afr_extra(f)
            state = "off" if tag == "AFR_OFF" else _word(f.get("state"), ("on", "off"))
            if state is not None:
                self.afr = state
                reason = f.get("reason") if tag != "AFR_STATS" else f.get("off_reason")
                self.off_reason = "" if state == "on" else off_reason_text(reason)
            if tag == "AFR_STATS":
                self._afr_stats(rec)
        elif tag == "AFR_PACE":
            self._afr_pace(f)
        elif tag == "AFR_PACE_INIT":
            v = f.get("policy")
            if isinstance(v, str) and _NAME_RE.fullmatch(v):
                self.pace_policy = v
        elif tag == "AFR_GATE":
            self._afr_gate(f)
        elif tag == "AFR_DEP_SYNC_TOTAL":
            self._afr_sync(f)
        elif tag == "MIRROR_GPU_SELECT":
            self._gpu_select(f)
        elif tag == "HUD_SOURCE":
            self._hud_source(f)
        elif tag == "AFR_LAT":
            self._afr_lat(f)
        elif tag == "AFR_RESULTS":
            self._afr_results(f)
        elif tag == "AFR_DEP_TOTAL":
            v = _int(f.get("obs_p50"))
            if v is not None:
                self.dep_mb_frame = round(v / 1e6, 2)
        elif tag == "MIRROR_STATS":
            if self.mode is None:
                self.mode = "mirror"
            self.b_state = _word(f.get("b_state"), ("healthy", "degraded", "lost", "-")) or self.b_state
            if not self._afr_seen:
                self.verify_mismatch = _int(f.get("verify_mismatch"))
        elif tag == "MIRROR_TOPOLOGY":
            if self.mode is None:
                self.mode = "mirror"
        elif tag == "MIRROR_B_DEGRADED":
            self.b_state = "degraded"
        elif tag == "MIRROR_B_LOST":
            self.b_state = "lost"
        elif tag == "MIRROR_FALLBACK":
            if f.get("action") == "pass_through":
                self.b_state = "-"
        elif tag == "HUD_LAYER":
            # before the layer's E1 work HUD_LAYER says mode=recon under WDB_MODE=afr: AFR_* lines win
            m = _word(f.get("mode"), MODES)
            if m is not None and (self.mode is None or m == "afr") and not self._afr_seen:
                self.mode = m
            self.b_state = _word(f.get("b_state"), ("healthy", "degraded", "lost", "-")) or self.b_state

    def _afr_extra(self, f: dict) -> None:
        """Fields AFR_INIT and AFR_STATS share (depth, transport); absent in a layer that predates them."""
        v = _int(f.get("depth"))
        if v is not None and v <= 16:
            self.depth = v
        t = f.get("transport")
        if isinstance(t, str) and _NAME_RE.fullmatch(t):
            self.transport = t

    @staticmethod
    def _us_ms(v: Any) -> Optional[float]:
        x = _int(v)
        return None if x is None else round(x / 1000.0, 3)

    def _afr_pace(self, f: dict) -> None:
        dev = f.get("dev") if isinstance(f.get("dev"), str) and len(f["dev"]) <= 8 else "D?"
        rel = _int(f.get("releases")) or 0
        if len(self._pace) < 8 or dev in self._pace:
            self._pace[dev] = (rel, f)
        f = max(self._pace.values(), key=lambda x: x[0])[1]     # the device that presents most
        n, pm = _int(f.get("img_n")), _int(f.get("img_alt_pm"))
        if n and pm is not None:                     # cumulative, so it is read even when the window is empty
            self.img_uneven_pct = round(pm / 10.0, 1)
        win = _int(f.get("win_releases"))
        if win is not None and win == 0:
            return                                   # nothing released since the last line: keep the last window
        pre = "win_" if "win_releases" in f else ""
        for key, src in (("pace_hold_ms", pre + "hold_us_p99"), ("pace_ft_ms_p50", pre + "ft_us_p50"),
                         ("pace_ft_ms_p99", pre + "ft_us_p99")):
            v = self._us_ms(f.get(src))
            if v is not None:
                setattr(self, key, v)
        pm = _int(f.get(pre + "alt_pm"))
        if pm is not None:
            self.pace_uneven_pct = round(pm / 10.0, 1)

    @staticmethod
    def _busiest(table: dict, dev: Any, n: int, f: dict) -> dict:
        dev = dev if isinstance(dev, str) and len(dev) <= 8 else "D?"
        if len(table) < 8 or dev in table:
            table[dev] = (n, f)
        return max(table.values(), key=lambda x: x[0])[1]

    def _afr_gate(self, f: dict) -> None:
        dec, gated = _int(f.get("decisions")), _int(f.get("gated"))
        f = self._busiest(self._gate, f.get("dev"), dec or 0, f)
        site = f.get("site")
        if isinstance(site, str) and _NAME_RE.fullmatch(site):
            self.gate_site = site
        dec, gated = _int(f.get("decisions")), _int(f.get("gated"))
        if dec and gated is not None and gated <= dec:
            self.gate_delayed_pct = round(100.0 * gated / dec, 1)
        elif dec == 0:
            self.gate_delayed_pct = None

    def _afr_sync(self, f: dict) -> None:
        f = self._busiest(self._sync, f.get("dev"), _int(f.get("syncs")) or 0, f)
        syncs, nbytes, us = _int(f.get("syncs")), _int(f.get("bytes")), _int(f.get("us_avg"))
        if syncs is None:
            return
        if syncs and nbytes is not None:
            self.sync_mb_frame = round(nbytes / syncs / 1e6, 3)
        elif not syncs:
            self.sync_mb_frame = 0.0
        if us is not None:
            self.sync_ms_frame = round(us / 1000.0, 3)

    def _gpu_select(self, f: dict) -> None:
        a = _int(f.get("a"))
        if a is not None and a <= 64:
            self.gpu_a_index = a
        bdf = f.get("bdf")
        if isinstance(bdf, str) and (bdf == "-" or _PCI_RE.fullmatch(bdf)):
            self.gpu_a_bdf = "" if bdf == "-" else bdf
        name = f.get("name")
        if isinstance(name, str):
            self.gpu_a_name = _printable(name)[:64]
        how = f.get("how")
        if isinstance(how, str) and _NAME_RE.fullmatch(how):
            self.gpu_a_how = how

    def _hud_source(self, f: dict) -> None:
        if f.get("src") != "nvml":
            return                                   # the other sources and nvml_<query> lines are not read
        state = f.get("state")
        if state == "ok":
            self.hud_nvml = "ok"
        elif isinstance(state, str) and _NAME_RE.fullmatch(state):
            why = f.get("reason")
            self.hud_nvml = state + (":" + why if isinstance(why, str) and re.fullmatch(r"[A-Za-z0-9_.-]{1,40}", why) else "")

    def _afr_lat(self, f: dict) -> None:
        win = _int(f.get("win_frames"))
        if win is None or win > 0:                   # the window fields are cleared when printed
            for key, src in (("age_p50_ms", "win_k2rel_us_p50"), ("age_p99_ms", "win_k2rel_us_p99"),
                             ("age_added_ms", "win_added_us_p50")):
                v = self._us_ms(f.get(src))
                if v is not None:
                    setattr(self, key, v)
        wa, wb = _int(f.get("rec_a")) or 0, _int(f.get("rec_b")) or 0
        for part in _SPLIT_PARTS:
            num = den = 0.0
            for owner, w in (("a", wa), ("b", wb)):
                v = _int(f.get(f"{part}_{owner}_us_avg"))
                if v is not None and w > 0:
                    num, den = num + v * w, den + w
            if den:
                setattr(self, f"age_{part}_ms", round(num / den / 1000.0, 3))

    def _afr_results(self, f: dict) -> None:
        reasons = {}
        for k, v in f.items():
            n = _int(v)
            if k.startswith("both_") and n is not None and _NAME_RE.fullmatch(k[5:]):
                reasons[k[5:]] = n
        if not reasons:
            return
        total = sum(reasons.values())
        if total:
            top = max(reasons, key=lambda k: reasons[k])
            self.both_top, self.both_top_pct = top, round(100.0 * reasons[top] / total, 1)
        else:
            self.both_top, self.both_top_pct = "", 0.0

    def _afr_stats(self, rec: Record) -> None:
        f = rec.fields
        v = _word(f.get("pt"), ("on", "off"))
        if v is not None:
            self.pt = v
        v = _int(f.get("late_results"))
        if v is not None:
            self.late_results = v
        hist = f.get("depth_hist")
        if isinstance(hist, str) and re.fullmatch(r"[0-9]{1,15}(/[0-9]{1,15}){3}", hist):
            cur = tuple(int(x) for x in hist.split("/"))
            base = self._prev_hist if self._prev_hist and all(c >= b for c, b in zip(cur, self._prev_hist)) else (0,) * 4
            d = [c - b for c, b in zip(cur, base)]
            if sum(d):
                self.queued_avg = round(sum((i + 1) * n for i, n in enumerate(d)) / sum(d), 2)
            self._prev_hist = cur
        hb, ho = _int(f.get("handover_bytes")), _int(f.get("handovers"))
        if hb is not None and ho:
            self.mb_frame = round(hb / ho / 1e6, 3)
        if hb is not None:
            pb = self._prev_bytes
            if pb is not None and rec.ns - pb[0] >= 5e7 and hb >= pb[1]:
                self.mb_s = round((hb - pb[1]) / ((rec.ns - pb[0]) / 1e9) / 1e6, 2)
            if pb is None or rec.ns - pb[0] >= 5e7:
                self._prev_bytes = (rec.ns, hb)
        both, ae, as_ = _int(f.get("cbs_both")), _int(f.get("a_cbs_exec")), _int(f.get("a_cbs_skipped"))
        if None not in (both, ae, as_) and ae + as_:
            self.both_pct = round(100.0 * both / (ae + as_), 1)
        for key, src in (("frame", "frame"), ("handovers", "handovers"), ("handover_fail", "handover_fail"),
                         ("verify_mismatch", "verify_mismatch")):
            v = _int(f.get(src))
            if v is not None:
                setattr(self, key, v)
        for key, src in (("handover_ms_p50", "handover_us_p50"), ("handover_ms_p99", "handover_us_p99")):
            v = _float(f.get(src))
            if v is not None:
                setattr(self, key, round(v / 1000.0, 3))
        a_exec, a_skip, b_skip = _int(f.get("a_cbs_exec")), _int(f.get("a_cbs_skipped")), _int(f.get("b_cbs_skipped"))
        if None not in (a_exec, a_skip, b_skip):
            # every command buffer reaches A, executed or skipped; a render one is skipped by its non-owner
            total = a_exec + a_skip
            self.skipped_pct = round(100.0 * (a_skip + b_skip) / total, 1) if total else 0.0
        fa, fb = _int(f.get("frames_a")), _int(f.get("frames_b"))
        if fa is None or fb is None:
            return
        prev = self._prev
        if prev is not None:
            dt = (rec.ns - prev[0]) / 1e9
            if dt < 0.05:
                return                      # a destroy line right after a periodic one: keep the older base
            if fa >= prev[1] and fb >= prev[2]:
                self.fps_a = round((fa - prev[1]) / dt, 1)
                self.fps_b = round((fb - prev[2]) / dt, 1)
        self._prev = (rec.ns, fa, fb)

    def to_dict(self) -> dict:
        d = {f: getattr(self, f) for f in GAME_FIELDS}
        if d["afr"] is None and d["mode"] in ("recon", "mirror"):
            d["afr"] = "-"
        return d


# ----------------------------------------------------------------------------- finding games (/proc)
_LOG_LINK_RE = re.compile(r"/layer-[^/]{1,200}\.log$")
_STEAM_KEYS = (b"SteamAppId=", b"SteamGameId=")
_IGNORE_STEAM_APP = {"0", "769"}            # 769 = Steam's own helper runtime (as backends/l3apps.py)
_WINE_EXES = ("wine", "wine64", "wine-preloader", "wine64-preloader", "wineserver")
_LAYER_MARK = b"libVkLayer_wdb_afr"


def _read_bounded(path: str, limit: int) -> Optional[bytes]:
    try:
        with open(path, "rb") as f:
            return f.read(limit)
    except OSError:
        return None


def _printable(text: str) -> str:
    """Text from another user's process for a terminal or a UI: every non-printable character (C0 and C1
    controls such as CSI U+009B, bidi overrides) becomes '?'."""
    return "".join(c if c.isprintable() else "?" for c in text)


def _basename_lower(path: str) -> str:
    return re.split(r"[\\/]", path)[-1].lower()


def filter_matches(names: list, tokens: list) -> bool:
    """The layer's process filter (wdb/src/common/process_filter.cpp evaluate_filter): no names means every
    process; otherwise the basename of the executable or of any argv entry equals one of the names'
    basenames, case-insensitively."""
    wanted = {_basename_lower(n) for n in names if n}
    wanted.discard("")
    if not wanted:
        return True
    return any(t and _basename_lower(t) in wanted for t in tokens)


class _Proc:
    """A process with WDB_ENABLE=1: a candidate until the layer shows up in its maps, then a game."""
    __slots__ = ("pid", "start", "uid", "exe", "appid", "found", "game", "fd", "offset", "partial", "resync",
                 "next_fd_try", "fd_wait", "next_maps_try", "maps_wait", "filter_active", "state", "exe_id",
                 "log_fd", "log_link", "profile")

    def __init__(self, pid: int, start: int, exe: str, appid: str, found: float, uid: int = -1,
                 filter_active: Optional[bool] = None, exe_id: Optional[str] = None):
        self.pid, self.start, self.exe, self.appid, self.found = pid, start, exe, appid, found
        self.uid = uid
        self.exe_id = exe_id                        # the executable's path: an exec of another program changes it
        self.filter_active = filter_active          # None: meat3 cannot tell what the layer's filter decides
        self.game = False
        self.fd: Optional[int] = None
        self.offset = 0
        self.partial = b""
        self.resync = False
        self.next_fd_try = 0.0
        self.fd_wait = Scanner.FD_RETRY_S
        self.next_maps_try = 0.0
        self.maps_wait = Scanner.MAPS_RETRY_S
        self.state = GameState()
        self.log_fd = ""                            # the game's descriptor number of the log we follow, and its
        self.log_link = ""                          # link text then: the game still holding it means it still logs there
        self.profile = ""                           # the key of the per-game profile whose block applies, "" for none

    def close(self) -> None:
        if self.fd is not None:
            try:
                os.close(self.fd)
            except OSError:
                pass
            self.fd = None


def _undeleted(link: str) -> str:
    """A /proc magic link's text without the suffix the kernel adds once the file is unlinked (a binary updated on
    disk, a log removed) - still the same file."""
    return link[:-10] if link.endswith(" (deleted)") else link


def _execd(old: Optional[str], new: Optional[str]) -> bool:
    """The process runs another executable than when it was examined (an unreadable one proves nothing)."""
    return old is not None and new is not None and old != new


class Scanner:
    """Finds running processes that have the layer loaded and tails their logs, once per poll.

    Identity of a process is (pid, start time, executable path): an exec keeps the pid and the start time but
    makes it another program, with another environment and maybe no layer, so it is examined afresh. The path
    is the text of /proc/<pid>/exe (readlink builds it inside procfs; a stat would reach the executable's own
    filesystem, which may be a hung NFS or FUSE mount). An exec of the same program is seen through the log: the
    layer opens it close-on-exec, so a followed game that no longer holds the log descriptor we found is
    examined afresh too. A process without WDB_ENABLE=1 is remembered as not ours and not read again until
    then. The log is
    opened through /proc/<pid>/fd/<n> (the link text is a path in the game's container and may name
    another file on the host): pinned first with O_PATH, which
    opens no device, then required to be a regular file owned by the process's user, and only then
    re-opened read-only through that pinned descriptor, so the game cannot swap the fd in between."""

    MAX_NEW = 64                    # new processes whose environment is read per poll
    RECHECK_S = 30.0                # how long a candidate may take to load the layer
    READ_MAX = 256 * 1024           # log bytes read per game per poll
    RESYNC = 64 * 1024              # further behind than READ_MAX: start this far before the end
    ENV_MAX = 256 * 1024
    CMDLINE_MAX = 32 * 1024
    MAPS_MAX = 16 << 20             # per read of one maps file
    MAPS_BUDGET = 32 << 20          # maps bytes per poll, all candidates together
    MAPS_RETRY_S = 1.0              # a candidate's maps is re-read after 1, 2, 4, 8, 8 ... s, not every poll
    MAPS_RETRY_MAX = 8.0
    MAX_FDS = 4096                  # fd entries looked at per attempt to find the log
    FD_RETRY_S = 2.0                # a game without a log is looked at again after 2, 4, 8 ... 60 s
    FD_RETRY_MAX = 60.0
    MAX_GAMES = 32
    MAX_PER_USER = 16               # candidates and games one user may have followed at a time

    def __init__(self, proc_root: str = "/proc", clock: Callable[[], float] = time.monotonic,
                 self_pid: Optional[int] = None):
        self.proc = proc_root
        self.clock = clock
        self.self_pid = os.getpid() if self_pid is None else self_pid
        self.not_ours: dict[int, tuple] = {}        # pid -> (start time, executable path)
        self.procs: dict[int, _Proc] = {}
        # The settings' games list, set by the backend: a process started with WDB_CONFIG=config_file and no
        # WDB_PROCESS of its own was filtered by it. Lets a filtered-out process be told apart even at
        # log_level warn or error, where the layer does not write its "process filter" line.
        self.config_file = CONFIG_FILE
        self.filter_games: Optional[list] = None
        # The per-game profiles of the settings, set by the backend: which block of config_file a game matches
        self.profiles: dict = {}
        # O_PATH pins a descriptor without opening the file (no device side effects); without it (not Linux)
        # the log is checked with stat before the open instead
        self.pin_flags: Optional[int] = (os.O_PATH | os.O_CLOEXEC) if hasattr(os, "O_PATH") else None
        self.self_fd = "/proc/self/fd"
        try:
            self.hz = os.sysconf("SC_CLK_TCK") or 100
        except (ValueError, OSError, AttributeError):
            self.hz = 100

    # -- small readers
    def _p(self, pid: int, *rest: str) -> str:
        return os.path.join(self.proc, str(pid), *rest)

    def _start_time(self, pid: int) -> Optional[int]:
        raw = _read_bounded(self._p(pid, "stat"), 4096)
        if not raw:
            return None
        try:
            rest = raw[raw.rindex(b")") + 2:].split()
            return int(rest[19])
        except (ValueError, IndexError):
            return None

    def _uptime(self) -> Optional[float]:
        raw = _read_bounded(os.path.join(self.proc, "uptime"), 128)
        try:
            return float(raw.split()[0]) if raw else None
        except (ValueError, IndexError):
            return None

    def _exe_id(self, pid: int) -> Optional[str]:
        """The path of the program the process runs now, or None (a kernel thread, a process gone). readlink, never
        stat: it stays inside procfs, while a stat would ask the executable's filesystem, and a process anyone runs
        from a dead NFS or FUSE mount would then block the scan for good."""
        try:
            return _undeleted(os.readlink(self._p(pid, "exe")))
        except OSError:
            return None

    def _log_held(self, p: _Proc) -> bool:
        """The game still holds the log we follow, under the descriptor number we found it at. False once it exec'd
        (the layer's log is close-on-exec) or closed it. One readlink in procfs per followed game per poll."""
        try:
            return _undeleted(os.readlink(self._p(p.pid, "fd", p.log_fd))) == p.log_link
        except OSError:
            return False

    def _owner(self, pid: int) -> Optional[int]:
        """The user a /proc/<pid> directory belongs to (cheap: no read of the process's memory)."""
        try:
            return os.stat(self._p(pid)).st_uid
        except OSError:
            return None

    def _uids(self, pid: int) -> set:
        """Real and effective uid from /proc/<pid>/status: the users the layer's log may belong to."""
        raw = _read_bounded(self._p(pid, "status"), 8192) or b""
        for ln in raw.split(b"\n"):
            if ln.startswith(b"Uid:"):
                parts = ln.split()[1:3]
                return {int(x) for x in parts if x.isdigit() and len(x) <= 10}
        return set()

    def _examine(self, pid: int, start: int, now: float, uid: int = -1,
                 exe_id: Optional[str] = None) -> Optional[_Proc]:
        """A new process: ours (WDB_ENABLE=1 and not WDB_DISABLE=1) or not."""
        env = _read_bounded(self._p(pid, "environ"), self.ENV_MAX)
        if not env:
            return None
        items = env.split(b"\0")
        if b"WDB_ENABLE=1" not in items or b"WDB_DISABLE=1" in items:
            return None
        appid = ""
        for kv in items:
            if kv.startswith(_STEAM_KEYS):
                v = kv.split(b"=", 1)[1].decode("ascii", errors="replace")
                if v not in _IGNORE_STEAM_APP and v.isdigit() and len(v) <= 12:
                    appid = v
                break
        env_process: Optional[str] = None
        env_config: Optional[str] = None
        for kv in items:
            if kv.startswith(b"WDB_PROCESS="):
                env_process = kv[12:].decode("utf-8", errors="replace")
            elif kv.startswith(b"WDB_CONFIG="):
                env_config = kv[11:].decode("utf-8", errors="replace")
        exe_path = exe_id or ""
        exe = os.path.basename(exe_path)
        cmd = _read_bounded(self._p(pid, "cmdline"), self.CMDLINE_MAX) or b""
        argv = [a.decode("utf-8", errors="replace") for a in cmd.split(b"\0")]
        argv0 = argv[0] if argv else ""
        base0 = re.split(r"[\\/]", argv0)[-1] if argv0 else ""
        if exe in _WINE_EXES or base0.lower().endswith(".exe"):
            exe = base0 or exe                      # Wine/Proton: the Windows program's name
        exe = _printable(exe)[:64]
        # What the layer's process filter will decide, when meat3 knows the list it uses (the environment wins
        # over the file, as in the layer; an empty WDB_PROCESS in the environment is left undecided)
        names: Optional[list] = None
        if env_process is not None:
            names = [n.strip() for n in env_process.split(",") if n.strip()] or None
        elif env_config == self.config_file and self.filter_games is not None:
            names = list(self.filter_games)
        profile = match_profile(self.profiles, [exe_path] + argv) if env_config == self.config_file else ""
        prof = self.profiles.get(profile) or {}
        if env_process is None and profile and prof.get("enabled", True) and prof.get("mode") != "off":
            names = list(prof.get("processes") or [])   # its block sets WDB_PROCESS to its own names
        active = None if names is None else filter_matches(names, [exe_path] + argv)
        p = _Proc(pid, start, exe, appid, now, uid, active, exe_id)
        p.profile = profile
        return p

    def _has_layer(self, pid: int, budget: list) -> bool:
        tail = b""
        try:
            with open(self._p(pid, "maps"), "rb") as f:
                read = 0
                while read < self.MAPS_MAX and budget[0] > 0:
                    chunk = f.read(min(1 << 20, budget[0]))
                    if not chunk:
                        break
                    read += len(chunk)
                    budget[0] -= len(chunk)
                    if _LAYER_MARK in tail + chunk:
                        return True
                    tail = chunk[-len(_LAYER_MARK):]
        except OSError:
            pass
        return False

    def _nspid(self, pid: int) -> Optional[str]:
        raw = _read_bounded(self._p(pid, "status"), 8192) or b""
        for ln in raw.split(b"\n"):
            if ln.startswith(b"NSpid:"):
                parts = ln.split()
                return parts[-1].decode("ascii", errors="replace") if len(parts) > 1 else None
        return None

    def _fd_path(self, fd: int) -> str:
        """What a descriptor of ours points at now (its magic link)."""
        return os.readlink(f"{self.self_fd}/{fd}")

    def _open_log(self, p: _Proc) -> None:
        fd_dir = self._p(p.pid, "fd")
        hits = []
        try:
            # scandir, stopped after MAX_FDS entries: a process with half a million fds costs no more than this
            with os.scandir(fd_dir) as it:
                for i, ent in enumerate(it):
                    if i >= self.MAX_FDS:
                        break
                    n = ent.name
                    if not n.isdigit() or len(n) > 10:
                        continue
                    try:
                        link = os.readlink(os.path.join(fd_dir, n))
                    except OSError:
                        continue
                    if _LOG_LINK_RE.search(link):
                        hits.append((n, link))
        except OSError:
            return
        if not hits:
            return
        hits.sort(key=lambda h: int(h[0]))
        if len(hits) > 1:
            # an inherited log of the parent next to the process's own: the own one names the pid the
            # process has inside its container, the last NSpid field
            nspid = self._nspid(p.pid)
            own = [h for h in hits if nspid and h[1].endswith(f"-{nspid}.log")]
            hits = own or hits
        owners = self._uids(p.pid)
        if not owners:
            return                                  # no known owner: nothing to check the file against
        fd = self._open_checked(os.path.join(fd_dir, hits[0][0]), owners)
        if fd is not None:
            p.fd = fd
            p.log_fd, p.log_link = hits[0][0], _undeleted(hits[0][1])

    def _open_checked(self, path: str, owners: set) -> Optional[int]:
        """A read-only descriptor of the regular file behind /proc/<pid>/fd/<n>, owned by one of `owners`,
        or None. Never opens a fifo, a device or a directory for reading."""
        def acceptable(st: os.stat_result) -> bool:
            return stat.S_ISREG(st.st_mode) and st.st_uid in owners

        read_flags = os.O_RDONLY | os.O_NONBLOCK | os.O_CLOEXEC | getattr(os, "O_NOCTTY", 0)
        pinned: Optional[os.stat_result] = None
        if self.pin_flags is not None:
            try:
                pin = os.open(path, self.pin_flags)
            except OSError:
                return None
            try:
                pinned = os.fstat(pin)
                # the name is checked again on the pinned descriptor: the game may have swapped the fd
                # since the readlink that found it
                if not acceptable(pinned) or not _LOG_LINK_RE.search(self._fd_path(pin)):
                    return None
                fd = os.open(f"{self.self_fd}/{pin}", read_flags)
            except OSError:
                return None
            finally:
                os.close(pin)
        else:
            try:
                if not acceptable(os.stat(path)):
                    return None
                fd = os.open(path, read_flags)
            except OSError:
                return None
        try:
            st = os.fstat(fd)
            if acceptable(st) and (pinned is None or (st.st_dev, st.st_ino) == (pinned.st_dev, pinned.st_ino)):
                return fd
        except OSError:
            pass
        os.close(fd)
        return None

    def _tail(self, p: _Proc) -> None:
        size = os.fstat(p.fd).st_size
        if size < p.offset:                         # truncated or replaced: read it from the top again
            p.offset, p.partial, p.resync = 0, b"", False
        if size - p.offset > self.READ_MAX:
            p.offset, p.partial, p.resync = max(0, size - self.RESYNC), b"", True
        n = min(size - p.offset, self.READ_MAX)
        if n <= 0:
            return
        data = os.pread(p.fd, n, p.offset)
        p.offset += len(data)
        buf = p.partial + data
        if p.resync:
            i = buf.find(b"\n")
            if i < 0:
                p.partial = b""
                return
            buf, p.resync = buf[i + 1:], False
        lines = buf.split(b"\n")
        p.partial = lines.pop()
        if len(p.partial) > MAX_LINE:               # no line of the layer is this long: skip to the next one
            p.partial, p.resync = b"", True
        for raw in lines:
            if len(raw) <= MAX_LINE:
                p.state.feed_line(raw.decode("utf-8", errors="replace"))
                if p.state.inactive:
                    p.close()                       # the layer left this process alone: stop reading it
                    return

    # -- the poll
    def poll(self) -> list:
        """One bounded pass; returns the running games, newest first (dicts in the protocol's G shape)."""
        try:
            return self._poll()
        except Exception as e:                      # never let a hostile /proc stop the daemon's poll
            print(f"meat3d: baconator scan failed: {e}")
            return self.games()

    def _followed(self, p: _Proc) -> bool:
        """Counts toward the limits: a candidate or a game the layer is active in."""
        return not p.state.inactive

    def _poll(self) -> list:
        now = self.clock()
        try:
            pids = [int(e) for e in os.listdir(self.proc) if e.isdigit() and len(e) <= 10]
        except OSError:
            return self.games()
        live = set(pids)
        for pid in [x for x in self.procs if x not in live]:
            self.procs.pop(pid).close()
        for pid in [x for x in self.not_ours if x not in live]:
            del self.not_ours[pid]
        per_user: dict[int, int] = {}
        for x in self.procs.values():
            if self._followed(x):
                per_user[x.uid] = per_user.get(x.uid, 0) + 1
        examined = 0
        budget = [self.MAPS_BUDGET]
        for pid in sorted(pids, reverse=True):          # newest pids first, usually
            if pid == self.self_pid:
                continue
            try:
                start = self._start_time(pid)
                if start is None:
                    continue
                exe_id = self._exe_id(pid)
                seen = self.not_ours.get(pid)
                if seen is not None and seen[0] == start and not _execd(seen[1], exe_id):
                    continue
                p = self.procs.get(pid)
                # pid reused, an exec, or (an exec of the same program) the log we follow no longer held
                if p is not None and (p.start != start or _execd(p.exe_id, exe_id) or
                                      (p.fd is not None and not self._log_held(p))):
                    old = self.procs.pop(pid)
                    old.close()
                    if self._followed(old):
                        per_user[old.uid] = per_user.get(old.uid, 1) - 1
                    p = None
                if p is None:
                    if examined >= self.MAX_NEW:
                        continue                        # next poll
                    uid = self._owner(pid)
                    if uid is None:
                        continue
                    if per_user.get(uid, 0) >= self.MAX_PER_USER:
                        continue                        # that user has enough followed already: look again later
                    examined += 1
                    self.not_ours.pop(pid, None)
                    p = self._examine(pid, start, now, uid, exe_id)
                    if p is None:
                        self.not_ours[pid] = (start, exe_id)
                        continue
                    self.procs[pid] = p
                    per_user[uid] = per_user.get(uid, 0) + 1
                self._step(p, now, budget)
            except Exception as e:                      # one process never stops the others
                print(f"meat3d: baconator: pid {pid}: {e}")
        return self.games()

    def _step(self, p: _Proc, now: float, budget: list) -> None:
        if not p.game:
            if sum(1 for x in self.procs.values() if x.game and self._followed(x)) >= self.MAX_GAMES:
                return
            if now >= p.next_maps_try:
                p.next_maps_try = now + p.maps_wait
                p.maps_wait = min(p.maps_wait * 2, self.MAPS_RETRY_MAX)
                if self._has_layer(p.pid, budget):
                    p.game = True
                    if p.filter_active is False:
                        p.state.inactive = True     # the layer's process filter leaves it alone
            if not p.game:
                if now - p.found > self.RECHECK_S:
                    # inherited the variable but never made a Vulkan instance (a launcher, a shell)
                    self.procs.pop(p.pid, None)
                    self.not_ours[p.pid] = (p.start, p.exe_id)
                return
        if p.state.inactive:
            return
        if p.fd is None and now >= p.next_fd_try:
            p.next_fd_try = now + p.fd_wait
            p.fd_wait = min(p.fd_wait * 2, self.FD_RETRY_MAX)
            self._open_log(p)
        if p.fd is not None:
            try:
                self._tail(p)
            except OSError:
                p.close()

    def games(self) -> list:
        up = self._uptime()
        out = []
        for p in sorted(self.procs.values(), key=lambda x: x.start, reverse=True):
            if not p.game or p.state.inactive:
                continue
            since = None
            if up is not None:
                since = round(max(0.0, up - p.start / self.hz), 1)
            out.append({"pid": p.pid, "exe": p.exe, "steam_appid": p.appid, **p.state.to_dict(), "since_s": since,
                        "profile": p.profile})
        return out

    def close(self) -> None:
        for p in self.procs.values():
            p.close()
        self.procs.clear()
