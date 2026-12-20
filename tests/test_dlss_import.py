"""User-supplied NVIDIA DLL inspection and import (meat3.core.dlss)."""
from __future__ import annotations

import hashlib
import json
import os
import struct
import tempfile
import unittest

from meat3.core import dlss


def fake_pe(version=(3, 8, 10, 0), machine=0x8664, mz=b"MZ", sig=b"PE\0\0") -> bytes:
    """A minimal PE image: DOS header, e_lfanew=0x80, PE signature, COFF machine, then a VS_FIXEDFILEINFO."""
    b = bytearray(0x200)
    b[0:2] = mz
    struct.pack_into("<I", b, 0x3C, 0x80)
    b[0x80:0x84] = sig
    struct.pack_into("<H", b, 0x84, machine)
    if version is not None:
        a, bb, c, d = version
        struct.pack_into("<IIIIII", b, 0x100, 0xFEEF04BD, 0x10000, (a << 16) | bb, (c << 16) | d, 0, 0)
    return bytes(b)


class InspectTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def w(self, name, data):
        p = os.path.join(self.tmp.name, name)
        with open(p, "wb") as f:
            f.write(data)
        return p

    def test_valid(self):
        data = fake_pe()
        r = dlss.inspect(self.w("nvngx_dlss.dll", data))
        self.assertTrue(r["ok"])
        self.assertEqual((r["problem"], r["version"], r["name"], r["size"]), ("", "3.8.10.0", "nvngx_dlss.dll", len(data)))
        self.assertEqual(r["sha256"], hashlib.sha256(data).hexdigest())

    def test_wrong_name(self):
        r = dlss.inspect(self.w("other.dll", fake_pe()))
        self.assertFalse(r["ok"])
        self.assertTrue(r["problem"])

    def test_not_mz(self):
        self.assertFalse(dlss.inspect(self.w("nvngx_dlss.dll", fake_pe(mz=b"ZM")))["ok"])

    def test_bad_pe_signature(self):
        self.assertFalse(dlss.inspect(self.w("nvngx_dlss.dll", fake_pe(sig=b"PX\0\0")))["ok"])

    def test_wrong_machine(self):
        r = dlss.inspect(self.w("nvngx_dlss.dll", fake_pe(machine=0x14C)))
        self.assertFalse(r["ok"])
        self.assertIn("64", r["problem"])

    def test_empty(self):
        self.assertFalse(dlss.inspect(self.w("nvngx_dlss.dll", b""))["ok"])

    def test_missing_file(self):
        self.assertFalse(dlss.inspect(os.path.join(self.tmp.name, "nvngx_dlss.dll"))["ok"])

    def test_no_version(self):
        r = dlss.inspect(self.w("nvngx_dlssg.dll", fake_pe(version=None)))
        self.assertTrue(r["ok"])
        self.assertEqual(r["version"], "")


class ImportTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.src = os.path.join(self.tmp.name, "src")
        self.dest = os.path.join(self.tmp.name, "data", "dlss")
        os.mkdir(self.src)

    def w(self, name, data):
        p = os.path.join(self.src, name)
        with open(p, "wb") as f:
            f.write(data)
        return p

    def test_import(self):
        good = self.w("nvngx_dlss.dll", fake_pe((3, 8, 10, 0)))
        bad = self.w("nvngx_dlssg.dll", fake_pe(machine=0x14C))
        wrong = self.w("evil.dll", fake_pe())
        res = dlss.import_files([good, bad, wrong], self.dest)
        self.assertEqual([r["ok"] for r in res], [True, False, False])
        self.assertTrue(res[1]["problem"] and res[2]["problem"])
        self.assertEqual(sorted(os.listdir(self.dest)), ["index.json", "nvngx_dlss.dll"])
        with open(os.path.join(self.dest, "index.json")) as f:
            idx = json.load(f)
        self.assertEqual(list(idx), ["nvngx_dlss.dll"])
        self.assertEqual(idx["nvngx_dlss.dll"]["version"], "3.8.10.0")
        self.assertEqual(idx["nvngx_dlss.dll"]["sha256"], res[0]["sha256"])
        self.assertEqual([r["name"] for r in dlss.installed(self.dest)], ["nvngx_dlss.dll"])

    def test_uppercase_name_stored_lowercase(self):
        res = dlss.import_files([self.w("NVNGX_DLSS.DLL", fake_pe())], self.dest)
        self.assertTrue(res[0]["ok"])
        self.assertIn("nvngx_dlss.dll", os.listdir(self.dest))
        self.assertNotIn("NVNGX_DLSS.DLL", os.listdir(self.dest))

    def test_dlss_dir(self):
        self.assertEqual(dlss.dlss_dir("/d/meat3"), "/d/meat3/dlss")


if __name__ == "__main__":
    unittest.main()
