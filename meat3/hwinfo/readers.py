"""The privileged readers the daemon hands to the collectors. Fixed, argument-checked, read-only.

* nvme_log: the NVMe Get Log Page admin command (opcode 02h) for log ids 01h (error log header), 02h (SMART /
  health) and 03h (firmware slots) only. No other opcode can be built here. The device must be /dev/nvmeN.
* smartctl: `smartctl -j -i -H -A -n standby <dev>` (never spins up a sleeping disk, no self-test), only if
  smartctl is installed, only for /dev/sdX and /dev/nvmeN.
* ethtool: the SIOCETHTOOL queries ETHTOOL_GDRVINFO and ETHTOOL_GFEATURES (reads), by interface name.
"""
from __future__ import annotations

import ctypes
import fcntl
import json
import os
import re
import socket
import struct
import subprocess
import shutil
from typing import Optional

from ..backends import storage as _st

ALLOWED_LOGS = {0x01: 64, 0x02: 512, 0x03: 512}      # log id -> bytes read


def nvme_log(dev: str, lid: int, size: int) -> Optional[bytes]:
    """Get Log Page for one of ALLOWED_LOGS on /dev/nvmeN (not a namespace, not another path)."""
    if not re.fullmatch(r"/dev/nvme\d+", dev or "") or ALLOWED_LOGS.get(lid) != size:
        return None
    try:
        fd = os.open(dev, os.O_RDONLY)
    except OSError:
        return None
    try:
        buf = ctypes.create_string_buffer(size)
        numd = size // 4 - 1
        # timeout 0 = the driver's own admin timeout: a short one would make nvme-pci reset the controller
        cmd = bytearray(_st._PASSTHRU.pack(_st.NVME_ADMIN_GET_LOG_PAGE, 0, 0, 0xFFFFFFFF, 0, 0, 0,
                                           ctypes.addressof(buf), 0, size,
                                           ((numd & 0xFFFF) << 16) | lid, 0, 0, 0, 0, 0, 0, 0))
        if fcntl.ioctl(fd, _st.NVME_IOCTL_ADMIN_CMD, cmd) != 0:
            return None
        return buf.raw
    except OSError:
        return None
    finally:
        os.close(fd)


def smartctl(dev: str) -> Optional[dict]:
    exe = shutil.which("smartctl")
    if not exe or not re.fullmatch(r"/dev/(sd[a-z]+|nvme\d+)", dev or ""):
        return None
    try:
        p = subprocess.run([exe, "-j", "-i", "-H", "-A", "-n", "standby", dev], capture_output=True, text=True,
                           timeout=15, stdin=subprocess.DEVNULL)
        return json.loads(p.stdout or "null")
    except (OSError, ValueError, subprocess.TimeoutExpired):
        return None


SIOCETHTOOL = 0x8946
ETHTOOL_GDRVINFO = 0x03
ETHTOOL_GSSET_INFO = 0x37
ETHTOOL_GSTRINGS = 0x1B
ETHTOOL_GFEATURES = 0x3A
ETH_SS_FEATURES = 4
SHOWN_FEATURES = ("rx-checksumming", "tx-checksum-ipv4", "tx-checksum-ipv6", "tx-checksum-ip-generic",
                  "scatter-gather", "tx-tcp-segmentation", "tx-generic-segmentation", "rx-gro", "rx-lro",
                  "rx-vlan-offload", "tx-vlan-offload", "rx-hashing", "generic-receive-offload")


def _ioctl(ifname: str, buf: ctypes.Array):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        ifr = struct.pack("16sP", ifname.encode()[:15], ctypes.addressof(buf))
        fcntl.ioctl(s.fileno(), SIOCETHTOOL, ifr)
    finally:
        s.close()


def ethtool(ifname: str) -> dict:
    """Driver, version, firmware version, bus info and the offload features that are on. Reads only."""
    out: dict = {}
    if not re.fullmatch(r"[A-Za-z0-9_.:-]{1,15}", ifname or ""):
        return out
    try:
        b = ctypes.create_string_buffer(struct.pack("<I", ETHTOOL_GDRVINFO) + b"\0" * 192)
        _ioctl(ifname, b)
        raw = b.raw
        f = lambda o: raw[o:o + 32].split(b"\0")[0].decode("ascii", "replace")
        out.update(driver=f(4), version=f(36), firmware=f(68), bus=f(100))
    except (OSError, struct.error):
        pass
    try:
        n = ctypes.create_string_buffer(struct.pack("<IIQI", ETHTOOL_GSSET_INFO, 0, 1 << ETH_SS_FEATURES, 0))
        _ioctl(ifname, n)
        count = struct.unpack_from("<I", n.raw, 16)[0]
        if 0 < count <= 512:
            g = ctypes.create_string_buffer(struct.pack("<III", ETHTOOL_GSTRINGS, ETH_SS_FEATURES, count) + b"\0" * (32 * count))
            _ioctl(ifname, g)
            names = [g.raw[12 + 32 * i:12 + 32 * (i + 1)].split(b"\0")[0].decode("ascii", "replace") for i in range(count)]
            blocks = (count + 31) // 32
            ft = ctypes.create_string_buffer(struct.pack("<II", ETHTOOL_GFEATURES, blocks) + b"\0" * (16 * blocks))
            _ioctl(ifname, ft)
            on = []
            for i, nm in enumerate(names):
                active = struct.unpack_from("<I", ft.raw, 8 + 16 * (i // 32) + 8)[0]   # blocks[].active
                if active >> (i % 32) & 1:
                    on.append(nm)
            out["features_on"] = [x for x in on if x in SHOWN_FEATURES]
            out["features_total"] = count
    except (OSError, struct.error):
        pass
    return out


def live_ctx(root: str = "/"):
    """The context for this machine: the privileged readers above, and optional tools only if installed."""
    from .util import Ctx, run_tool
    return Ctx(root, nvme_log=nvme_log, smartctl=smartctl, ethtool=ethtool, run=run_tool)
