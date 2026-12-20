"""Ruling 47: every entry point the layer hands out goes through the entry trampoline (common/sigdefer.h WDB_ENTRY /
wdb::sig::Entry<&fn>::call), so a thread inside a layer call has its thread-ending signal deferred.

A source-level check over the layer and its generated tables. It fails when a new entry point is handed out unwrapped:
  - a generated name table entry ({"vkName", fn, ...}) whose function is not WDB_ENTRY(...)
  - a hand-written name table entry in src/layer that is neither WDB_ENTRY(...) nor a WDB_ICPT(...) row
  - a layer function cast to PFN_vkVoidFunction anywhere outside sigdefer.h (the way an unwrapped pointer is handed out)
  - the negotiate struct's pfnGet*ProcAddr or an exported vkGet*ProcAddr reaching the layer without Entry<...>
The generators (codegen/gen.py, codegen/mirror.py) are covered through their output: gen.py --check keeps it current.
Run: /usr/bin/python3 -m unittest discover -s tests/tools
"""
import os
import re
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
WDB = os.path.normpath(os.path.join(HERE, "..", ".."))
SRC = os.path.join(WDB, "src")
GEN = os.path.join(SRC, "generated")
LAYER = os.path.join(SRC, "layer")

# A name table row: {"vkSomething", <function expression>, ...}
ROW = re.compile(r'\{\s*"(vk\w+)"\s*,\s*([^,}]+)')
# A function cast to the generic pointer type the layer hands out.
CAST = re.compile(r'reinterpret_cast<\s*PFN_vkVoidFunction\s*>\(\s*([^)]*)\)|\(\s*PFN_vkVoidFunction\s*\)\s*([&\w:]+)')
# Names of the layer's own entry functions (any of the families the layer defines).
LAYER_FN = re.compile(r'^&?\s*(::)?(wdb::)?\w*::?(wdb_|hw_|mirror_|intercept_|hud_|h_|recon_)\w*$|^&?\s*(wdb_|hw_|mirror_|intercept_|hud_|h_|recon_)\w*$')


def sources(root, exts=(".cpp", ".h")):
    for d, _, files in os.walk(root):
        for f in sorted(files):
            if f.endswith(exts):
                yield os.path.join(d, f)


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def unwrapped_rows(text):
    """Name table rows whose function is not the trampoline (string-array rows such as {"vkA", "vkB"} are not entries)."""
    bad = []
    for name, expr in ROW.findall(text):
        expr = expr.strip()
        if expr.startswith('"') or expr == "nullptr":
            continue
        if expr.startswith("WDB_ENTRY(") or expr.startswith("WDB_ICPT("):
            continue
        bad.append((name, expr))
    return bad


def unwrapped_casts(text):
    bad = []
    for a, b in CAST.findall(text):
        arg = (a or b).strip()
        if arg.startswith("&::wdb::sig::Entry<") or arg.startswith("&wdb::sig::Entry<"):
            continue
        if arg.startswith("&") or LAYER_FN.match(arg):
            bad.append(arg)
    return bad


class EntryTrampolines(unittest.TestCase):
    def test_generated_tables_wrap_every_entry(self):
        total = 0
        for p in sources(GEN):
            text = read(p)
            rows = ROW.findall(text)
            total += len([r for r in rows if not r[1].strip().startswith('"')])
            self.assertEqual(unwrapped_rows(text), [], "%s hands out unwrapped entry points" % os.path.relpath(p, WDB))
        self.assertGreater(total, 600, "the generated name tables were not found (pattern drift?)")

    def test_hand_written_tables_wrap_every_entry(self):
        for p in sources(LAYER):
            self.assertEqual(unwrapped_rows(read(p)), [], "%s hands out unwrapped entry points" % os.path.relpath(p, WDB))

    def test_icpt_macro_is_the_trampoline(self):
        text = read(os.path.join(LAYER, "recon.cpp"))
        m = re.search(r"#define\s+WDB_ICPT\(n\)\s*(.*)", text)
        self.assertIsNotNone(m)
        self.assertIn("WDB_ENTRY(", m.group(1))

    def test_no_layer_function_cast_outside_the_trampoline(self):
        for p in list(sources(LAYER)) + list(sources(GEN)) + list(sources(os.path.join(SRC, "common"))):
            if os.path.basename(p) == "sigdefer.h":
                continue
            self.assertEqual(unwrapped_casts(read(p)), [], "%s casts a layer function to PFN_vkVoidFunction" % os.path.relpath(p, WDB))

    def test_negotiate_and_exports_use_the_trampoline(self):
        text = read(os.path.join(LAYER, "entry.cpp"))
        for field in ("pfnGetInstanceProcAddr", "pfnGetDeviceProcAddr"):
            m = re.search(r"pVersionStruct->%s\s*=\s*([^;]+);" % field, text)
            self.assertIsNotNone(m, field)
            self.assertIn("Entry<", m.group(1), field)
        for name in ("vkGetDeviceProcAddr", "vkGetInstanceProcAddr"):
            m = re.search(r"WDB_EXPORT[^\n]*\b%s\(([^)]*)\)\s*\{(.*?)\n\}" % name, text, re.S)
            self.assertIsNotNone(m, name)
            self.assertIn("Entry<", m.group(2), "the exported %s reaches the layer without the trampoline" % name)
        # GetProcAddr's own answers for the layer's core entry points
        for m in re.finditer(r'if \(!std::strcmp\(pName, "(vk\w+)"\)\) return ([^;]+);', text):
            self.assertTrue(m.group(2).startswith("WDB_ENTRY("), "%s returned unwrapped: %s" % (m.group(1), m.group(2)))

    def test_checker_catches_an_unwrapped_entry(self):
        self.assertEqual(unwrapped_rows('{"vkCmdDraw", WDB_ENTRY(mirror_vkCmdDraw), 0},'), [])
        self.assertEqual(unwrapped_rows('{"vkCmdDraw", reinterpret_cast<PFN_vkVoidFunction>(&mirror_vkCmdDraw), 0},'),
                         [("vkCmdDraw", "reinterpret_cast<PFN_vkVoidFunction>(&mirror_vkCmdDraw)")])
        self.assertEqual(unwrapped_rows('{"vkFoo", h_Foo}'), [("vkFoo", "h_Foo")])
        self.assertEqual(unwrapped_rows('const char* k[] = {"vkQueueSubmit", "vkQueueSubmit2"};'), [])
        self.assertEqual(unwrapped_casts("return reinterpret_cast<PFN_vkVoidFunction>(&hud_QueuePresentKHR);"), ["&hud_QueuePresentKHR"])
        self.assertEqual(unwrapped_casts("return reinterpret_cast<PFN_vkVoidFunction>(wdb_DestroyDevice);"), ["wdb_DestroyDevice"])
        self.assertEqual(unwrapped_casts("return (PFN_vkVoidFunction)&wdb_DestroyDevice;"), ["&wdb_DestroyDevice"])
        self.assertEqual(unwrapped_casts("e.fn = reinterpret_cast<PFN_vkVoidFunction>(fn);"), [])


if __name__ == "__main__":
    unittest.main()
