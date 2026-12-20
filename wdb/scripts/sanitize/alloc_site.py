#!/usr/bin/env python3
"""Second look at the class=layer leak reports of a real-driver run (docs/SANITIZE.md section 7).

    alloc_site.py <findings file>

A LeakSanitizer report is the layer's for classify.py when any frame of its allocation stack is in the layer, which on a
real driver includes every allocation the driver makes inside a call the layer forwards. This splits them by the frame that
made the allocation (the first frame below the allocator):

    ALLOC_SITE owner=layer|driver|other site=<module or function> via=<the outermost layer frame> n=<reports> bytes=<sum>

owner=layer: the allocating frame is the layer's own code (a real layer leak). owner=driver: it is in a driver module
(libnvidia-*, libGLX_nvidia, libvulkan_*, libxcb, ...) and the layer frame only forwarded the call: compare with the same
scenario without the layer before calling it the driver's. Exit status 1 when any owner=layer group exists.
"""
import re
import sys

FRAME = re.compile(r"^\s*#(\d+)\s+0x[0-9a-fA-F]+\s*(.*)$")
LEAK = re.compile(r"^(Direct|Indirect) leak of (\d+) byte\(s\) in (\d+) object\(s\) allocated from:")
ALLOCATORS = ("malloc", "calloc", "realloc", "operator new", "aligned_alloc", "posix_memalign", "strdup", "memalign")
LAYER = "libVkLayer_wdb_afr.so"


def frame_owner(text):
    if LAYER in text or "/src/layer/" in text:
        return "layer"
    if "libasan" in text or "libubsan" in text:
        return "runtime"
    return "driver" if re.search(r"lib(nvidia|GLX_nvidia|vulkan_|xcb|X11|wayland|drm|dbus)", text) else "other"


def site_name(text):
    m = re.search(r"\{([^}]+)\}", text)  # the module, as stack_trace_format '{%m}' prints it
    mod = m.group(1).rsplit("/", 1)[-1] if m else "?"
    fn = re.search(r"(?:^| )in (\S+)", text)
    return f"{mod}:{fn.group(1)}" if fn and frame_owner(text) == "layer" else mod


def main():
    groups = {}
    try:
        with open(sys.argv[1], errors="replace") as f:
            lines = f.read().splitlines()
    except FileNotFoundError:  # classify.py writes the findings file only when a report has a layer frame
        lines = []
    i = 0
    while i < len(lines):
        m = LEAK.match(lines[i])
        if not m:
            i += 1
            continue
        nbytes = int(m.group(2))
        frames = []
        i += 1
        while i < len(lines) and FRAME.match(lines[i]):
            frames.append(FRAME.match(lines[i]).group(2))
            i += 1
        body = [t for t in frames if frame_owner(t) != "runtime" and not any(re.match(rf"(?:\S+ )?in {re.escape(a)}\b", t) for a in ALLOCATORS)]
        if not body:
            continue
        top = body[0]
        layer_frames = [t for t in frames if frame_owner(t) == "layer"]
        if not layer_frames:
            continue
        via = re.sub(r"\s*\{.*", "", layer_frames[-1])
        via = re.sub(r"^in ", "", via)[:140]
        key = (frame_owner(top), site_name(top), via)
        n, b = groups.get(key, (0, 0))
        groups[key] = (n + 1, b + nbytes)
    bad = 0
    for (owner, site, via), (n, b) in sorted(groups.items()):
        print(f"ALLOC_SITE owner={owner} site={site} via={via} n={n} bytes={b}")
        bad += owner == "layer"
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
