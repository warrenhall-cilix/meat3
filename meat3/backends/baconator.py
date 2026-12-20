"""Wendy's Double Baconator: games running with the WDB layer, and their statistics as sensors.

Present when the layer is installed system-wide, or when the config sets baconator.scan_always (a layer
installed in a home directory); machines without it see nothing new. The scanner (meat3/core/baconator.py)
reads /proc and the layer's own log; nothing here writes anywhere. Sensors describe the game started most
recently, and every row stays with value None while no game runs, so OSD items and graphs keep their ids.

The scan runs in its own thread: a read of another user's /proc/<pid> can block for as long as that user
wants (its memory backed by their own FUSE mount), and that must stall only the scanner, never the daemon's
poll, its sensors and its safety guards. sensors() waits briefly for a fresh scan and otherwise reports the
last one.
"""
from __future__ import annotations

import threading
from typing import Optional

from ..core import baconator as bcn
from ..core import config
from ..core.model import Backend, Sensor


class BaconatorBackend(Backend):
    kind = "misc"
    name = "Wendy's Double Baconator"

    SCAN_WAIT_S = 0.5               # how long sensors() waits for the scan it asked for

    def __init__(self, scanner: Optional[bcn.Scanner] = None, layer: Optional[dict] = None):
        self.scanner = scanner or bcn.Scanner()
        self.layer = layer if layer is not None else bcn.layer_info()
        self.lock = threading.Lock()
        self._cv = threading.Condition(self.lock)
        self._want = self._done = 0       # scans asked for / finished
        self._stop = False
        self._thread: Optional[threading.Thread] = None
        self._games: list = []
        self.settings = bcn.normalise(config.get().get("baconator"))
        self.profiles = bcn.normalise_profiles(config.get().get("baconator"))
        self._tell_scanner()

    def _tell_scanner(self) -> None:
        # what a game started with the fixed launch line was filtered by (see Scanner.filter_games)
        try:
            self.scanner.filter_games = list(self.settings.get("games") or [])
            self.scanner.profiles = dict(self.profiles)
        except AttributeError:
            pass

    def _worker(self) -> None:
        while True:
            with self._cv:
                while self._want == self._done and not self._stop:
                    self._cv.wait()
                if self._stop:
                    return
                gen = self._want
            try:
                games = self.scanner.poll()
            except Exception as e:                  # Scanner.poll catches its own; this is the last guard
                print(f"meat3d: baconator scan failed: {e}")
                games = None
            with self._cv:
                if games is not None:
                    self._games = games
                self._done = gen
                self._cv.notify_all()

    def _refresh(self) -> list:
        """Ask for a scan and wait up to SCAN_WAIT_S for it; while one is still running (stuck on a hostile
        /proc read) do not wait at all. Returns the newest games list there is."""
        with self._cv:
            if self._thread is None or not self._thread.is_alive():
                self._stop = False
                self._done = self._want
                self._thread = threading.Thread(target=self._worker, name="baconator-scan", daemon=True)
                self._thread.start()
            if self._want == self._done:
                self._want += 1
                gen = self._want
                self._cv.notify_all()
                self._cv.wait_for(lambda: self._done >= gen or self._stop, timeout=self.SCAN_WAIT_S)
            return list(self._games)

    @classmethod
    def detect(cls, root: str = "/") -> list["BaconatorBackend"]:
        try:
            layer = bcn.layer_info(root)
            # the administrator's switch (formerly baconator.enabled, now the user's master switch: core SWITCH_KEY)
            scan = bool((config.get().get("baconator") or {}).get(bcn.ADMIN_SCAN_KEY, False))
            return [cls(layer=layer)] if layer["installed"] or scan else []
        except Exception:
            return []

    def games_snapshot(self) -> list:
        """The games of the last poll, for baconator_get (called from connection threads)."""
        with self.lock:
            return [dict(g) for g in self._games]

    def sensors(self) -> list[Sensor]:
        games = self._refresh()
        g = games[0] if games else {}
        grp = f"{self.name}/Running game"
        hint = f"{g.get('exe') or '?'} (pid {g.get('pid')})" if g else "no game with the layer is running"

        def v(key: str) -> Optional[float]:
            x = g.get(key)
            return float(x) if isinstance(x, (int, float)) and not isinstance(x, bool) else None

        afr = {"on": 1.0, "off": 0.0, "-": 0.0}.get(g.get("afr")) if g else None
        b_state = g.get("b_state")
        degraded = None if b_state is None else (1.0 if b_state in ("degraded", "lost") else 0.0)
        return [
            Sensor("baconator.games", self.name, "Games running", float(len(games)), "", 0,
                   "processes that have the layer loaded"),
            Sensor("baconator.afr", grp, "AFR on", afr, "", 0, hint),
            Sensor("baconator.fps_a", grp, "Frames per second, GPU A", v("fps_a"), "fps", 1, hint),
            Sensor("baconator.fps_b", grp, "Frames per second, GPU B", v("fps_b"), "fps", 1, hint),
            Sensor("baconator.handover_p50", grp, "Handover time p50", v("handover_ms_p50"), "ms", 2,
                   "copy of a frame from GPU B to GPU A, median since the game started"),
            Sensor("baconator.handover_p99", grp, "Handover time p99", v("handover_ms_p99"), "ms", 2,
                   "copy of a frame from GPU B to GPU A, 99th percentile since the game started"),
            Sensor("baconator.handover_fail", grp, "Failed handovers", v("handover_fail"), "", 0, hint),
            Sensor("baconator.skipped_pct", grp, "Command buffers skipped by the other GPU", v("skipped_pct"), "%", 1,
                   "share of the game's command buffers one GPU left out because the frame was the other's"),
            Sensor("baconator.b_degraded", grp, "Device B degraded", degraded, "", 0, hint),
            Sensor("baconator.profile", grp, "Per-game profile", (1.0 if g.get("profile") else 0.0) if g else None,
                   "", 0, (f"profile {g.get('profile')} applies" if g.get("profile") else
                           "no per-game profile: the global settings apply") if g else hint),
        ] + self._stage2b(g, grp, v)

    # how the frame gets from B to A: a higher number is a faster way (docs/baconator.md)
    TRANSPORT_CODE = {"memcpy": 1.0, "hostptr": 2.0, "dmabuf": 3.0}
    # where the frame-start gate acts (AFR_GATE site=): 0 nowhere, 1 at the game's present, 2 at its frame-end wait
    GATE_SITE_CODE = {"none": 0.0, "present": 1.0, "token": 2.0}

    def _stage2b(self, g: dict, grp: str, v) -> list[Sensor]:
        """The Stage 2b rows. Each stays with value None until its log line has been seen (the layer writes
        AFR_PACE, AFR_LAT, AFR_RESULTS and AFR_DEP_TOTAL only when the feature runs), so ids and graphs persist."""
        tr = g.get("transport") if g else None
        tr_code = self.TRANSPORT_CODE.get(tr) if isinstance(tr, str) else None
        top = g.get("both_top") if g else None
        top_hint = (f"main reason: {top}" if top else "no work was forced onto both devices") \
            if isinstance(top, str) else "share of the work run on both devices that has the main reason (AFR_RESULTS)"
        return [
            Sensor("baconator.transport", grp, "Transport", tr_code, "", 0,
                   "how frames get from GPU B to GPU A: 3 dmabuf, 2 host pointer, 1 memcpy"
                   + (f" (now: {tr})" if isinstance(tr, str) else "")),
            Sensor("baconator.depth", grp, "Deferred present depth", v("depth"), "", 0,
                   "frames the game's present may run ahead of the real present; 0 is the blocking handover"),
            Sensor("baconator.queued", grp, "Frames queued", v("queued_avg"), "", 1,
                   "mean number of frames waiting in the deferred present queue, since the last statistics line"),
            Sensor("baconator.pace_hold", grp, "Pacer hold p99", v("pace_hold_ms"), "ms", 2,
                   "how long the pacer held a ready frame back to even out frame times (last second)"),
            Sensor("baconator.pace_uneven", grp, "Frame interval unevenness", v("pace_uneven_pct"), "%", 1,
                   "alternation of the frame intervals as a share of the mean interval: 0 is perfectly even"),
            Sensor("baconator.lat_age_p50", grp, "Frame age p50", v("age_p50_ms"), "ms", 1,
                   "time from a frame's first submit to its present, median over the last second (the layer's view: "
                   "not input latency)"),
            Sensor("baconator.lat_age_p99", grp, "Frame age p99", v("age_p99_ms"), "ms", 1,
                   "time from a frame's first submit to its present, 99th percentile over the last second"),
            Sensor("baconator.lat_render", grp, "Frame age: rendering", v("age_render_ms"), "ms", 2,
                   "mean part of the age the owner GPU spent rendering"),
            Sensor("baconator.lat_queue", grp, "Frame age: waiting behind frames", v("age_queue_ms"), "ms", 2,
                   "mean part of the age a finished frame waited behind earlier frames"),
            Sensor("baconator.lat_xfer", grp, "Frame age: copy from B", v("age_xfer_ms"), "ms", 2,
                   "mean part of the age spent in the host part of the copy from GPU B"),
            Sensor("baconator.lat_hold", grp, "Frame age: pacer hold", v("age_hold_ms"), "ms", 2,
                   "mean part of the age the pacer and the present thread held the frame"),
            Sensor("baconator.lat_other", grp, "Frame age: other", v("age_other_ms"), "ms", 2,
                   "mean part of the age not in the other parts (scheduling)"),
            Sensor("baconator.handover_mb_frame", grp, "Handed over per frame", v("mb_frame"), "MB", 2,
                   "megabytes of image that cross from GPU B to GPU A per handed-over frame"),
            Sensor("baconator.handover_mb_s", grp, "Handover bandwidth", v("mb_s"), "MB/s", 1,
                   "megabytes per second handed over from GPU B to GPU A since the last statistics line"),
            Sensor("baconator.both_pct", grp, "Work forced onto both GPUs", v("both_pct"), "%", 1,
                   "share of the game's command buffers that had to run on both devices"),
            Sensor("baconator.both_top_pct", grp, "Main reason for both-GPU work", v("both_top_pct"), "%", 0, top_hint),
            Sensor("baconator.dep_mb_frame", grp, "Persistent data per frame", v("dep_mb_frame"), "MB", 1,
                   "recon: median megabytes written in one frame and read in the next (WDB_AFR_REPORT)"),
        ] + self._wave3(g, grp, v)

    def _wave3(self, g: dict, grp: str, v) -> list[Sensor]:
        """Wave 3 rows (pacer policy, gate, dependency synchronisation, GPU A). None until the layer has logged the line."""
        site = g.get("gate_site") if g else None
        site_code = self.GATE_SITE_CODE.get(site) if isinstance(site, str) else None
        name = g.get("gpu_a_name") if g else None
        a_hint = ("GPU A is " + str(name) + (f" at {g['gpu_a_bdf']}" if g.get("gpu_a_bdf") else "")
                  + (f" ({g['gpu_a_how']})" if g.get("gpu_a_how") else "")) if name else \
            "the card the layer made device A (index in the application's device list; MIRROR_GPU_SELECT)"
        return [
            Sensor("baconator.sync_mb_frame", grp, "Synchronised per frame", v("sync_mb_frame"), "MB", 2,
                   "megabytes of dependency data (WDB_AFR_PROFILE) copied between the devices per synchronisation"),
            Sensor("baconator.sync_ms_frame", grp, "Synchronisation time per frame", v("sync_ms_frame"), "ms", 2,
                   "mean time the synchronisation between the devices took; it lands in the game's present call"),
            Sensor("baconator.gate_site", grp, "Frame-start gate site", site_code, "", 0,
                   "where the frame-start gate acts: 0 nowhere, 1 at the game's present, 2 at its frame-end wait"
                   + (f" (now: {site})" if isinstance(site, str) else "")),
            Sensor("baconator.gate_delayed", grp, "Frames delayed by the gate", v("gate_delayed_pct"), "%", 1,
                   "share of the gate's decisions that delayed the start of a frame"),
            Sensor("baconator.img_uneven", grp, "On-screen cadence unevenness", v("img_uneven_pct"), "%", 1,
                   "alternation of the intervals between completed images as a share of the mean: 0 is perfectly even"),
            Sensor("baconator.gpu_a", grp, "GPU A", v("gpu_a_index"), "", 0, a_hint),
        ]

    def reload_config(self, cfg: dict) -> None:
        self.settings = bcn.normalise(cfg.get("baconator"))
        self.profiles = bcn.normalise_profiles(cfg.get("baconator"))
        self._tell_scanner()

    def close(self) -> None:
        with self._cv:
            self._stop = True
            self._cv.notify_all()
            t = self._thread
        if t is not None:
            t.join(timeout=1.0)
        self.scanner.close()
