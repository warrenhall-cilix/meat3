"""Hostile and fake "games" for tests/e2e/baconator_e2e.py: processes a user could run to trouble meat3d's scanner.

Each one maps the layer's library (so /proc/<pid>/maps names it, as in a game that loaded the layer) and holds a
descriptor whose link text ends in /layer-<something>.log, the way the scanner finds a log. Started by the e2e as a
non-root user with WDB_ENABLE=1 in the environment. Linux only, stdlib only.

    hostile.py fake <dir> <first frame>        a well-behaved fake game: a real log file with AFR lines, growing
    hostile.py exec <dir> <first frame>        as fake, then execs `sleep` once <dir>/go-exec exists (fd kept open)
    hostile.py reexec <dir> <first frame>      as fake (log close-on-exec, as the layer's), then once <dir>/go-exec
                                               exists execs itself as `fake <dir>/later 333000`: same program, new log
    hostile.py fifo <dir>                      the log descriptor is a FIFO
    hostile.py swap <dir>                      the log descriptor flips between a regular file and a FIFO, ~1 kHz
    hostile.py open <path>                     holds <path> open read-only (a root-owned file named layer-*.log)
    hostile.py symlink <dir> <target>          holds an O_PATH descriptor of the symlink layer-sym.log -> target
    hostile.py huge <dir>                      the log is a 64 GiB sparse file, AFR lines only at its end
"""
from __future__ import annotations

import mmap
import os
import sys
import time

LIBRARY = "/usr/local/lib/meat3/wdb/libVkLayer_wdb_afr.so"


def map_layer() -> mmap.mmap:
    with open(LIBRARY, "rb") as f:
        return mmap.mmap(f.fileno(), 0, prot=mmap.PROT_READ)


def stats_line(frame: int) -> bytes:
    ns = time.monotonic_ns()
    half = frame // 2
    return (f"{ns} T{os.getpid()}/fake INFO AFR_STATS why=periodic state=on off_reason=none pattern=ab exec=owner "
            f"frame={frame} frames={frame} frames_a={half} frames_b={frame - half} handovers={frame - half} "
            f"handover_fail=0 handover_us_p50=100 handover_us_p99=200 a_cbs_exec=10 a_cbs_skipped=0 b_cbs_skipped=0 "
            f"verify_mismatch=0\n").encode()


def init_line() -> bytes:
    return (f"{time.monotonic_ns()} T{os.getpid()}/fake INFO AFR_INIT dev=D0 state=on reason=none pattern=ab "
            f"exec=owner handover=host verify=0\n").encode()


def ready(d: str, name: str) -> None:
    """Tells the e2e this process has set itself up (it waits for the file)."""
    with open(os.path.join(d, f"ready-{name}-{os.getpid()}"), "w") as f:
        f.write("ok\n")


def fake(d: str, first: int, exec_after: bool, reexec: bool = False) -> None:
    keep = map_layer()
    path = os.path.join(d, f"layer-fake-{os.getpid()}.log")
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o644)
    if exec_after:
        os.set_inheritable(fd, True)        # the log descriptor survives the exec, as a leaked one would
    os.write(fd, init_line())
    frame = first
    ready(d, "exec" if exec_after else "reexec" if reexec else "fake")
    while True:
        os.write(fd, stats_line(frame))
        frame += 50
        if (exec_after or reexec) and os.path.exists(os.path.join(d, "go-exec")):
            del keep
            if reexec:
                later = os.path.join(d, "later")
                os.makedirs(later, exist_ok=True)
                os.execv(sys.executable, [sys.executable, os.path.abspath(__file__), "fake", later, "333000"])
            os.execv("/usr/bin/sleep", ["sleep", "600"])
        time.sleep(0.25)


def fifo(d: str) -> None:
    keep = map_layer()
    path = os.path.join(d, "layer-fifo.log")
    os.mkfifo(path, 0o644)
    fd = os.open(path, os.O_RDWR | os.O_NONBLOCK)       # holds both ends: a reader that opened it would block on read
    ready(d, "fifo")
    while True:
        time.sleep(3600)
    del keep, fd


def swap(d: str) -> None:
    keep = map_layer()
    reg = os.path.join(d, "layer-swap.log")
    fifo_path = os.path.join(d, "layer-swapf.log")
    os.mkfifo(fifo_path, 0o644)
    reg_fd = os.open(reg, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o644)
    os.write(reg_fd, init_line())
    for i in range(20):
        os.write(reg_fd, stats_line(4444 + i))
    fifo_fd = os.open(fifo_path, os.O_RDWR | os.O_NONBLOCK)
    slot = os.dup(reg_fd)                   # the descriptor the scanner finds, flipped underneath it
    ready(d, "swap")
    while True:
        os.dup2(fifo_fd, slot)
        time.sleep(0.0005)
        os.dup2(reg_fd, slot)
        time.sleep(0.0005)
    del keep


def hold_open(path: str) -> None:
    keep = map_layer()
    fd = os.open(path, os.O_RDONLY)
    ready(os.environ.get("E2E_READY_DIR", "/tmp"), "open")
    while True:
        time.sleep(3600)
    del keep, fd


def symlink(d: str, target: str) -> None:
    keep = map_layer()
    link = os.path.join(d, "layer-sym.log")
    os.symlink(target, link)
    fd = os.open(link, os.O_PATH | os.O_NOFOLLOW)      # a descriptor of the symlink itself
    ready(d, "symlink")
    while True:
        time.sleep(3600)
    del keep, fd


def huge(d: str) -> None:
    keep = map_layer()
    path = os.path.join(d, "layer-huge.log")
    fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o644)
    os.write(fd, b"garbage " * 1000 + b"\n")
    os.write(fd, b"A" * (1 << 20))                     # one 1 MiB line without a newline
    size = 64 << 30
    os.ftruncate(fd, size)
    tail = init_line() + b"".join(stats_line(999 + i) for i in range(2))
    os.pwrite(fd, tail, size)
    ready(d, "huge")
    while True:
        time.sleep(3600)
    del keep, fd


def main(argv: list) -> None:
    mode = argv[1]
    if mode == "fake":
        fake(argv[2], int(argv[3]), False)
    elif mode == "exec":
        fake(argv[2], int(argv[3]), True)
    elif mode == "reexec":
        fake(argv[2], int(argv[3]), False, reexec=True)
    elif mode == "fifo":
        fifo(argv[2])
    elif mode == "swap":
        swap(argv[2])
    elif mode == "open":
        hold_open(argv[2])
    elif mode == "symlink":
        symlink(argv[2], argv[3])
    elif mode == "huge":
        huge(argv[2])
    else:
        raise SystemExit(f"hostile.py: unknown mode {mode}")


if __name__ == "__main__":
    main(sys.argv)
