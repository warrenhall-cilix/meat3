"""WDB mirror-mode code generator (Stage 1, WP2): Vulkan registry -> src/generated/mirror_*.{h,cpp}.

Mirror mode shows the application ONE device while the layer drives two real devices, A and B:
dispatchable handles are A's real handles (mapped to B's by the layer), every device-level
non-dispatchable handle is a `Wrapped` (see src/layer/mirror/runtime.h). This module reads the
Registry (registry.py, unchanged) plus two hand-maintained inputs and writes:

  mirror_handles.h    wrapped-type enum, WrapTraits, command ids, command names
  mirror_unwrap.h/.cpp  per-struct fix functions (copy-and-unwrap for device index d), the sType table
                      and the pNext walker
  mirror_cmds.h/.cpp  mirror_<vkName>() for every allowed, non-hand-written device-level command,
                      plus hw_<vkName> externs for the hand-written ones
  mirror_table.cpp    sorted name -> function table (core version / extension gate)

Inputs:
  mirror_allow.txt      `<ext> FORWARD|SPECIAL|LAYER_INTERNAL`; anything unlisted is hidden in mirror mode
  mirror_overrides.txt  hand-written command set, guards, shared-host destinations, scopes (see the file)

Command classes (decided by shape, asserted here): create, destroy, cmd (vkCmd*), query (A only), action
(both devices). Structs that cannot reach a device-level handle are passed through untouched; the others
are shallow-copied into the per-call arena and only their handle-bearing members are rewritten.

The design follows the handle wrapping / pNext unwrapping approach of the Vulkan Validation Layers
(layer_chassis_dispatch); no VVL source is copied (see NOTICE).
"""

import fnmatch
import re
from collections import defaultdict

ALLOW_POLICIES = ("FORWARD", "SPECIAL", "LAYER_INTERNAL")
INSTANCE_HANDLES_UNWRAPPED = ("VkSurfaceKHR", "VkDebugUtilsMessengerEXT", "VkDebugReportCallbackEXT",
                              "VkDisplayKHR", "VkDisplayModeKHR")
SCOPE_KINDS = ("Render", "Conditional", "Xfb")
# `afr <class> <cmd-glob>...`: what the A pass notes in CbState::afr (afr_logic.h). render / both are flags; secondaries
# ORs the executed secondaries' flags into the primary (runtime.h afr_note_secondaries). Stage 2b P3: every generated vkCmd*
# also carries exactly one xfer decision: xfer (recorded into the xfer variant when A is outside a render scope), xfer_always
# (recorded wherever it is recorded) or none (never; emits nothing).
# Stage 2b P4: both / both_timestamp / both_event note kCbBoth with a why bit (runtime.h afr_note_both, afr_note_timestamp).
AFR_CLASSES = {"render": "afr::kCbRender", "both": None, "both_timestamp": None, "both_event": None, "secondaries": None, "xfer": None,
               "xfer_always": None, "none": None,
               # Ruling 60 (docs/AFR.md 5.4, runtime.h afr_bufw_*): GPU buffer writes the owner route would not replicate.
               # bufw_bind: the pipeline bound; bufw_draw / bufw_dispatch: work that runs the bound graphics / compute pipeline;
               # bufw_dst: the command's shared_host destination; bufw_xfb: transform feedback writes its bound buffers.
               "bufw_bind": None, "bufw_draw": None, "bufw_dispatch": None, "bufw_dst": None, "bufw_xfb": None}
AFR_XFER_DECISIONS = ("xfer", "xfer_always", "none")
# `dep <draw|dispatch|xfer|hook|none> <cmd-glob>...`: Stage 2b P5, the dependency recon (WDB_AFR_REPORT). A's pass calls
# dep::rec_draw / dep::rec_dispatch (draw, dispatch) or dep::rec_<Name> (xfer, hook; Name = the command without "vk") with the
# application's parameters when the command buffer has an access log; declared in generated/dep_hooks.h, implemented in
# src/layer/mirror/dep_record.cpp. Every generated vkCmd* is named by exactly one directive; xfer must equal the transfer
# commands of the xfer variant (afr xfer minus barriers, the query reset and vkCmdExecuteCommands: dep_logic.h kReplicatingCmds).
DEP_KINDS = ("draw", "dispatch", "xfer", "hook", "none")
DEP_NOT_TRANSFERS = ("vkCmdPipelineBarrier*", "vkCmdResetQueryPool", "vkCmdExecuteCommands")
# Stage 2b P4 `afr_query <cmd> <begin|end|reset|copy> <pool> <first> <count> [<flags>]` (runtime.h afr_note_query).
AFR_QUERY_OPS = {"begin": "Begin", "end": "End", "reset": "Reset", "copy": "Copy"}
# Stage 2b P4 (docs/stage2b/P4-results.md 3.2): the readback hook of every shared_host command, `fn(args)` after the command
# buffer state (runtime.h afr_rb_*; the generated call appends the command id). A shared_host command without an entry is a
# generator error.
AFR_RB_ARGS = {
    "vkCmdCopyBuffer": "afr_rb_copy(wd_st, dstBuffer, regionCount, pRegions",
    "vkCmdCopyBuffer2": "afr_rb_copy2(wd_st, pCopyBufferInfo",
    "vkCmdCopyBuffer2KHR": "afr_rb_copy2(wd_st, pCopyBufferInfo",
    "vkCmdCopyImageToBuffer": "afr_rb_image(wd_st, srcImage, dstBuffer, regionCount, pRegions",
    "vkCmdCopyImageToBuffer2": "afr_rb_image2(wd_st, pCopyImageToBufferInfo",
    "vkCmdCopyImageToBuffer2KHR": "afr_rb_image2(wd_st, pCopyImageToBufferInfo",
    "vkCmdCopyQueryPoolResults": "afr_rb_query(wd_st, queryPool, firstQuery, queryCount, dstBuffer, dstOffset, stride, flags",
    "vkCmdFillBuffer": "afr_rb_fill(wd_st, dstBuffer, dstOffset, size",
    "vkCmdUpdateBuffer": "afr_rb_update(wd_st, dstBuffer, dstOffset, dataSize",
    "vkCmdWriteBufferMarkerAMD": "afr_rb_marker(wd_st, dstBuffer, dstOffset",
    "vkCmdWriteBufferMarker2AMD": "afr_rb_marker(wd_st, dstBuffer, dstOffset",
}
# Stage 2b P10 (ruling 27): transfer commands with a buffer source. A source in readback-class memory (kFlagHostRead) lists the
# bytes the command reads, copied from A's mapping to B's at submit (runtime.h csrc_wanted; memory.cpp). (source, hook call)
# Stage 2b P6 (afr_depsync.cpp): the record hooks that note the layout a recording leaves an image in (runtime.h CbState::dsync).
DSYNC_HOOKS = {
    "vkCmdPipelineBarrier": "dsync_rec_barriers(wd_st, imageMemoryBarrierCount, pImageMemoryBarriers)",
    "vkCmdWaitEvents": "dsync_rec_barriers(wd_st, imageMemoryBarrierCount, pImageMemoryBarriers)",
    "vkCmdPipelineBarrier2": "dsync_rec_dep_info(wd_st, 1, pDependencyInfo)",
    "vkCmdPipelineBarrier2KHR": "dsync_rec_dep_info(wd_st, 1, pDependencyInfo)",
    "vkCmdWaitEvents2": "dsync_rec_dep_info(wd_st, eventCount, pDependencyInfos)",
    "vkCmdWaitEvents2KHR": "dsync_rec_dep_info(wd_st, eventCount, pDependencyInfos)",
    "vkCmdBeginRenderPass": "dsync_rec_render_pass(wd_st, pRenderPassBegin)",
    "vkCmdBeginRenderPass2": "dsync_rec_render_pass(wd_st, pRenderPassBegin)",
    "vkCmdBeginRenderPass2KHR": "dsync_rec_render_pass(wd_st, pRenderPassBegin)",
    "vkCmdExecuteCommands": "dsync_rec_execute(wd_st, commandBufferCount, pCommandBuffers)",
}
CSRC_ARGS = {
    "vkCmdCopyBuffer": ("srcBuffer", "csrc_copy(wd_st, srcBuffer, regionCount, pRegions)"),
    "vkCmdCopyBuffer2": ("pCopyBufferInfo->srcBuffer", "csrc_copy2(wd_st, pCopyBufferInfo)"),
    "vkCmdCopyBuffer2KHR": ("pCopyBufferInfo->srcBuffer", "csrc_copy2(wd_st, pCopyBufferInfo)"),
    "vkCmdCopyBufferToImage": ("srcBuffer", "csrc_image(wd_st, srcBuffer, dstImage, regionCount, pRegions)"),
    "vkCmdCopyBufferToImage2": ("pCopyBufferToImageInfo->srcBuffer", "csrc_image2(wd_st, pCopyBufferToImageInfo)"),
    "vkCmdCopyBufferToImage2KHR": ("pCopyBufferToImageInfo->srcBuffer", "csrc_image2(wd_st, pCopyBufferToImageInfo)"),
}
SIMPLE_IDENT = re.compile(r"^[A-Za-z_]\w*$")
SIMPLE_COUNT = re.compile(r"^[A-Za-z_]\w*(->[A-Za-z_]\w*)?$")


def die(msg):
    raise SystemExit("mirror: " + msg)


def banner(reg):
    return "// GENERATED by codegen/gen.py (mirror.py) from vk.xml %s — do not edit\n" % reg.header_version


def guarded(protect, text):
    if not protect:
        return text
    return "#ifdef %s\n%s#endif  // %s\n" % (protect, text, protect)


def expand_braces(s):
    m = re.search(r"\{([^{}]*)\}", s)
    if not m:
        return [s]
    out = []
    for alt in m.group(1).split(","):
        out += expand_braces(s[:m.start()] + alt + s[m.end():])
    return out


# ---------------------------------------------------------------------------
# Inputs
# ---------------------------------------------------------------------------
def load_allow(path):
    allow = {}
    with open(path, encoding="utf-8") as f:
        for no, line in enumerate(f, 1):
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            parts = line.split()
            if len(parts) != 2 or parts[1] not in ALLOW_POLICIES:
                die("%s:%d: expected '<extension> %s'" % (path, no, "|".join(ALLOW_POLICIES)))
            allow[parts[0]] = parts[1]
    return allow


class Overrides:
    def __init__(self, path):
        self.hw = []                 # ordered, de-duplicated
        self.hide_ext = set()
        self.hide_cmd = []
        self.hide_struct = []
        self.hw_struct = set()
        self.skip_struct = set()
        self.guard = {}              # "Struct.member" | "cmd.param" -> expr
        self.nofilter = set()
        self.shared_host = {}        # cmd -> expr
        self.gpu_write = defaultdict(list)  # cmd -> [(kind, expr, count expr or None)]: A-side GPU-write checks (WP11b)
        self.inherit_flag = {}       # cmd -> source expr (kFlagUploadClass inherited by the created object)
        self.post_create = {}        # cmd -> hand-written hook called with the command's parameters after a successful create
        self.scope = {}              # cmd -> (role, kind)
        self.force = {}              # cmd -> "both" | "a_only"
        self.afr = []                # [(class, cmd glob, where)]: resolved against the generated commands (Mirror._afr)
        self.dep = []                # [(kind, cmd glob, where)]: Stage 2b P5 recon hooks (Mirror._dep)
        self.afr_query = {}          # cmd -> (op, pool, first, count, flags or "0") (Stage 2b P4)
        self.afr_read = {}           # cmd -> [(expr, count or None)]: GPU reads of readback memory (Stage 2b P4, critique 8)
        # Chaos exec (docs/CHAOS_EXEC.md 3.6.4): queue families / memory types B receives, and hooks on B's copy of a struct
        self.b_family = defaultdict(list)    # struct -> [member]: mapped for B (hetero_map_family)
        self.b_family_barrier = []           # structs whose src/dstQueueFamilyIndex are rewritten for B (hetero_barrier)
        self.b_family_hw = set()             # "Struct.member" / "cmd.param" the hand-written code maps (documentation, completeness)
        self.b_memtype_hw = set()
        self.b_extra = defaultdict(list)     # struct -> [hook]: called on B's copy under hetero
        with open(path, encoding="utf-8") as f:
            for no, raw in enumerate(f, 1):
                line = raw.split("#", 1)[0].strip()
                if not line:
                    continue
                key, _, rest = line.partition(" ")
                rest = rest.strip()
                where = "%s:%d" % (path, no)
                names = [n for tok in rest.split() for n in expand_braces(tok)]
                if key == "hw":
                    for n in names:
                        if n not in self.hw:
                            self.hw.append(n)
                elif key == "hide_ext":
                    self.hide_ext.update(names)
                elif key == "hide_cmd":
                    self.hide_cmd += names
                elif key == "hide_struct":
                    self.hide_struct += names
                elif key == "hw_struct":
                    self.hw_struct.update(names)
                elif key == "skip_struct":
                    self.skip_struct.update(names)
                elif key == "nofilter":
                    self.nofilter.update(names)
                elif key == "guard":
                    k, _, expr = rest.partition(" ")
                    if not expr.strip():
                        die("%s: guard needs an expression" % where)
                    self.guard[k] = expr.strip()
                elif key == "shared_host":
                    toks = rest.split(None, 1)
                    for n in expand_braces(toks[0]):
                        self.shared_host[n] = toks[1].strip()
                        self.gpu_write[n].append(("Xfer", toks[1].strip(), None))
                elif key in ("gpu_write_image", "gpu_write_xfb", "bound_sets"):
                    toks = rest.split()
                    if len(toks) != (2 if key == "gpu_write_image" else 3):
                        die("%s: %s <cmd> <expr>%s" % (where, key, "" if key == "gpu_write_image" else " <count>"))
                    for n in expand_braces(toks[0]):
                        kind = {"gpu_write_image": "Image", "gpu_write_xfb": "Xfb", "bound_sets": "Sets"}[key]
                        self.gpu_write[n].append((kind, toks[1], toks[2] if len(toks) > 2 else None))
                elif key in ("inherit_flag", "post_create"):
                    toks = rest.split()
                    if len(toks) != 2:
                        die("%s: %s <cmd> <%s>" % (where, key, "src" if key == "inherit_flag" else "hook"))
                    for n in expand_braces(toks[0]):
                        getattr(self, key)[n] = toks[1]
                elif key == "scope":
                    kind, role = names[0], names[1]
                    if kind not in SCOPE_KINDS or role not in ("open", "close"):
                        die("%s: scope <%s> <open|close> <cmd>..." % (where, "|".join(SCOPE_KINDS)))
                    for n in names[2:]:
                        self.scope[n] = (role, kind)
                elif key == "force":
                    if names[0] not in ("both", "a_only"):
                        die("%s: force <both|a_only> <cmd>..." % where)
                    for n in names[1:]:
                        self.force[n] = names[0]
                elif key == "afr_query":
                    toks = rest.split()
                    if len(toks) not in (5, 6) or toks[1] not in AFR_QUERY_OPS:
                        die("%s: afr_query <cmd> <%s> <pool> <first> <count> [<flags>]" % (where, "|".join(AFR_QUERY_OPS)))
                    for n in expand_braces(toks[0]):
                        self.afr_query[n] = (toks[1], toks[2], toks[3], toks[4], toks[5] if len(toks) == 6 else "0")
                elif key == "afr_read":
                    toks = rest.split()
                    if len(toks) not in (2, 3):
                        die("%s: afr_read <cmd> <buffer-expr> [<count>]" % where)
                    for n in expand_braces(toks[0]):
                        self.afr_read.setdefault(n, []).append((toks[1], toks[2] if len(toks) == 3 else None))
                elif key == "afr":
                    if not names or names[0] not in AFR_CLASSES or len(names) < 2:
                        die("%s: afr <%s> <cmd-glob>..." % (where, "|".join(AFR_CLASSES)))
                    for n in names[1:]:
                        self.afr.append((names[0], n, where))
                elif key == "b_family":
                    for n in names:
                        st, _, mem = n.partition(".")
                        if not mem:
                            die("%s: b_family <Struct.member>..." % where)
                        self.b_family[st].append(mem)
                elif key == "b_family_barrier":
                    self.b_family_barrier += names
                elif key == "b_family_hw":
                    self.b_family_hw.update(names)
                elif key == "b_memtype_hw":
                    self.b_memtype_hw.update(names)
                elif key == "b_extra":
                    toks = rest.split()
                    if len(toks) != 2:
                        die("%s: b_extra <Struct> <hook>" % where)
                    for n in expand_braces(toks[0]):
                        self.b_extra[n].append(toks[1])
                elif key == "dep":
                    if not names or names[0] not in DEP_KINDS or len(names) < 2:
                        die("%s: dep <%s> <cmd-glob>..." % (where, "|".join(DEP_KINDS)))
                    for n in names[1:]:
                        self.dep.append((names[0], n, where))
                else:
                    die("%s: unknown directive '%s'" % (where, key))

    def hidden_cmd(self, name):
        return any(fnmatch.fnmatchcase(name, g) for g in self.hide_cmd)

    def hidden_struct(self, name):
        return any(fnmatch.fnmatchcase(name, g) for g in self.hide_struct)


def subst_guard(expr, names, prefix):
    """Prefix bare identifiers that are members/params (not already member-accessed)."""
    def rep(m):
        tok = m.group(0)
        before = expr[:m.start()].rstrip()
        if tok in names and not before.endswith((".", "->")):
            return prefix + tok
        return tok
    return re.sub(r"[A-Za-z_]\w*", rep, expr)


# ---------------------------------------------------------------------------
# Model
# ---------------------------------------------------------------------------
class Mirror:
    def __init__(self, reg, ext_policy, allow, ov):
        self.reg, self.ext_policy, self.allow, self.ov = reg, ext_policy, allow, ov
        self.guards_used = set()
        self.nofilter_used = set()
        self.b_family_used = set()
        self._providers()
        self._check_inputs()
        self._wrapped_types()
        self._structs()
        self._commands()

    # ---- providers / allowedness -------------------------------------------
    def _providers(self):
        reg = self.reg
        self.prov = defaultdict(list)    # (kind, canonical name) -> [Interface]
        self.exact = defaultdict(list)   # (kind, exact name) -> [Interface]
        for i in reg.interfaces:
            if not i.available:
                continue
            seen = set()
            for kind, name, ok in i.requires:
                if not ok or kind == "enum":
                    continue
                if kind == "type":
                    key = reg.canon(name)
                elif name in reg.commands:
                    key = reg.canon_cmd(name)
                else:
                    continue
                if (kind, key, i.name) not in seen:
                    seen.add((kind, key, i.name))
                    self.prov[(kind, key)].append(i)
                self.exact[(kind, name)].append(i)

    def _check_inputs(self):
        names = {i.name for i in self.reg.interfaces}
        for e in list(self.allow) + sorted(self.ov.hide_ext):
            if e not in names:
                print("mirror: warning: extension %s is not in the registry" % e)
        for n in self.ov.hw + list(self.ov.gpu_write) + list(self.ov.inherit_flag) + list(self.ov.post_create) + list(self.ov.scope) + list(self.ov.force):
            if n not in self.reg.commands:
                print("mirror: warning: command %s is not in the registry" % n)

    def is_core(self, i):
        return i.kind == "feature"

    def vetoed(self, i):
        return i.kind != "feature" and (self.ext_policy(i.name) == "HIDE" or i.name in self.ov.hide_ext)

    def ext_allowed(self, i):
        """An extension offers items in mirror mode: listed FORWARD/SPECIAL, or promoted to a core version
        (its names are aliases of core functionality) unless explicitly hidden or LAYER_INTERNAL."""
        if i.kind == "feature" or self.vetoed(i):
            return False
        pol = self.allow.get(i.name)
        if pol:
            return pol in ("FORWARD", "SPECIAL")
        return bool(i.promotedto and i.promotedto.startswith(("VK_VERSION_", "VK_BASE_VERSION_")))

    def allowed_key(self, key):
        ifs = self.prov.get(key, [])
        core = any(self.is_core(i) for i in ifs)
        if not core and any(self.vetoed(i) for i in ifs):
            return False          # items that core also provides are hidden via hide_cmd/hide_struct
        return core or any(self.ext_allowed(i) for i in ifs)

    def gate(self, name):
        """(core version as VK_MAKE_API_VERSION args or None, sorted allowed extension names)."""
        ifs = self.exact.get(("command", name), [])
        core = [i for i in ifs if self.is_core(i)]
        ver = None
        if core:
            ver = min(tuple(int(x) for x in re.search(r"_VERSION_(\d+)_(\d+)$", i.name).groups()) for i in core)
        exts = sorted({i.name for i in ifs if self.ext_allowed(i)})
        return ver, exts

    # ---- handle types --------------------------------------------------------
    def _device_ancestor(self, name):
        reg = self.reg
        stack, seen = [name], set()
        while stack:
            t = stack.pop()
            if t == "VkDevice":
                return True
            if t in seen or t not in reg.types:
                continue
            seen.add(t)
            p = reg.types[t].parent
            if p:
                stack += p.split(",")
        return False

    def _wrapped_types(self):
        reg = self.reg
        self.wrapped = []
        for name in sorted(reg.types):
            t = reg.types[name]
            if t.category != "handle" or t.alias or t.dispatchable:
                continue
            if name in INSTANCE_HANDLES_UNWRAPPED or not self._device_ancestor(name):
                continue
            if not reg.type_available(name) or not self.allowed_key(("type", name)):
                continue
            self.wrapped.append(name)
        self.wrapped_set = set(self.wrapped)

    # ---- structs ---------------------------------------------------------------
    def member_kind(self, st, m):
        """How a struct member / param carries handles: None | wh | wh_arr | cb | cb_arr | s | s_arr | s_emb."""
        reg = self.reg
        if m.name in ("sType", "pNext"):
            return None
        T = reg.canon(m.type)
        ty = reg.types.get(T)
        if ty is None:
            return None
        if ty.category == "handle":
            if T in self.wrapped_set:
                kind = "wh"
            elif T == "VkCommandBuffer":
                kind = "cb"
            elif T in INSTANCE_HANDLES_UNWRAPPED or (not ty.dispatchable):
                return None
            else:
                die("%s.%s: dispatchable handle %s in an allowed struct needs a decision" % (st, m.name, T))
            if m.array:
                die("%s.%s: fixed array of handles" % (st, m.name))
            if m.ptr == 0:
                return kind
            if m.ptr == 1 and m.const and m.len and m.len[0] != "null-terminated":
                return kind + "_arr"
            die("%s.%s: unsupported handle member shape (%s)" % (st, m.name, m.decl))
        if ty.category in ("struct", "union"):
            return "S"  # resolved against the reach sets by the caller
        return None

    def _structs(self):
        reg, ov = self.reg, self.ov
        self.structs = {}   # canonical name -> Type (allowed, with members)
        for name, t in sorted(reg.types.items()):
            if t.category != "struct" or t.alias or not t.members:
                continue
            if not reg.type_available(name) or not self.allowed_key(("type", name)) or ov.hidden_struct(name):
                continue
            self.structs[name] = t
        self.unions = {n for n, t in reg.types.items() if t.category == "union"}
        extends = defaultdict(list)    # struct -> structs that may extend it
        for n, t in self.structs.items():
            for e in t.structextends:
                extends[reg.canon(e)].append(n)
        self.extenders = extends
        R, P = set(), set()
        for n in ov.hw_struct:
            if n in self.structs:
                R.add(n)
        for n in list(ov.b_family) + list(ov.b_extra):  # chaos exec: copied into the arena for B even without handles
            if n not in self.structs:
                die("b_family / b_extra: %s is not an allowed struct" % n)
            R.add(n)
        changed = True
        while changed:
            changed = False
            for n, t in self.structs.items():
                if n in R or t.returnedonly or n in ov.skip_struct:
                    continue
                for m in t.members:
                    k = self.member_kind(n, m)
                    if k is None:
                        continue
                    if k == "S":
                        T = reg.canon(m.type)
                        if T in self.unions:
                            continue
                        if (T in R or T in P) and (m.ptr == 0 or m.const):
                            R.add(n)
                            changed = True
                            break
                    else:
                        R.add(n)
                        changed = True
                        break
            for n, t in self.structs.items():
                if n in P or not any(m.name == "pNext" for m in t.members):
                    continue
                if any(y in R for y in extends.get(n, [])):
                    P.add(n)
                    changed = True
        self.R, self.P = R, P
        self.full = R | P

    def fixname(self, s):
        """Fixer to call for struct s: fixo_ (also rebuilds pNext) or fix_ (members only)."""
        return ("fixo_" if s in self.P or s in self.ov.hw_struct else "fix_") + s

    # ---- commands ----------------------------------------------------------------
    def _commands(self):
        reg, ov = self.reg, self.ov
        self.hw = []
        for n in ov.hw:
            if n not in reg.commands:
                continue
            ver, exts = self.gate(n)
            # hand-written commands are in the table when core, or provided by an allowed extension
            if ver is None and not exts:
                continue
            self.hw.append(n)
        hw_set = set(ov.hw)
        self.gen = []
        for name in sorted(reg.commands):
            cmd = reg.commands[name]
            if name in hw_set or not reg.available("command", name) or reg.command_level(cmd) != "device":
                continue
            canon = reg.canon_cmd(name)
            if not self.allowed_key(("command", canon)) or ov.hidden_cmd(name) or ov.hidden_cmd(canon):
                continue
            ver, exts = self.gate(name)
            if ver is None and not exts:
                continue    # only provided by hidden / unlisted extensions under this name
            self.gen.append(name)
        self.cls = {n: self.classify(reg.commands[n]) for n in self.gen}
        ids = sorted(set(self.gen) | set(self.hw))
        self.cmd_ids = {n: i for i, n in enumerate(ids)}
        self._afr()

    def _afr(self):
        """`afr` directives -> {cmd: set of classes}. A glob that matches no generated vkCmd* is a typo (or a command
        outside the allowed set) and fails the build like the other directives."""
        self.afr = defaultdict(set)
        where_of = {}  # (cmd, class) -> the directive that gave it (first one)
        for kls, pat, where in self.ov.afr:
            hits = [n for n in self.gen if fnmatch.fnmatchcase(n, pat)]
            if not hits:
                die("%s: afr %s names %s, which matches no generated command" % (where, kls, pat))
            for n in hits:
                if self.cls[n] != "cmd":
                    die("%s: afr names %s, which is not a vkCmd* command" % (where, n))
                if kls == "secondaries" and not {"pCommandBuffers", "commandBufferCount"} <= {p.name for p in self.reg.commands[n].params}:
                    die("%s: afr secondaries names %s, which has no pCommandBuffers / commandBufferCount" % (where, n))
                self.afr[n].add(kls)
                where_of.setdefault((n, kls), where)
        self._check_xfer(where_of)
        self._dep()

    def _dep(self):
        """Stage 2b P5: `dep` directives -> {cmd: kind}. Every generated vkCmd* is named by exactly one directive (the
        authoritative list is the generated one, critique item 11); a glob that matches nothing fails the build."""
        self.dep = {}
        where_of = {}
        for kind, pat, where in self.ov.dep:
            hits = [n for n in self.gen if fnmatch.fnmatchcase(n, pat)]
            if not hits:
                die("%s: dep %s names %s, which matches no generated command" % (where, kind, pat))
            for n in hits:
                if self.cls[n] != "cmd":
                    die("%s: dep names %s, which is not a vkCmd* command" % (where, n))
                if n in self.dep:
                    die("%s: dep %s names %s, already dep %s at %s: one directive per command" % (where, kind, n, self.dep[n], where_of[n]))
                self.dep[n] = kind
                where_of[n] = where
        cmds = [n for n in self.gen if self.cls[n] == "cmd"]
        missing = [n for n in cmds if n not in self.dep]
        if missing:
            die("dep: every generated vkCmd* needs a dep directive (draw / dispatch / xfer / hook / none); missing: " + " ".join(sorted(missing)))
        xfer = sorted(n for n in cmds if self.dep[n] == "xfer")
        want = sorted(n for n in cmds if "xfer" in self.afr.get(n, set()) and not any(fnmatch.fnmatchcase(n, g) for g in DEP_NOT_TRANSFERS))
        if xfer != want:
            die("dep xfer must name exactly the transfer commands of afr xfer (dep_logic.h kReplicatingCmds); extra: %s; missing: %s" % (
                " ".join(sorted(set(xfer) - set(want))) or "-", " ".join(sorted(set(want) - set(xfer))) or "-"))

    def _check_xfer(self, where_of):
        """Stage 2b P3 (docs/stage2b/P3-xfer-variant.md 3.2): every generated vkCmd* carries exactly one xfer decision, so a
        command added to the allowed set later cannot pass without someone deciding whether the device that skips a frame
        replays it."""
        cmds = [n for n in self.gen if self.cls[n] == "cmd"]
        missing = [n for n in cmds if not (self.afr.get(n, set()) & set(AFR_XFER_DECISIONS))]
        if missing:
            die("afr: every generated vkCmd* needs exactly one of afr xfer / xfer_always / none; unclassified: " + " ".join(sorted(missing)))
        for n in cmds:
            k = self.afr[n]
            dec = sorted(k & set(AFR_XFER_DECISIONS))
            w = where_of.get((n, dec[-1]), "?")
            cmd = self.reg.commands[n]
            role = self.ov.scope.get(n, (None, None))
            if "xfer" in k and "render" in k:
                die("%s: afr xfer on %s, which is render work: the xfer variant never contains render work" % (where_of[(n, "xfer")], n))
            if "xfer_always" in k and "render" in k:
                if role != ("open", "Render") or not any(p.type == "VkRenderPassBeginInfo" and p.ptr == 1 for p in cmd.params):
                    die("%s: afr xfer_always with render on %s: only a legacy render-pass begin (scope Render open with a "
                        "VkRenderPassBeginInfo*) may be both" % (where_of[(n, "xfer_always")], n))
            if len(dec) > 1:
                die("%s: afr %s on %s: a command carries exactly one of xfer / xfer_always / none" % (w, " and ".join(dec), n))
            if "xfer" in k and cmd.attrs.get("renderpass") == "inside":
                die("%s: afr xfer on %s, which is only valid inside a render pass: it could never be recorded (use xfer_always "
                    "or none)" % (where_of[(n, "xfer")], n))
            if "xfer" in k and {"pCommandBuffers", "commandBufferCount"} <= {p.name for p in cmd.params} and "secondaries" not in k:
                die("%s: afr xfer on %s needs afr secondaries as well (its variant executes the secondaries' variants)" % (where_of[(n, "xfer")], n))

    def is_wrapped_param(self, p):
        return self.reg.canon(p.type) in self.wrapped_set

    def classify(self, cmd):
        reg, ov = self.reg, self.ov
        first = reg.canon(cmd.params[0].type)
        if first not in ("VkDevice", "VkQueue", "VkCommandBuffer"):
            die("%s: unexpected first parameter type %s" % (cmd.name, first))
        for p in cmd.params:
            if p.name.startswith("wd_"):
                die("%s: parameter %s collides with generated locals" % (cmd.name, p.name))
        if cmd.name in ov.force:
            return {"both": "action", "a_only": "query"}[ov.force[cmd.name]]
        if first == "VkCommandBuffer":
            if not cmd.name.startswith("vkCmd"):
                die("%s: command-buffer command without vkCmd prefix; decide in mirror_overrides.txt" % cmd.name)
            return "cmd"
        outs = [p for p in cmd.params[1:] if p.ptr >= 1 and not p.const]
        out_h = [p for p in outs if self.is_wrapped_param(p)]
        if out_h:
            if first != "VkDevice" or not re.match(r"vk(Create|Allocate)", cmd.name):
                die("%s: outputs a wrapped handle but is not vkCreate*/vkAllocate* on a device" % cmd.name)
            return "create"
        if re.match(r"vk(Destroy|Free)", cmd.name):
            hs = [p for p in cmd.params[1:] if p.ptr == 0 and self.is_wrapped_param(p)]
            if first == "VkDevice" and len(hs) == 1:
                return "destroy"
            die("%s: vkDestroy*/vkFree* shape not understood" % cmd.name)
        if outs:
            return "query"
        return "action"

    # ---- code generation helpers -----------------------------------------------------
    def need_guard(self, key, what):
        if key not in self.ov.guard:
            die("noautovalidity handle %s has no guard: add `guard %s <expr>` to mirror_overrides.txt" % (what, key))
        self.guards_used.add(key)
        return self.ov.guard[key]


def commands_report(mi):
    c = defaultdict(int)
    for n in mi.gen:
        c[mi.cls[n]] += 1
    return dict(sorted(c.items()))


# ---------------------------------------------------------------------------
# Emitters
# ---------------------------------------------------------------------------
def required_guards(mi):
    """Every noautovalidity wrapped-handle member of an allowed struct, and param of a generated command."""
    reg = mi.reg
    req = {}
    for n, t in sorted(mi.structs.items()):
        for m in t.members:
            if m.attrs.get("noautovalidity") and reg.canon(m.type) in mi.wrapped_set:
                req["%s.%s" % (n, m.name)] = "%s.%s" % (n, m.name)
    for n in mi.gen:
        for p in reg.commands[n].params:
            if p.attrs.get("noautovalidity") and reg.canon(p.type) in mi.wrapped_set:
                req["%s.%s" % (n, p.name)] = "%s.%s" % (n, p.name)
    return req


def check_overrides(mi):
    """Typos in the overrides must not pass silently."""
    gen = set(mi.gen)
    for n in list(mi.ov.gpu_write) + list(mi.ov.inherit_flag) + list(mi.ov.post_create) + list(mi.ov.scope) + list(mi.ov.afr_query) + list(mi.ov.afr_read):
        if n not in gen:
            die("override names %s, which is not a generated command" % n)
    for n in CSRC_ARGS:
        if n not in gen:
            die("CSRC_ARGS names %s, which is not a generated command (Stage 2b P10)" % n)
    for n in mi.ov.shared_host:
        if n in gen and n not in AFR_RB_ARGS:
            die("shared_host %s has no readback hook in mirror.py AFR_RB_ARGS (Stage 2b P4)" % n)
    for n in list(mi.ov.inherit_flag) + list(mi.ov.post_create):
        if mi.cls.get(n) != "create":
            die("inherit_flag / post_create names %s, which is not a create command" % n)
    for n in mi.ov.hw_struct | mi.ov.skip_struct:
        if n not in mi.reg.types:
            die("hw_struct/skip_struct names unknown struct %s" % n)
    unused = sorted(k for k in mi.ov.nofilter if k not in mi.nofilter_used)
    if unused:
        die("nofilter entries that match no struct-array member or command parameter: " + ", ".join(unused))
    for k in sorted(mi.ov.force):
        if k not in gen:
            die("force names %s, which is not a generated command" % k)


def check_guards(mi):
    req = required_guards(mi)
    missing = [k for k in sorted(req) if k not in mi.ov.guard]
    if missing:
        die("noautovalidity handle members without a guard in mirror_overrides.txt:\n  " + "\n  ".join(missing))
    for k in sorted(mi.ov.guard):
        s, _, mem = k.partition(".")
        if s in mi.reg.commands:
            if not any(p.name == mem for p in mi.reg.commands[s].params):
                die("guard %s: no such parameter" % k)
        elif s in mi.reg.types:
            if not any(m.name == mem for m in mi.reg.types[mi.reg.canon(s)].members):
                die("guard %s: no such member" % k)
        else:
            die("guard %s: unknown struct or command" % k)
        if mi.ov.guard[k] == "hw" and s not in mi.ov.hw_struct and s not in mi.ov.skip_struct:
            die("guard %s hw: struct is not in hw_struct/skip_struct" % k)
    return req


def member_array_count(mi, st, m):
    """Name of the same-struct member that counts array member m (or die)."""
    ln = m.len[0]
    if not SIMPLE_IDENT.match(ln) or not any(x.name == ln for x in mi.reg.types[st].members):
        die("%s.%s: array length '%s' is not a sibling member; add an override" % (st, m.name, ln))
    return ln


def emit_struct_fix(mi, name, fix_decls, filterable):
    """Body of fix_<S> / fixo_<S>; returns (decl_lines, definition_text)."""
    reg, ov = mi.reg, mi.ov
    t = mi.structs[name]
    names = {m.name for m in t.members}
    body = []
    if name in mi.R:
        for m in t.members:
            kind = mi.member_kind(name, m)
            if kind is None:
                continue
            key = "%s.%s" % (name, m.name)
            guard = None
            if key in ov.guard:
                guard = subst_guard(ov.guard[key], names, "o->")
                mi.guards_used.add(key)
            elif m.attrs.get("noautovalidity") and kind != "S":
                mi.need_guard(key, key)
            stmts = None
            T = reg.canon(m.type)
            if kind == "wh":
                stmts = "o->%s = unwrap_h(o->%s, d, c);" % (m.name, m.name)
            elif kind == "cb":
                stmts = "o->%s = unwrap_cb(o->%s, d, c);" % (m.name, m.name)
            elif kind == "wh_arr":
                cnt = member_array_count(mi, name, m)
                stmts = "o->%s = unwrap_harr(o->%s, static_cast<uint32_t>(o->%s), d, c);" % (m.name, m.name, cnt)
            elif kind == "cb_arr":
                cnt = member_array_count(mi, name, m)
                stmts = ("{\n        uint32_t wd_n = static_cast<uint32_t>(o->%s);\n"
                         "        o->%s = unwrap_cbarr(o->%s, &wd_n, d, c);\n"
                         "        o->%s = static_cast<decltype(o->%s)>(wd_n);\n    }" % (cnt, m.name, m.name, cnt, cnt))
            elif kind == "S":
                if T in mi.unions or not (T in mi.R or T in mi.P) or not (m.ptr == 0 or m.const):
                    continue
                fx = mi.fixname(T)
                if m.array:
                    die("%s: fixed array of handle-bearing structs" % key)
                if m.ptr == 0:
                    stmts = "%s(&o->%s, d, c);" % (fx, m.name)
                elif m.ptr == 1 and m.len and m.len[0] != "null-terminated":
                    cnt = member_array_count(mi, name, m)
                    mode = "FilterMode::Never" if key in ov.nofilter else "FilterMode::IfAllowed"
                    mi.nofilter_used.add(key)
                    filterable.add(key)
                    stmts = ("{\n        uint32_t wd_n = static_cast<uint32_t>(o->%s);\n"
                             "        o->%s = fix_arr(o->%s, &wd_n, d, c, %s, %s, nullptr);\n"
                             "        o->%s = static_cast<decltype(o->%s)>(wd_n);\n    }" % (
                                 cnt, m.name, m.name, fx, mode, cnt, cnt))
                elif m.ptr == 1:
                    stmts = "o->%s = fix_ptr(o->%s, d, c, %s);" % (m.name, m.name, fx)
                else:
                    die("%s: pointer-to-pointer to a handle-bearing struct" % key)
            if stmts is None:
                continue
            body.append(("    if (%s) " % guard if guard else "    ") + stmts)
    # Chaos exec (docs/CHAOS_EXEC.md 3.6.4): B's copy under a mismatched pair; nothing happens outside hetero (c.md is set by the
    # generated command, md->hetero only for a hetero pair).
    for mem in ov.b_family.get(name, []):
        if mem not in names:
            die("b_family %s.%s: no such member" % (name, mem))
        mi.b_family_used.add("%s.%s" % (name, mem))
        body.append("    if (d == 1 && c.md && c.md->hetero) o->%s = hetero_map_family(c, o->%s);" % (mem, mem))
    if name in ov.b_family_barrier:
        if not {"srcQueueFamilyIndex", "dstQueueFamilyIndex"} <= names:
            die("b_family_barrier %s: no queue family members" % name)
        lay = "&o->oldLayout, &o->newLayout" if {"oldLayout", "newLayout"} <= names else "nullptr, nullptr"
        for m in ("srcQueueFamilyIndex", "dstQueueFamilyIndex"):
            mi.b_family_used.add("%s.%s" % (name, m))
        body.append("    if (d == 1 && c.md && c.md->hetero) hetero_barrier(c, &o->srcQueueFamilyIndex, &o->dstQueueFamilyIndex, %s);" % lay)
    for hook in ov.b_extra.get(name, []):
        body.append("    if (d == 1 && c.md && c.md->hetero) %s(c, o);" % hook)
    return body


def emit_unwrap(mi):
    reg = mi.reg
    ov = mi.ov
    filterable = set()
    h = [banner(reg), """#pragma once

// Per-struct handle unwrapping for mirror mode.
//
// fix_<S>(o, d, c) rewrites, in place, the handle-bearing members of `o` (an arena copy of an app
// struct) for device d (0 = A, 1 = B); it does not touch pNext. fixo_<S> additionally rebuilds the
// pNext chain (walk_pnext) and exists for structs whose chain can carry handle-bearing extension
// structs. Structs that cannot reach a handle have neither: callers pass them through untouched.
// Missing objects set c.missing; a bad magic or a strict pNext failure sets c.err.

#include <vulkan/vulkan.h>

#include "layer/mirror/runtime.h"

namespace wdb::mirror {

using FixFn = void (*)(void* node, uint32_t d, UnwrapCtx& c);

struct StypeInfo {
    uint32_t stype;
    uint32_t size;      // sizeof the struct
    FixFn fix;          // nullptr: the struct carries no handles (copied as is)
    bool allowed;       // may appear in the app's pNext chains in mirror mode
    const char* name;   // VK_STRUCTURE_TYPE_...
};

// Every struct that can appear in a pNext chain (has structextends), allowed or not. Unordered.
extern const StypeInfo kStypeTable[];
extern const size_t kStypeCount;
const StypeInfo* find_stype(uint32_t stype);  // nullptr: unknown to this registry

// Returns the chain to hand to device d. If every node is known, allowed and handle-free the ORIGINAL
// pointer is returned (zero copy). Otherwise the chain is rebuilt in the arena: handle-bearing nodes are
// unwrapped, unknown / not-allowed sTypes are stripped (pnext_stripped(): once-per-sType log + counter;
// under WDB_MIRROR_STRICT it sets c.err = VK_ERROR_FEATURE_NOT_PRESENT instead).
const void* walk_pnext(const void* head, uint32_t d, UnwrapCtx& c);

enum class FilterMode : uint8_t {
    Never,       // a missing element marks the whole array missing (positional arrays)
    IfAllowed,   // element is filtered out when c.filter_ok (cmd/action classes)
    Always       // element is filtered out (top-level arrays of batch creates)
};

// Copies *in into the arena, fixes it, returns the copy. nullptr stays nullptr.
template <class S>
inline const S* fix_ptr(const S* in, uint32_t d, UnwrapCtx& c, void (*fix)(S*, uint32_t, UnwrapCtx&)) {
    if (!in) return nullptr;
    S* out = c.alloc<S>(1);
    if (!out) return nullptr;
    *out = *in;
    fix(out, d, c);
    return out;
}

// Copies in[0..*n) into the arena and fixes each element. Elements that reference an object missing on d are
// dropped (per `mode`) and counted; *n becomes the kept count; map[k] (optional) is the original index of
// kept element k.
template <class S>
inline const S* fix_arr(const S* in, uint32_t* n, uint32_t d, UnwrapCtx& c,
                        void (*fix)(S*, uint32_t, UnwrapCtx&), FilterMode mode, uint32_t* map) {
    if (!in || *n == 0) return in;
    S* out = c.alloc<S>(*n);
    if (!out) {
        *n = 0;
        return nullptr;
    }
    const bool outer = c.missing, outer_p = c.miss_present, outer_o = c.miss_other;
    bool keep_missing = false, keep_p = false, keep_o = false;
    uint32_t k = 0;
    for (uint32_t i = 0; i < *n; ++i) {
        out[k] = in[i];
        c.missing = c.miss_present = c.miss_other = false;
        fix(&out[k], d, c);
        if (c.missing && (mode == FilterMode::Always || (mode == FilterMode::IfAllowed && c.filter_ok))) {
            count_missing(c, c.cmd_id, d);  // one element: a presentation drop when only presentation objects were missing
            continue;
        }
        if (c.missing) keep_missing = true;
        keep_p = keep_p || c.miss_present;
        keep_o = keep_o || c.miss_other;
        if (map) map[k] = i;
        ++k;
    }
    c.missing = outer || keep_missing;
    c.miss_present = outer_p || keep_p;
    c.miss_other = outer_o || keep_o;
    *n = k;
    return out;
}

// Hand-written fixers (src/layer/mirror/descriptors_unwrap.cpp).
"""]
    cpp = [banner(reg), '#include "mirror_unwrap.h"\n\n#include <cstring>\n\nnamespace wdb::mirror {\n\n']
    decl_lines = []
    emitted = []
    for n in sorted(mi.structs):
        if n not in mi.full or n in ov.skip_struct:
            continue
        prot = reg.protect_of("type", n)
        if n in ov.hw_struct:
            decl_lines.append(guarded(prot, "void fixo_%s(%s* o, uint32_t d, UnwrapCtx& c);\n" % (n, n)))
            continue
        body = emit_struct_fix(mi, n, None, filterable)
        text = ""
        if n in mi.R:
            text += "void fix_%s(%s* o, uint32_t d, UnwrapCtx& c) {\n%s\n}\n\n" % (
                n, n, "\n".join(body) if body else "    (void)o; (void)d; (void)c;")
            decl_lines.append(guarded(prot, "void fix_%s(%s* o, uint32_t d, UnwrapCtx& c);\n" % (n, n)))
        if n in mi.P:
            call = "    fix_%s(o, d, c);\n" % n if n in mi.R else ""
            text += ("void fixo_%s(%s* o, uint32_t d, UnwrapCtx& c) {\n%s"
                     "    o->pNext = walk_pnext(o->pNext, d, c);\n}\n\n") % (n, n, call)
            decl_lines.append(guarded(prot, "void fixo_%s(%s* o, uint32_t d, UnwrapCtx& c);\n" % (n, n)))
        emitted.append(guarded(prot, text))
    h.append("".join(decl_lines))
    h.append("\n}  // namespace wdb::mirror\n")
    cpp += emitted
    # sType table
    entries, cases = [], []
    for n in sorted(mi.reg.types):
        t = mi.reg.types[n]
        if t.category != "struct" or t.alias or not t.members or not t.structextends:
            continue
        if not mi.reg.type_available(n):
            continue
        sm = t.members[0]
        if sm.name != "sType" or not sm.values:
            continue
        sval = sm.values[0]
        allowed = n in mi.structs
        fix = "nullptr"
        if allowed and n in mi.R and n not in ov.skip_struct:
            fix = "[](void* p, uint32_t d, UnwrapCtx& c) { fix_%s(static_cast<%s*>(p), d, c); }" % (n, n)
        entries.append((n, sval, allowed, fix, mi.reg.protect_of("type", n)))
    cpp.append("const StypeInfo kStypeTable[] = {\n")
    for n, sval, allowed, fix, prot in entries:
        cpp.append(guarded(prot, '    {static_cast<uint32_t>(%s), static_cast<uint32_t>(sizeof(%s)), %s, %s, "%s"},\n' % (
            sval, n, fix, "true" if allowed else "false", sval)))
    cpp.append("};\n\nconst size_t kStypeCount = sizeof(kStypeTable) / sizeof(kStypeTable[0]);\n\n")
    # lookup: switch over the sType value; the index is the position in kStypeTable (guards shift it, so
    # build the table of pointers at first use instead).
    nb = 1
    while nb < 4 * max(1, len(entries)):
        nb *= 2
    cpp.append("namespace {\n// Index of kStypeTable by sType, built once (guarded entries shift positions).\n"
               "struct StypeIndex {\n    static constexpr size_t kBuckets = @NB@;\n"
               "    const StypeInfo* bucket[kBuckets];\n"
               "    StypeIndex() : bucket{} {\n"
               "        for (size_t i = 0; i < kStypeCount; ++i) {\n"
               "            size_t h = hash(kStypeTable[i].stype);\n"
               "            while (bucket[h]) h = (h + 1) % kBuckets;\n"
               "            bucket[h] = &kStypeTable[i];\n        }\n    }\n"
               "    static size_t hash(uint32_t s) { return (s * 2654435761u >> 12) % kBuckets; }\n};\n"
               "const StypeIndex& stype_index() {\n    static const StypeIndex idx;\n    return idx;\n}\n}  // namespace\n\n"
               "const StypeInfo* find_stype(uint32_t stype) {\n    const StypeIndex& idx = stype_index();\n"
               "    size_t h = StypeIndex::hash(stype);\n"
               "    while (const StypeInfo* e = idx.bucket[h]) {\n"
               "        if (e->stype == stype) return e;\n        h = (h + 1) % StypeIndex::kBuckets;\n    }\n"
               "    return nullptr;\n}\n\n")
    cpp.append("""const void* walk_pnext(const void* head, uint32_t d, UnwrapCtx& c) {
    constexpr uint32_t kMaxNodes = 512;  // a longer chain is a cycle or garbage
    bool dirty = false;
    uint32_t n = 0;
    for (auto* in = static_cast<const VkBaseInStructure*>(head); in && n < kMaxNodes; in = in->pNext, ++n) {
        const StypeInfo* e = find_stype(static_cast<uint32_t>(in->sType));
        if (!e || !e->allowed || e->fix) {
            dirty = true;
            break;
        }
    }
    if (!dirty) return head;
    VkBaseOutStructure* first = nullptr;
    VkBaseOutStructure* last = nullptr;
    n = 0;
    for (auto* in = static_cast<const VkBaseInStructure*>(head); in && n < kMaxNodes; in = in->pNext, ++n) {
        const uint32_t st = static_cast<uint32_t>(in->sType);
        const StypeInfo* e = find_stype(st);
        if (!e || !e->allowed) {
            if (!pnext_stripped(st, e ? e->name : nullptr, c.cmd)) {
                c.fail(VK_ERROR_FEATURE_NOT_PRESENT, DropReason::PnextStrict);
                return nullptr;
            }
            continue;
        }
        auto* node = static_cast<VkBaseOutStructure*>(c.alloc_bytes(e->size));
        if (!node) return nullptr;
        std::memcpy(static_cast<void*>(node), static_cast<const void*>(in), e->size);
        if (e->fix) e->fix(node, d, c);
        node->pNext = nullptr;
        if (last) last->pNext = node;
        else first = node;
        last = node;
    }
    return first;
}

}  // namespace wdb::mirror
""")
    return {"mirror_unwrap.h": "".join(h), "mirror_unwrap.cpp": "".join(cpp).replace("@NB@", str(nb))}, len(mi.R), len(filterable)


# ---- commands --------------------------------------------------------------------------------
class Arg:
    """Per-command argument plan."""
    def __init__(self, p, kind):
        self.p, self.kind = p, kind
        self.count = None        # count expression for arrays
        self.count_param = None  # name of the count parameter if it is a plain param
        self.fix = None
        self.mode = "FilterMode::IfAllowed"
        self.guard = None
        self.struct = None


def plan_args(mi, cmd, cls):
    reg, ov = mi.reg, mi.ov
    pnames = {p.name for p in cmd.params}
    plans = []
    count_users = defaultdict(list)
    for i, p in enumerate(cmd.params):
        T = reg.canon(p.type)
        ty = reg.types.get(T)
        if i == 0:
            plans.append(Arg(p, "first"))
            continue
        key = "%s.%s" % (cmd.name, p.name)
        a = None
        out = p.ptr >= 1 and not p.const
        if out and mi.is_wrapped_param(p):
            a = Arg(p, "out_h")
        elif out:
            a = Arg(p, "pass")
        elif ty is not None and ty.category == "handle" and p.ptr == 0 and T in mi.wrapped_set:
            a = Arg(p, "wh")
        elif ty is not None and ty.category == "handle" and p.ptr == 0 and T == "VkCommandBuffer":
            a = Arg(p, "cb")
        elif ty is not None and ty.category == "handle" and p.ptr == 1 and (T in mi.wrapped_set or T == "VkCommandBuffer"):
            if not (p.const and p.len and SIMPLE_COUNT.match(p.len[0])):
                die("%s: unsupported handle array parameter '%s'" % (cmd.name, p.decl))
            a = Arg(p, "wh_arr" if T in mi.wrapped_set else "cb_arr")
            a.count = p.len[0]
            if a.kind == "cb_arr" and not SIMPLE_IDENT.match(a.count):
                die("%s: command buffer array length '%s' is not a parameter" % (cmd.name, a.count))
        elif ty is not None and ty.category == "struct" and T in mi.full:
            if p.ptr == 0:
                die("%s: handle-bearing struct passed by value (%s)" % (cmd.name, p.name))
            if p.ptr > 1 or not p.const:
                die("%s: unsupported handle-bearing struct parameter '%s'" % (cmd.name, p.decl))
            a = Arg(p, "s_ptr")
            a.struct, a.fix = T, mi.fixname(T)
            if p.len and p.len[0] != "null-terminated":
                if not SIMPLE_IDENT.match(p.len[0]) or p.len[0] not in pnames:
                    die("%s: array length '%s' of %s is not a parameter" % (cmd.name, p.len[0], p.name))
                a.kind, a.count, a.count_param = "s_arr", p.len[0], p.len[0]
                if key in ov.nofilter:
                    mi.nofilter_used.add(key)
                if key in ov.nofilter or cls == "create":
                    a.mode = "FilterMode::Never"
        else:
            a = Arg(p, "pass")
        if a.kind in ("wh_arr", "cb_arr") and SIMPLE_IDENT.match(a.count):
            a.count_param = a.count
        if p.attrs.get("noautovalidity") and a.kind in ("wh", "wh_arr", "cb", "cb_arr"):
            a.guard = subst_guard(mi.need_guard(key, key), pnames, "")
        elif key in ov.guard:
            mi.guards_used.add(key)
            a.guard = subst_guard(ov.guard[key], pnames, "")
        if a.count_param:
            count_users[a.count_param].append(a)
        plans.append(a)
    for cp, users in count_users.items():
        if len(users) > 1:
            if any(u.kind == "cb_arr" for u in users):
                die("%s: count %s is shared with a command-buffer array" % (cmd.name, cp))
            for u in users:   # parallel arrays are positional: a missing element drops the command instead
                if u.kind == "s_arr":
                    u.mode = "FilterMode::Never"
        cparam = next(p for p in cmd.params if p.name == cp)
        for u in users:
            if u.kind in ("s_arr", "cb_arr") and cparam.type != "uint32_t":
                die("%s: count %s is not uint32_t" % (cmd.name, cp))
    return plans


def arg_stmts(mi, cmd, plans, first_expr):
    """-> (statements, call argument list) for one device pass (device index wd_d)."""
    stmts, args = [], []
    filtered_counts = {}
    for a in plans:
        p = a.p
        n = p.name
        if a.kind == "first":
            args.append(first_expr)
        elif a.kind == "out_h":
            args.append(None)   # filled by the caller (class specific)
        elif a.kind == "pass":
            args.append(filtered_counts.get(n) or n)
        elif a.kind == "wh":
            ty = p.type
            e = "unwrap_h(%s, wd_d, wd_uc)" % n
            stmts.append("%s wd_p_%s = %s;" % (ty, n, ("(%s) ? %s : %s" % (a.guard, e, n)) if a.guard else e))
            args.append("wd_p_" + n)
        elif a.kind == "cb":
            stmts.append("VkCommandBuffer wd_p_%s = unwrap_cb(%s, wd_d, wd_uc);" % (n, n))
            args.append("wd_p_" + n)
        elif a.kind == "wh_arr":
            ty = p.type
            e = "unwrap_harr(%s, static_cast<uint32_t>(%s), wd_d, wd_uc)" % (n, a.count)
            stmts.append("const %s* wd_p_%s = %s;" % (ty, n, ("(%s) ? %s : %s" % (a.guard, e, n)) if a.guard else e))
            args.append("wd_p_" + n)
        elif a.kind == "cb_arr":
            stmts.append("uint32_t wd_n_%s = %s;" % (a.count, a.count))
            e = "unwrap_cbarr(%s, &wd_n_%s, wd_d, wd_uc)" % (n, a.count)
            stmts.append("const VkCommandBuffer* wd_p_%s = %s;" % (n, ("(%s) ? %s : %s" % (a.guard, e, n)) if a.guard else e))
            filtered_counts[a.count] = "wd_n_" + a.count
            args.append("wd_p_" + n)
        elif a.kind == "s_ptr":
            stmts.append("const %s* wd_p_%s = fix_ptr(%s, wd_d, wd_uc, %s);" % (p.type, n, n, a.fix))
            args.append("wd_p_" + n)
        elif a.kind == "s_arr":
            stmts.append("uint32_t wd_n_%s = %s;" % (a.count, a.count))
            stmts.append("const %s* wd_p_%s = fix_arr(%s, &wd_n_%s, wd_d, wd_uc, %s, %s, nullptr);" % (
                p.type, n, n, a.count, a.fix, a.mode))
            filtered_counts[a.count] = "wd_n_" + a.count
            args.append("wd_p_" + n)
    # a count parameter replaced by its filtered local
    final = []
    for a, e in zip(plans, args):
        if e is None:
            final.append(None)
        elif a.p.name in filtered_counts and e == a.p.name:
            final.append(filtered_counts[a.p.name])
        else:
            final.append(e)
    return stmts, final


def ret_fail(cmd):
    if cmd.ret == "void":
        return "return;"
    if cmd.ret == "VkResult":
        return "return VK_ERROR_UNKNOWN;"
    return "return %s{};" % cmd.ret


def cmd_signature(cmd):
    decls = ", ".join(p.decl for p in cmd.params)
    return "VKAPI_ATTR %s VKAPI_CALL mirror_%s(%s)" % (cmd.ret, cmd.name, decls)


def err_return(cmd, expr):
    if cmd.ret == "VkResult":
        return "return %s;" % expr
    if cmd.ret == "void":
        return "return;"
    return "return %s{};" % cmd.ret


def emit_cmd_pass_check(cmd, ind="        "):
    return ""


def destroy_cmd_for(mi, handle_type):
    """Canonical vkDestroy* for a wrapped handle type: (device, handle, allocator)."""
    reg = mi.reg
    cands = []
    for n, c in reg.commands.items():
        if not n.startswith("vkDestroy") or len(c.params) != 3 or reg.canon(c.params[1].type) != handle_type:
            continue
        if reg.canon(c.params[0].type) != "VkDevice" or c.params[2].type != "VkAllocationCallbacks":
            continue
        cands.append(c)
    cands.sort(key=lambda c: (c.alias is not None, c.name))
    return cands[0] if cands else None


def emit_create(mi, cmd, cid):
    reg = mi.reg
    plans = plan_args(mi, cmd, "create")
    outs = [a for a in plans if a.kind == "out_h"]
    if len(outs) != 1:
        die("%s: expected exactly one wrapped-handle output" % cmd.name)
    out = outs[0]
    H = reg.canon(out.p.type)
    dcmd = destroy_cmd_for(mi, H)
    if dcmd is None:
        die("%s: no vkDestroy* for %s" % (cmd.name, H))
    alloc = next((p.name for p in cmd.params if p.type == "VkAllocationCallbacks"), None)
    allocx = alloc or "nullptr"
    batch = bool(out.p.len)
    if batch and cmd.name in mi.ov.inherit_flag:
        die("%s: inherit_flag on a batch create" % cmd.name)
    if batch:
        return emit_batch_create(mi, cmd, cid, plans, out, H, dcmd, allocx)
    stmts, args = arg_stmts(mi, cmd, plans, "wd_md->dev[wd_d]")
    args = ["&wd_h[wd_d]" if x is None else x for x in args]
    s = [cmd_signature(cmd) + " {\n"]
    s.append("    const MirrorDevice* wd_md = mirror_device(%s);\n" % cmd.params[0].name)
    s.append("    if (!wd_md) {\n        count_drop(%s, DropReason::NoState);\n        return VK_ERROR_UNKNOWN;\n    }\n" % cid)
    s.append("    ArenaScope wd_arena;\n    %s wd_h[2] = {};\n    VkResult wd_r[2] = {VK_SUCCESS, VK_SUCCESS};\n"
             "    uint8_t wd_mask = kMaskBoth;\n" % H)
    s.append("    for (uint32_t wd_d = 0; wd_d < 2; ++wd_d) {\n")
    s.append('        UnwrapCtx wd_uc("%s", %s);\n' % (cmd.name, cid))
    s.append("        wd_uc.md = wd_md;\n")
    for st in stmts:
        s.append("        %s\n" % st)
    s.append("        if (!wd_uc.ok()) {\n            count_drop(%s, wd_uc.err_reason);\n            wd_r[wd_d] = wd_uc.err;\n            break;\n        }\n" % cid)
    s.append("        if (wd_d == 0) wd_mask = wd_uc.in_mask;\n")
    s.append("        if (((static_cast<uint32_t>(wd_mask) >> wd_d) & 1u) == 0) {\n"
             "            count_missing(wd_uc, %s, wd_d);\n            continue;\n        }\n" % cid)
    s.append("        const BSanctioned wd_bs(wd_d == 1);  // B was in use when wd_mask was taken: in flight (runtime.h)\n")
    s.append("        const auto wd_fn = dtab(wd_md, wd_d)->%s;\n" % cmd.name[2:])
    s.append("        if (!wd_fn) {\n            count_drop(%s, DropReason::NoEntryPoint);\n"
             "            wd_r[wd_d] = VK_ERROR_EXTENSION_NOT_PRESENT;\n            continue;\n        }\n" % cid)
    s.append("        wd_r[wd_d] = wd_fn(%s);\n    }\n" % ", ".join(args))
    s.append("""    // Chaos exec (H8, docs/CHAOS_EXEC.md 3.8.1 item 5): under a mismatched pair a B failure degrades B and the object is made on A alone.
    if ((wd_mask & kMaskB) && wd_r[0] >= 0 && wd_h[0] && (wd_r[1] < 0 || !wd_h[1]) && wd_md->hetero &&
        hetero_b_failed(wd_md, %(cid)s, wd_r[1] < 0 ? wd_r[1] : VK_ERROR_UNKNOWN, true)) {
        if (wd_h[1]) {
            const BSanctioned wd_rb1;
            if (const auto wd_dfn = dtab(wd_md, 1)->%(dn)s) wd_dfn(wd_md->dev[1], wd_h[1], %(alloc)s);
        }
        wd_h[1] = VK_NULL_HANDLE;
        wd_r[1] = VK_SUCCESS;
        wd_mask = kMaskA;
    }
    uint8_t wd_ok = 0;
    for (uint32_t i = 0; i < 2; ++i)
        if (wd_h[i] && wd_r[i] >= 0) wd_ok = static_cast<uint8_t>(wd_ok | (1u << i));
    VkResult wd_res = worse(wd_r[0], wd_r[1]);
    if (wd_mask != 0 && wd_ok == wd_mask) {
        %(H)s wd_w = new_wrapped<%(H)s>(handle_bits(wd_h[0]), handle_bits(wd_h[1]), wd_mask);
        if (wd_w) {%(inherit)s
            *%(out)s = wd_w;%(post)s
            return wd_res;
        }
        count_drop(%(cid)s, DropReason::OutOfMemory);
        wd_res = VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    // Partial failure: destroy whichever side was created, return the worst result (a rollback: sanctioned on B).
    const BSanctioned wd_rb;
    for (uint32_t i = 0; i < 2; ++i) {
        if (((wd_ok >> i) & 1u) == 0) continue;
        if (const auto wd_dfn = dtab(wd_md, i)->%(dn)s) wd_dfn(wd_md->dev[i], wd_h[i], %(alloc)s);
    }
    *%(out)s = VK_NULL_HANDLE;
    return wd_res >= 0 ? VK_ERROR_UNKNOWN : wd_res;
}
""" % {"H": H, "out": out.p.name, "cid": cid, "dn": dcmd.name[2:], "alloc": allocx,
       "inherit": create_inherit(mi, cmd), "post": create_post(mi, cmd, "            ")})
    return "".join(s)


def create_inherit(mi, cmd):
    """inherit_flag: the new object takes kFlagUploadClass from its source (runtime.h inherit_upload_flag)."""
    if cmd.name not in mi.ov.inherit_flag:
        return ""
    src = check_param_expr(cmd, mi.ov.inherit_flag[cmd.name], "inherit_flag")
    return "\n            inherit_upload_flag(as_wrapped(wd_w), %s);" % src


def create_post(mi, cmd, ind):
    """post_create: the hand-written hook gets the command's parameters (out handles already wrapped)."""
    if cmd.name not in mi.ov.post_create:
        return ""
    return "\n%s%s(%s);" % (ind, mi.ov.post_create[cmd.name], ", ".join(p.name for p in cmd.params))


def emit_batch_create(mi, cmd, cid, plans, out, H, dcmd, allocx):
    """vkCreate{Graphics,Compute}Pipelines shape: per-element results, element valid only if both made it."""
    reg = mi.reg
    cnt = out.p.len[0]
    arrs = [a for a in plans if a.kind == "s_arr"]
    if len(arrs) != 1 or arrs[0].count != cnt:
        die("%s: batch create shape not understood" % cmd.name)
    arr = arrs[0]
    arr.mode = "FilterMode::Always"
    arr_args = arr
    stmts, args = arg_stmts(mi, cmd, plans, "wd_md->dev[wd_d]")
    # the array statement fills wd_n_<cnt> and, for batch creates, an index map
    new_stmts = []
    for st in stmts:
        if st.startswith("const %s* wd_p_%s = fix_arr" % (arr.p.type, arr.p.name)):
            st = st.replace("nullptr);", "wd_map[wd_d]);")
        new_stmts.append(st)
    args = ["wd_hk" if x is None else x for x in args]
    s = [cmd_signature(cmd) + " {\n"]
    s.append("    const MirrorDevice* wd_md = mirror_device(%s);\n" % cmd.params[0].name)
    s.append("    if (!wd_md) {\n        count_drop(%s, DropReason::NoState);\n        return VK_ERROR_UNKNOWN;\n    }\n" % cid)
    s.append("    ArenaScope wd_arena;\n    const uint32_t wd_total = %s;\n    VkResult wd_res = VK_SUCCESS;\n" % cnt)
    s.append("    uint32_t* wd_map[2] = {nullptr, nullptr};   // kept index -> original element\n"
             "    %s* wd_out[2] = {nullptr, nullptr};\n    uint32_t wd_kept[2] = {0, 0};\n" % H)
    s.append("    UnwrapCtx wd_mem(\"%s\", %s);\n"
             "    for (uint32_t i = 0; i < 2; ++i) {\n"
             "        wd_map[i] = wd_mem.alloc<uint32_t>(wd_total ? wd_total : 1);\n"
             "        wd_out[i] = wd_mem.alloc<%s>(wd_total ? wd_total : 1);\n"
             "        if (!wd_map[i] || !wd_out[i]) {\n            count_drop(%s, DropReason::OutOfMemory);\n"
             "            *%s = VK_NULL_HANDLE;\n            return VK_ERROR_OUT_OF_HOST_MEMORY;\n        }\n"
             "        std::memset(static_cast<void*>(wd_out[i]), 0, sizeof(%s) * (wd_total ? wd_total : 1));\n    }\n" % (
                 cmd.name, cid, H, cid, out.p.name, H))
    s.append("    bool wd_abort = false;\n    VkResult wd_rd[2] = {VK_SUCCESS, VK_SUCCESS};  // each device's own result (chaos exec)\n")
    s.append("    for (uint32_t wd_d = 0; wd_d < 2; ++wd_d) {\n")
    s.append('        UnwrapCtx wd_uc("%s", %s);\n' % (cmd.name, cid))
    s.append("        wd_uc.md = wd_md;\n")
    for st in new_stmts:
        s.append("        %s\n" % st)
    s.append("        if (!wd_uc.ok()) {\n            count_drop(%s, wd_uc.err_reason);\n            wd_res = worse(wd_res, wd_uc.err);\n            wd_abort = true;\n            break;\n        }\n" % cid)
    s.append("        wd_kept[wd_d] = wd_n_%s;\n" % cnt)
    # invariant 22: objects created after B went out of use exist on A only (as UnwrapCtx::in_mask does for single creates)
    s.append("        if (wd_d == 1 && wd_kept[1] != 0 && !b_live(wd_md)) {\n"
             "            count_drop(%s, DropReason::BOutOfUse);\n            wd_kept[1] = 0;\n            continue;\n        }\n" % cid)
    s.append("        if (wd_uc.missing || wd_kept[wd_d] == 0) {\n"
             "            if (wd_uc.missing) count_missing(wd_uc, %s, wd_d);\n"
             "            wd_kept[wd_d] = 0;\n            continue;\n        }\n" % cid)
    s.append("        const auto wd_fn = dtab(wd_md, wd_d)->%s;\n" % cmd.name[2:])
    s.append("        if (!wd_fn) {\n            count_drop(%s, DropReason::NoEntryPoint);\n"
             "            wd_res = worse(wd_res, VK_ERROR_EXTENSION_NOT_PRESENT);\n            wd_kept[wd_d] = 0;\n            continue;\n        }\n" % cid)
    s.append("        const BSanctioned wd_bs(wd_d == 1);  // the gate passed: in flight (runtime.h)\n")
    s.append("        %s* wd_hk = wd_out[wd_d];\n" % H)
    s.append("        wd_rd[wd_d] = wd_fn(%s);\n        wd_res = worse(wd_res, wd_rd[wd_d]);\n    }\n" % ", ".join(args))
    s.append("""    // Per element: valid only if every device that was asked produced it. Chaos exec (3.8.1 item 5): under a mismatched pair an
    // element A produced and B did not is kept on A alone whatever B's result (B's cold cache may answer VK_PIPELINE_COMPILE_REQUIRED).
    const bool wd_het = wd_md->hetero != nullptr;
    bool wd_b_lost = false;
    uint8_t* wd_want = wd_mem.alloc<uint8_t>(wd_total ? wd_total : 1);
    %(H)s* wd_el[2] = {nullptr, nullptr};
    wd_el[0] = wd_mem.alloc<%(H)s>(wd_total ? wd_total : 1);
    wd_el[1] = wd_mem.alloc<%(H)s>(wd_total ? wd_total : 1);
    const bool wd_alloc_ok = wd_want && wd_el[0] && wd_el[1];
    const BSanctioned wd_rb;  // what follows on B is a rollback of this call's creates
    if (wd_abort || !wd_alloc_ok) {  // a device failed outright: nothing is valid, destroy what was made
        for (uint32_t i = 0; i < 2; ++i)
            for (uint32_t k = 0; k < wd_kept[i]; ++k)
                if (wd_out[i][k]) if (const auto wd_dfn = dtab(wd_md, i)->%(dn)s) wd_dfn(wd_md->dev[i], wd_out[i][k], %(alloc)s);
        for (uint32_t e = 0; e < wd_total; ++e) %(out)s[e] = VK_NULL_HANDLE;
        if (!wd_alloc_ok) {
            count_drop(%(cid)s, DropReason::OutOfMemory);
            wd_res = worse(wd_res, VK_ERROR_OUT_OF_HOST_MEMORY);
        }
        return wd_res;
    }
    std::memset(wd_want, 0, wd_total ? wd_total : 1);
    std::memset(static_cast<void*>(wd_el[0]), 0, sizeof(%(H)s) * (wd_total ? wd_total : 1));
    std::memset(static_cast<void*>(wd_el[1]), 0, sizeof(%(H)s) * (wd_total ? wd_total : 1));
    for (uint32_t i = 0; i < 2; ++i)
        for (uint32_t k = 0; k < wd_kept[i]; ++k) {
            wd_want[wd_map[i][k]] = static_cast<uint8_t>(wd_want[wd_map[i][k]] | (1u << i));
            wd_el[i][wd_map[i][k]] = wd_out[i][k];
        }
    bool wd_bad = false;
    for (uint32_t e = 0; e < wd_total; ++e) {
        uint8_t ok = 0;
        for (uint32_t i = 0; i < 2; ++i)
            if (wd_el[i][e]) ok = static_cast<uint8_t>(ok | (1u << i));
        %(H)s w = VK_NULL_HANDLE;
        if (wd_het && wd_want[e] == kMaskBoth && ok == kMaskA) {
            w = new_wrapped<%(H)s>(handle_bits(wd_el[0][e]), 0, kMaskA);
            wd_b_lost = true;
        } else if (wd_want[e] != 0 && ok == wd_want[e]) {
            w = new_wrapped<%(H)s>(handle_bits(wd_el[0][e]), handle_bits(wd_el[1][e]), ok);
        }
        if (!w) {
            wd_bad = true;
            for (uint32_t i = 0; i < 2; ++i)
                if (wd_el[i][e]) if (const auto wd_dfn = dtab(wd_md, i)->%(dn)s) wd_dfn(wd_md->dev[i], wd_el[i][e], %(alloc)s);
        }
        %(out)s[e] = w;
    }
    if (wd_b_lost) {
        (void)hetero_b_failed(wd_md, %(cid)s, wd_rd[1] < 0 ? wd_rd[1] : VK_ERROR_UNKNOWN, true);
        wd_res = wd_rd[0];
    }
    if (wd_bad && wd_res >= 0) wd_res = VK_ERROR_UNKNOWN;%(post)s
    return wd_res;
}
""" % {"H": H, "out": out.p.name, "cid": cid, "dn": dcmd.name[2:], "alloc": allocx, "post": create_post(mi, cmd, "    ")})
    return "".join(s)


def emit_destroy(mi, cmd, cid):
    reg = mi.reg
    plans = plan_args(mi, cmd, "destroy")
    hp = next(a for a in plans if a.kind == "wh")
    H = reg.canon(hp.p.type)
    args = []
    for a in plans:
        if a.kind == "first":
            args.append("wd_md->dev[wd_i]")
        elif a.kind == "wh":
            args.append("handle_from<%s>(wd_w->real[wd_i])" % H)
        elif a.kind == "pass":
            args.append(a.p.name)
        else:
            die("%s: unexpected destroy parameter %s" % (cmd.name, a.p.name))
    if len(cmd.params) != 3 or reg.canon(cmd.params[2].type) != "VkAllocationCallbacks":
        die("%s: destroy is not (device, handle, pAllocator); B's half cannot be deferred" % cmd.name)
    s = [cmd_signature(cmd) + " {\n"]
    s.append("    if (!%s) return;\n    Wrapped* wd_w = as_wrapped(%s);\n" % (hp.p.name, hp.p.name))
    s.append("    if (wd_w->magic_type != wrap_magic<%s>()) {\n        log_bad_magic(\"%s\");\n"
             "        count_drop(%s, DropReason::BadMagic);\n        return;\n    }\n" % (H, cmd.name, cid))
    s.append("    const MirrorDevice* wd_md = mirror_device(%s);\n" % cmd.params[0].name)
    s.append("    if (!wd_md) count_drop(%s, DropReason::NoState);\n" % cid)
    if H == "VkBuffer":  # review F7: a dependency audit copy that picked the buffer ends before the real handles go
        s.append("    if (wflags(wd_w) & kFlagDep) wrapped_dep_destroy_pre(wd_w);\n")
    s.append("    for (int wd_i = 1; wd_md && wd_i >= 0; --wd_i) {  // B then A\n")
    s.append("        if (((static_cast<uint32_t>(wd_w->mask) >> wd_i) & 1u) == 0) continue;\n")
    s.append("        const auto wd_fn = wd_md->tab[wd_i]->%s;\n" % cmd.name[2:])
    s.append("        if (!wd_fn) {\n            count_drop(%s, DropReason::NoEntryPoint);\n            continue;\n        }\n" % cid)
    s.append("        // B out of use may still be running work that names it: queued until B is idle (invariant 22)\n")
    s.append("        if (wd_i == 1 && b_defer_destroy(wd_md, deferred_destroy(wd_fn, handle_from<%s>(wd_w->real[1]), %s))) continue;\n"
             % (H, cmd.params[2].name))
    s.append("        wd_fn(%s);\n    }\n    release_wrapped(wd_w);\n}\n" % ", ".join(args))
    return "".join(s)


def scope_literal(mi, cmd):
    role, kind = mi.ov.scope.get(cmd.name, (None, None))
    rp = cmd.attrs.get("renderpass")
    inside_only = rp == "inside" and cmd.attrs.get("tasks") != "state"
    r = {"open": "ScopeRole::Open", "close": "ScopeRole::Close", None: "ScopeRole::None"}[role]
    k = "ScopeKind::%s" % (kind or "Render")
    return "static constexpr CmdScope wd_scope{%s, %s, %s};" % (r, k, "true" if inside_only else "false")


# Argument plans whose statements take memory from the thread's arena (arg_stmts: unwrap_harr, unwrap_cbarr, fix_ptr, fix_arr).
ARENA_KINDS = ("wh_arr", "cb_arr", "s_ptr", "s_arr")


def emit_cmd_or_action(mi, cmd, cid, cls):
    reg, ov = mi.reg, mi.ov
    plans = plan_args(mi, cmd, cls)
    for a in plans:
        if a.kind == "out_h":
            die("%s: unexpected handle output" % cmd.name)
    first = reg.canon(cmd.params[0].type)
    fname = cmd.params[0].name
    is_cmd = cls == "cmd"
    if is_cmd:
        first_expr = "wd_d ? wd_st->cb[1] : %s" % fname
    elif first == "VkQueue":
        first_expr = "wd_q.q[wd_d]"
    else:
        first_expr = "wd_md->dev[wd_d]"
    stmts, args = arg_stmts(mi, cmd, plans, first_expr)
    ret = cmd.ret
    s = [cmd_signature(cmd) + " {\n"]
    if is_cmd:
        s.append("    CbState* wd_st = cb_state(%s);\n" % fname)
        s.append("    if (!wd_st) {\n        count_drop(%s, DropReason::NoState);\n        %s\n    }\n" % (cid, ret_fail(cmd)))
        s.append("    const dep::CmdClock wd_clk(wd_st->dep);  // dependency recon: 1 in 64 commands timed (mirror_rec_us)\n")
        s.append("    const MirrorDevice* wd_md = wd_st->dev;\n")
        s.append("    %s\n" % scope_literal(mi, cmd))
    elif first == "VkQueue":
        s.append("    QueueRef wd_q{};\n    if (!mirror_queue(%s, &wd_q)) {\n        count_drop(%s, DropReason::NoState);\n        %s\n    }\n" % (
            fname, cid, ret_fail(cmd)))
        s.append("    const MirrorDevice* wd_md = wd_q.md;\n")
    else:
        s.append("    const MirrorDevice* wd_md = mirror_device(%s);\n" % fname)
        s.append("    if (!wd_md) {\n        count_drop(%s, DropReason::NoState);\n        %s\n    }\n" % (cid, ret_fail(cmd)))
    # Ruling 30 (record-cost.md): a vkCmd* whose arguments are only scalars, passed-through pointers and handles rebuilds
    # nothing in the arena, so it opens no ArenaScope (a thread_local lookup, a guard and a mark / rewind per command).
    # A hook called from such a command that allocates from the arena must open its own scope (runtime.h).
    if not is_cmd or any(a.kind in ARENA_KINDS for a in plans):
        s.append("    ArenaScope wd_arena;\n")
    if ret == "VkResult":
        s.append("    VkResult wd_res = VK_SUCCESS;\n")
    elif ret != "void":
        die("%s: unsupported return type %s for class %s" % (cmd.name, ret, cls))
    # Stage 2b P3 (docs/stage2b/P3-xfer-variant.md 3.3): X = recorded into the xfer variant, R = a render-scope opener / closer.
    kls = mi.afr.get(cmd.name, set()) if is_cmd else set()
    xfer = "xfer" in kls or "xfer_always" in kls
    xalways = "xfer_always" in kls
    rscope = is_cmd and mi.ov.scope.get(cmd.name, (None, None))[1] == "Render"
    xdrop = "            if (wd_d == 1 && wd_xf) xfer_drop(wd_st, 1);\n" if xfer else ""
    if xfer:
        s.append("    bool wd_xf = xfer_on(wd_st, %s);\n" % ("true" if xalways else "false"))
    s.append("    for (uint32_t wd_d = 0; wd_d < 2; ++wd_d) {\n")
    if is_cmd and xfer:
        s.append("        if (wd_d == 1 && !b_gate(wd_st, %s, wd_scope)) {\n            if (wd_xf) xfer_drop(wd_st, 1);\n            break;\n        }\n" % cid)
    elif is_cmd:
        s.append("        if (wd_d == 1 && !b_gate(wd_st, %s, wd_scope)) break;\n" % cid)
    else:  # a host-side command: B out of use never comes back, its state no longer matters (invariant 22)
        s.append("        if (wd_d == 1 && !b_live(wd_md)) {\n            count_drop(%s, DropReason::BOutOfUse);\n            break;\n        }\n" % cid)
    s.append("        const BSanctioned wd_bs(wd_d == 1);  // the gate passed: in flight (runtime.h)\n")
    s.append('        UnwrapCtx wd_uc("%s", %s);\n        wd_uc.filter_ok = true;\n' % (cmd.name, cid))
    s.append("        wd_uc.md = wd_md;\n")
    if is_cmd:
        s.append("        wd_uc.cb_family = wd_st->family_a;\n")
    if "PushDescriptorSet" in cmd.name:
        s.append("        wd_uc.ignore_dst_set = true;\n")
        # the set layout of a pushed set (storage-descriptor writability, WP11b)
        pnames = {p.name for p in cmd.params}
        if {"layout", "set"} <= pnames:
            s.append("        wd_uc.push_layout = as_wrapped(layout);\n        wd_uc.push_set = set;\n        wd_uc.push_st = wd_st;\n")
        elif "pPushDescriptorSetInfo" in pnames:
            s.append("        wd_uc.push_layout = as_wrapped(pPushDescriptorSetInfo->layout);\n        wd_uc.push_set = pPushDescriptorSetInfo->set;\n        wd_uc.push_st = wd_st;\n")
    if cmd.name in ov.shared_host:
        expr = check_param_expr(cmd, ov.shared_host[cmd.name], "shared_host")
        s.append("        if (wd_d == 1 && b_drop_shared_host(%s) && !b_verify_redirect(%s, wd_uc)) {\n"
                 "            count_drop(%s, DropReason::SharedHostDst);\n            afr_note(wd_st, afr::kCbBIncomplete);\n"
                 "            break;\n        }\n" % (expr, expr, cid))
    for st in stmts:
        s.append("        %s\n" % st)
    # a vkCmd* dropped on B alone (error while building B's arguments, no entry point on B) leaves B's recording incomplete
    b_incomplete = "            if (wd_d == 1) afr_note(wd_st, afr::kCbBIncomplete);\n" if is_cmd else ""
    if ret == "VkResult":
        s.append("        if (!wd_uc.ok()) {\n            count_drop(%s, wd_uc.err_reason);\n%s%s            wd_res = worse(wd_res, wd_uc.err);\n            break;\n        }\n" % (cid, b_incomplete, xdrop))
    else:
        s.append("        if (!wd_uc.ok()) {\n            count_drop(%s, wd_uc.err_reason);\n%s%s            break;\n        }\n" % (cid, b_incomplete, xdrop))
    if is_cmd:
        s.append("        if (wd_uc.missing) {\n            if (wd_d == 1) b_dropped_missing(wd_st, %s, wd_scope, present_only(wd_uc));\n"
                 "            else count_drop(%s, DropReason::MissingOnA);\n%s            continue;\n        }\n" % (cid, cid, xdrop))
    else:
        s.append("        if (wd_uc.missing) {\n            count_missing(wd_uc, %s, wd_d);\n            continue;\n        }\n" % cid)
    # AFR (docs/AFR.md 5.1): what A records into the command buffer decides where a submit runs it. One call in A's pass, after
    # the unwrap validated the handles (a command A drops notes nothing).
    if is_cmd:
        kls = mi.afr.get(cmd.name, set())
        flags = " | ".join(AFR_CLASSES[k] for k in sorted(kls) if AFR_CLASSES[k])
        if flags:
            s.append("        if (wd_d == 0) afr_note(wd_st, %s);\n" % flags)
        # Stage 2b P4: kCbBoth with its reason (runtime.h); timestamps may be covered under WDB_AFR_TS=raw
        if "both" in kls:
            s.append("        if (wd_d == 0) afr_note_both(wd_st, afr::kWhyOther, %s);\n" % cid)
        if "both_event" in kls:
            s.append("        if (wd_d == 0) afr_note_both(wd_st, afr::kWhyEvent, %s);\n" % cid)
        if "both_timestamp" in kls:
            s.append("        if (wd_d == 0) afr_note_timestamp(wd_st, %s, %s, %s);\n" % (
                check_param_expr(cmd, "queryPool", "afr both_timestamp"), check_param_expr(cmd, "query", "afr both_timestamp"), cid))
        if cmd.name in ov.afr_query:
            op, pool, first, count, qflags = ov.afr_query[cmd.name]
            for e in (pool, first, count):
                if not re.match(r"^\d+$", e):
                    check_param_expr(cmd, e, "afr_query")
            if qflags != "0":
                check_param_expr(cmd, qflags, "afr_query")
            s.append("        if (wd_d == 0) afr_note_query(wd_st, %s, %s, %s, afr::QueryOp::%s, %s, %s);\n" % (pool, first, count, AFR_QUERY_OPS[op], qflags, cid))
        if "secondaries" in kls:
            s.append("        if (wd_d == 0) afr_note_secondaries(wd_st, pCommandBuffers, commandBufferCount);\n")
        # Ruling 60: buffer writes the owner route would not replicate (runtime.h afr_bufw_*)
        if "bufw_bind" in kls:
            s.append("        if (wd_d == 0) afr_bufw_bind(wd_st, %s, %s);\n" % (check_param_expr(cmd, "pipelineBindPoint", "afr bufw_bind"),
                                                                              check_param_expr(cmd, "pipeline", "afr bufw_bind")))
        if "bufw_draw" in kls:
            s.append("        if (wd_d == 0) afr_bufw_work(wd_st, 0, %s);\n" % cid)
        if "bufw_dispatch" in kls:
            s.append("        if (wd_d == 0) afr_bufw_work(wd_st, 1, %s);\n" % cid)
        if "bufw_dst" in kls:
            if cmd.name not in ov.shared_host:
                die("afr bufw_dst %s: the command has no shared_host destination" % cmd.name)
            s.append("        if (wd_d == 0) afr_bufw_dst(wd_st, %s, %s);\n" % (ov.shared_host[cmd.name], cid))
        if "bufw_xfb" in kls:
            s.append("        if (wd_d == 0) afr_bufw_dst(wd_st, VK_NULL_HANDLE, %s);\n" % cid)
        if cmd.name in ov.shared_host:  # a buffer the CPU reads back: Stage 2a kCbBoth, or its bytes recorded (Stage 2b P4)
            s.append("        if (wd_d == 0 && afr_rb_wanted(wd_st, %s, %s)) %s, %s);\n" % (ov.shared_host[cmd.name], cid, AFR_RB_ARGS[cmd.name], cid))
        for expr, count in ov.afr_read.get(cmd.name, []):  # GPU reads of readback memory (Stage 2b P4, critique 8)
            expr = check_param_expr(cmd, expr, "afr_read")
            if count is None:
                s.append("        if (wd_d == 0) afr_note_read(wd_st, %s);\n" % expr)
            else:
                s.append("        if (wd_d == 0) afr_note_reads(wd_st, %s, %s);\n" % (expr, check_param_expr(cmd, count, "afr_read")))
        if cmd.name in CSRC_ARGS:  # a source in CPU-written cached memory: its bytes go to B at submit (Stage 2b P10)
            src, call = CSRC_ARGS[cmd.name]
            s.append("        if (wd_d == 0 && csrc_wanted(%s)) %s;\n" % (check_param_expr(cmd, src, "CSRC_ARGS"), call))
        if "PushDescriptorSet" in cmd.name:  # a pushed storage descriptor names readback memory (Stage 2b P4 3.5)
            s.append("        if (wd_d == 0 && wd_uc.hostread_storage) afr_note_both(wd_st, afr::kWhyRbStorage, %s);\n" % cid)
        if xfer and not xalways and "secondaries" not in kls:  # vkCmdExecuteCommands: kCbXfer comes with the secondaries' flags
            s.append("        if (wd_d == 0) afr_note_xfer(wd_st);\n")
        if xfer and cmd.name in ov.shared_host:  # a readback destination is never in a variant (P3 5.5)
            s.append("        if (wd_d == 0 && wd_xf && host_read_dst(%s)) wd_xf = false;\n" % ov.shared_host[cmd.name])
        # Stage 2b P5: the dependency recon's access log, A's pass only, with the application's (wrapped) parameters.
        dk = mi.dep.get(cmd.name, "none")
        if dk in ("draw", "dispatch"):
            s.append("        if (wd_d == 0 && wd_st->dep) dep::rec_%s(wd_st);\n" % dk)
        elif dk != "none":
            s.append("        if (wd_d == 0 && wd_st->dep) dep::rec_%s(%s);\n" % (cmd.name[2:], ", ".join(["wd_st"] + [p.name for p in cmd.params[1:]])))
        # Stage 2b P6 (afr_depsync.cpp, WDB_AFR_PROFILE): the layouts a recording leaves images in, A's pass only.
        if cmd.name in DSYNC_HOOKS:
            s.append("        if (wd_d == 0 && wd_st->dsync) %s;\n" % DSYNC_HOOKS[cmd.name])
    # GPU-write detector (WP11b): A executes a command that writes a buffer / image / attachment; the handles were validated by
    # the unwrap above, so the check is one flag test per handle (runtime.h gpu_write_check).
    for kind, expr, count in ov.gpu_write.get(cmd.name, []):
        expr = check_param_expr(cmd, expr, "gpu_write")
        if kind == "Sets":  # descriptor sets bound: re-evaluated when they hold upload-class storage descriptors
            count = check_param_expr(cmd, count, "bound_sets")
            s.append("        if (wd_d == 0) bound_sets_check(%s, %s, %s);\n" % (expr, count, cid))
            # review F3: the sets bound per bind point and set index (runtime.h shw_bind_sets)
            if cmd.name == "vkCmdBindDescriptorSets":
                s.append("        if (wd_d == 0) shw_bind_sets(wd_st, pipelineBindPoint, firstSet, %s, %s);\n" % (expr, count))
            else:
                s.append("        if (wd_d == 0) shw_bind_sets2(wd_st, pBindDescriptorSetsInfo);\n")
            s.append("        if (wd_d == 0) afr_note_sets(wd_st, %s, %s, %s);\n" % (expr, count, cid))  # Stage 2b P4 (critique 7)
        elif count is None:
            s.append("        if (wd_d == 0) gpu_write_check(wd_st, %s, %s, GpuWriteKind::%s);\n" % (expr, cid, kind))
        else:
            count = check_param_expr(cmd, count, "gpu_write")
            s.append("        if (wd_d == 0) gpu_write_check_arr(wd_st, %s, %s, %s, GpuWriteKind::%s);\n" % (expr, count, cid, kind))
    s.append("        const auto wd_fn = dtab(wd_md, wd_d)->%s;\n" % cmd.name[2:])
    s.append("        if (!wd_fn) {\n            count_drop(%s, DropReason::NoEntryPoint);\n%s%s            continue;\n        }\n" % (cid, b_incomplete, xdrop))
    call = "wd_fn(%s)" % ", ".join(args)
    if ret == "VkResult" and cls == "action":
        # chaos exec (3.8.1 item 5): under a mismatched pair a B failure degrades B and A's result is returned
        s.append("        const VkResult wd_rr = %s;\n" % call)
        s.append("        if (!(wd_d == 1 && wd_rr < 0 && wd_res >= 0 && wd_md->hetero && hetero_b_failed(wd_md, %s, wd_rr, false))) wd_res = worse(wd_res, wd_rr);\n" % cid)
    else:
        s.append("        %s;\n" % (("wd_res = worse(wd_res, %s)" % call) if ret == "VkResult" else call))
    # The same command into device wd_d's xfer variant, with the arguments already unwrapped for that device (P3 3.3).
    if xfer and "secondaries" in kls:
        s.append("        if (wd_xf) xfer_exec_secondaries(wd_st, wd_d, pCommandBuffers, commandBufferCount);\n")
    elif xfer:
        if ret != "void":
            die("%s: afr xfer on a command that returns %s" % (cmd.name, ret))
        s.append("        if (wd_xf) {\n            if (VkCommandBuffer wd_x = xfer_cb(wd_st, wd_d)) wd_fn(%s);\n        }\n" % ", ".join(["wd_x"] + args[1:]))
    if rscope:  # A's render-scope depth, every mode (afr_note_xfer reads it)
        s.append("        if (wd_d == 0) xfer_scope(wd_st, wd_scope);\n")
    s.append("    }\n")
    if ret == "VkResult":
        s.append("    return wd_res;\n")
    s.append("}\n")
    return "".join(s)


def check_param_expr(cmd, expr, what):
    """An override expression must be a parameter or param->member."""
    root = re.match(r"[A-Za-z_]\w*", expr)
    if not SIMPLE_COUNT.match(expr) or not root or root.group(0) not in {p.name for p in cmd.params}:
        die("%s: %s expression '%s' must be a parameter or param->member" % (cmd.name, what, expr))
    return expr


def emit_query(mi, cmd, cid):
    reg = mi.reg
    plans = plan_args(mi, cmd, "query")
    for a in plans:
        if a.kind == "out_h":
            die("%s: unexpected handle output" % cmd.name)
    first = reg.canon(cmd.params[0].type)
    fname = cmd.params[0].name
    first_expr = "wd_q.q[0]" if first == "VkQueue" else "wd_md->dev[0]"
    stmts, args = arg_stmts(mi, cmd, plans, first_expr)
    stmts = [x for x in stmts]
    s = [cmd_signature(cmd) + " {\n"]
    if first == "VkQueue":
        s.append("    QueueRef wd_q{};\n    if (!mirror_queue(%s, &wd_q)) {\n        count_drop(%s, DropReason::NoState);\n        %s\n    }\n" % (
            fname, cid, ret_fail(cmd)))
        s.append("    const MirrorDevice* wd_md = wd_q.md;\n")
    else:
        s.append("    const MirrorDevice* wd_md = mirror_device(%s);\n" % fname)
        s.append("    if (!wd_md) {\n        count_drop(%s, DropReason::NoState);\n        %s\n    }\n" % (cid, ret_fail(cmd)))
    s.append("    ArenaScope wd_arena;\n    [[maybe_unused]] constexpr uint32_t wd_d = 0;  // A only\n")
    s.append('    UnwrapCtx wd_uc("%s", %s);\n    wd_uc.filter_ok = true;\n' % (cmd.name, cid))
    for st in stmts:
        s.append("    %s\n" % st)
    s.append("    if (!wd_uc.ok()) {\n        count_drop(%s, wd_uc.err_reason);\n        %s\n    }\n" % (
        cid, err_return(cmd, "wd_uc.err")))
    s.append("    if (wd_uc.missing) {\n        count_drop(%s, DropReason::MissingOnA);\n        %s\n    }\n" % (cid, ret_fail(cmd)))
    s.append("    const auto wd_fn = wd_md->tab[0]->%s;\n" % cmd.name[2:])
    s.append("    if (!wd_fn) {\n        count_drop(%s, DropReason::NoEntryPoint);\n        %s\n    }\n" % (
        cid, "return VK_ERROR_EXTENSION_NOT_PRESENT;" if cmd.ret == "VkResult" else ret_fail(cmd)))
    call = "wd_fn(%s);" % ", ".join(args)
    s.append("    %s\n}\n" % ("%s" % call if cmd.ret == "void" else "return " + call))
    return "".join(s)


def emit_cmds(mi):
    reg = mi.reg
    h = [banner(reg), """#pragma once

// Mirror-mode entry points: mirror_<vkName> for every allowed, non-hand-written device-level command,
// hw_<vkName> externs for the hand-written ones (a missing definition is a link error).
// WDB_MIRROR_HW_COMMANDS(X) lists every hand-written command as X(ret, vkName, (params)); the unit-test
// stubs (tests/unit/mirror_stubs.cpp) use it to define hw_ symbols.

#include <vulkan/vulkan.h>

#include "layer/mirror/runtime.h"

namespace wdb::mirror {

"""]
    c = [banner(reg), '#include "mirror_cmds.h"\n\n#include <cstring>\n\n#include "dep_hooks.h"\n#include "mirror_unwrap.h"\n\nnamespace wdb::mirror {\n\n']
    counts = defaultdict(int)
    for n in mi.gen:
        cmd = reg.commands[n]
        cid = "kCmd_" + n
        cls = mi.cls[n]
        counts[cls] += 1
        prot = reg.protect_of("command", n)
        h.append(guarded(prot, cmd_signature(cmd) + ";\n"))
        if cls == "create":
            body = emit_create(mi, cmd, cid)
        elif cls == "destroy":
            body = emit_destroy(mi, cmd, cid)
        elif cls == "query":
            body = emit_query(mi, cmd, cid)
        else:
            body = emit_cmd_or_action(mi, cmd, cid, cls)
        c.append(guarded(prot, body + "\n"))
    h.append("\n// ---- hand-written (layer) ----\n")
    macro = ["#define WDB_MIRROR_HW_COMMANDS(X) \\\n"]
    for n in mi.hw:
        cmd = reg.commands[n]
        prot = reg.protect_of("command", n)
        decls = ", ".join(p.decl for p in cmd.params)
        h.append(guarded(prot, "VKAPI_ATTR %s VKAPI_CALL hw_%s(%s);\n" % (cmd.ret, n, decls)))
        macro.append(guarded(prot, "    X(%s, %s, (%s)) \\\n" % (cmd.ret, n, decls)))
    macro.append("    /* end */\n")
    h.append("\n" + "".join(macro))
    # post_create hooks: hand-written, declared here with the command's parameters; WDB_MIRROR_POST_CREATE_HOOKS(X) lists them
    # as X(hook, (params)) for the unit-test stubs.
    h.append("\n// ---- post_create hooks (hand-written; mirror_overrides.txt) ----\n")
    pmacro = ["#define WDB_MIRROR_POST_CREATE_HOOKS(X) \\\n"]
    for n in sorted(mi.ov.post_create, key=lambda n: mi.ov.post_create[n]):
        cmd = reg.commands[n]
        prot = reg.protect_of("command", n)
        decls = ", ".join(p.decl for p in cmd.params)
        h.append(guarded(prot, "void %s(%s);\n" % (mi.ov.post_create[n], decls)))
        pmacro.append(guarded(prot, "    X(%s, (%s)) \\\n" % (mi.ov.post_create[n], decls)))
    pmacro.append("    /* end */\n")
    h.append("\n" + "".join(pmacro))
    h.append("\n}  // namespace wdb::mirror\n")
    c.append("}  // namespace wdb::mirror\n")
    return {"mirror_cmds.h": "".join(h), "mirror_cmds.cpp": "".join(c)}, dict(counts)


def emit_dep_hooks(mi):
    """Stage 2b P5: generated/dep_hooks.h, the recon's record hooks (src/layer/mirror/dep_record.cpp). WDB_DEP_HOOKS(X) lists
    them as X(name, (params)) for the unit-test stubs."""
    reg = mi.reg
    h = [banner(reg), """#pragma once

// Dependency recon (Stage 2b P5, WDB_AFR_REPORT): the record hooks the generated mirror_vkCmd* call in A's pass when the
// command buffer has an access log (CbState::dep). Implemented in src/layer/mirror/dep_record.cpp; codegen/mirror_overrides.txt
// `dep` directives choose them. rec_draw / rec_dispatch serve every `draw` / `dispatch` command.

#include <vulkan/vulkan.h>

#include "layer/mirror/runtime.h"

namespace wdb::mirror::dep {

void rec_draw(CbState* st);
void rec_dispatch(CbState* st);
"""]
    macro = ["#define WDB_DEP_HOOKS(X) \\\n", "    X(rec_draw, (CbState* st)) \\\n", "    X(rec_dispatch, (CbState* st)) \\\n"]
    for n in mi.gen:
        if mi.dep.get(n, "none") not in ("xfer", "hook"):
            continue
        cmd = reg.commands[n]
        prot = reg.protect_of("command", n)
        decls = ", ".join(["CbState* st"] + [p.decl for p in cmd.params[1:]])
        h.append(guarded(prot, "void rec_%s(%s);\n" % (n[2:], decls)))
        macro.append(guarded(prot, "    X(rec_%s, (%s)) \\\n" % (n[2:], decls)))
    macro.append("    /* end */\n")
    h.append("\n" + "".join(macro))
    h.append("\n}  // namespace wdb::mirror::dep\n")
    return {"dep_hooks.h": "".join(h)}


def emit_handles(mi):
    reg = mi.reg
    h = [banner(reg), """#pragma once

// Mirror-mode type tags and command ids (see src/layer/mirror/runtime.h).

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>

namespace wdb::mirror {

// Wrapped::magic_type = kWrapMagic | WrapType (the registry's VkObjectType values do not fit in the low
// half: extension object types are ~1e9, so WrapType is a dense tag and kWrapObjectType maps it back).
inline constexpr uint32_t kWrapMagic = 0x57440000u;

// Every device-level non-dispatchable handle type the app can see through the layer; the application's
// handle is a Wrapped whose magic_type is kWrapMagic | WrapType.
enum class WrapType : uint16_t {
"""]
    for i, n in enumerate(mi.wrapped):
        h.append("    %s = %d,\n" % (n, i + 1))
    h.append("};\n\ninline constexpr size_t kWrapTypeCount = %d;\n\n" % len(mi.wrapped))
    h.append("template <class H>\nstruct WrapTraits;  // WrapTraits<H>::kType, one specialisation per wrapped handle type\n\n")
    for n in mi.wrapped:
        h.append("template <>\nstruct WrapTraits<%s> {\n    static constexpr WrapType kType = WrapType::%s;\n"
                 "    static constexpr uint32_t kMagic = kWrapMagic | static_cast<uint32_t>(WrapType::%s);\n};\n" % (n, n, n))
    h.append("\n// WrapType -> VkObjectType (index 0 is unused).\ninline constexpr VkObjectType kWrapObjectType[kWrapTypeCount + 1] = {\n    VK_OBJECT_TYPE_UNKNOWN,\n")
    for n in mi.wrapped:
        ot = reg.types[n].objtype
        h.append("    %s,  // %s\n" % (ot, n))
    h.append("};\n\n")
    ids = sorted(mi.cmd_ids, key=lambda n: mi.cmd_ids[n])
    h.append("// One id per mirrored command (generated or hand-written), sorted by name; indexes the drop counters.\n"
             "enum MirrorCmdId : uint16_t {\n")
    for n in ids:
        h.append("    kCmd_%s = %d,\n" % (n, mi.cmd_ids[n]))
    h.append("};\ninline constexpr size_t kMirrorCmdCount = %d;\n\n" % len(ids))
    h.append("extern const char* const kMirrorCmdNames[kMirrorCmdCount];\n\n}  // namespace wdb::mirror\n")
    return {"mirror_handles.h": "".join(h)}


def emit_table(mi):
    reg = mi.reg
    c = [banner(reg), """#include <cstring>

#include "common/sigdefer.h"
#include "mirror_cmds.h"

namespace wdb::mirror {

const char* const kMirrorCmdNames[kMirrorCmdCount] = {
"""]
    ids = sorted(mi.cmd_ids, key=lambda n: mi.cmd_ids[n])
    for n in ids:
        c.append('    "%s",\n' % n)
    c.append("""};

namespace {
struct Entry {
    const char* name;
    PFN_vkVoidFunction fn;
    uint32_t core_version;  // VK_MAKE_API_VERSION of the core version providing it, 0 if extension only
    const char* exts;       // comma-separated allowed extensions providing it ("" if core only)
    uint16_t id;
};
const Entry kEntries[] = {
""")
    for n in ids:
        ver, exts = mi.gate(n)
        fn = ("hw_" if n in set(mi.hw) else "mirror_") + n
        cv = "VK_MAKE_API_VERSION(0, %d, %d, 0)" % ver if ver else "0"
        ent = '    {"%s", WDB_ENTRY(%s), %s, "%s", kCmd_%s},\n' % (n, fn, cv, ",".join(exts), n)  # ruling 47: the entry trampoline
        c.append(guarded(reg.protect_of("command", n), ent))
    c.append("""};
}  // namespace

// Name -> mirror entry point (nullptr: not mirrored / hidden). core_version / exts say when the
// command may be offered: the layer checks the app's API version or the enabled extensions.
PFN_vkVoidFunction find_mirror_cmd(const char* name, uint32_t* core_version, const char** exts) {
    size_t lo = 0, hi = sizeof(kEntries) / sizeof(kEntries[0]);
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int cmp = std::strcmp(name, kEntries[mid].name);
        if (cmp == 0) {
            if (core_version) *core_version = kEntries[mid].core_version;
            if (exts) *exts = kEntries[mid].exts;
            return kEntries[mid].fn;
        }
        if (cmp < 0) hi = mid;
        else lo = mid + 1;
    }
    return nullptr;
}

}  // namespace wdb::mirror
""")
    return {"mirror_table.cpp": "".join(c)}


def emit_policy(mi):
    """mirror_policy.{h,cpp}: what the layer needs at run time to route and filter without the text inputs."""
    reg = mi.reg
    h = [banner(reg), """#pragma once

// Mirror-mode routing and visibility policy (generated from mirror_allow.txt, mirror_overrides.txt and the registry).
//   * kMirrorExts: every device extension of the registry and whether the application may see it. Names
//     unknown to the registry are Hidden.
//   * is_instance_level_cmd(): commands that are not device-level (first parameter is not VkDevice-derived).
//     Device-level commands are routed through find_mirror_cmd() only; an unmirrored device-level command
//     is hidden, never forwarded to the next layer (invariant 2).

#include <cstddef>
#include <cstdint>

namespace wdb::mirror {

enum class ExtVisibility : uint8_t { Hidden, App, Internal };

struct MirrorExt {
    const char* name;
    ExtVisibility vis;
};

extern const MirrorExt kMirrorExts[];
extern const size_t kMirrorExtCount;

ExtVisibility mirror_ext_visibility(const char* name);  // Hidden for a name the registry does not know
bool is_instance_level_cmd(const char* name);

}  // namespace wdb::mirror
"""]
    c = [banner(reg), """#include "mirror_policy.h"

#include <cstring>

namespace wdb::mirror {

const MirrorExt kMirrorExts[] = {
"""]
    exts = sorted((i for i in reg.interfaces if i.kind == "device" and i.available), key=lambda i: i.name)
    for i in exts:
        pol = mi.allow.get(i.name)
        if mi.vetoed(i):
            vis = "Hidden"
        elif pol == "LAYER_INTERNAL":
            vis = "Internal"
        elif mi.ext_allowed(i):
            vis = "App"
        else:
            vis = "Hidden"
        c.append('    {"%s", ExtVisibility::%s},\n' % (i.name, vis))
    c.append("""};
const size_t kMirrorExtCount = sizeof(kMirrorExts) / sizeof(kMirrorExts[0]);

ExtVisibility mirror_ext_visibility(const char* name) {
    size_t lo = 0, hi = kMirrorExtCount;
    while (name && lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int cmp = std::strcmp(name, kMirrorExts[mid].name);
        if (cmp == 0) return kMirrorExts[mid].vis;
        if (cmp < 0) hi = mid;
        else lo = mid + 1;
    }
    return ExtVisibility::Hidden;
}

namespace {
// Not guarded by platform macros: these are only names (the surface entry points of every platform).
const char* const kInstanceCmds[] = {
""")
    inst = sorted(n for n, cmd in reg.commands.items() if reg.available("command", n) and reg.command_level(cmd) == "instance")
    for n in inst:
        c.append('    "%s",\n' % n)
    c.append("""};
}  // namespace

bool is_instance_level_cmd(const char* name) {
    size_t lo = 0, hi = sizeof(kInstanceCmds) / sizeof(kInstanceCmds[0]);
    while (name && lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int cmp = std::strcmp(name, kInstanceCmds[mid]);
        if (cmp == 0) return true;
        if (cmp < 0) hi = mid;
        else lo = mid + 1;
    }
    return false;
}

}  // namespace wdb::mirror
""")
    return {"mirror_policy.h": "".join(h), "mirror_policy.cpp": "".join(c)}


B_FAMILY_RE = re.compile(r"(?i)^(src|dst)?queuefamilyindex$|^pqueuefamilyindices$")
B_MEMTYPE_RE = re.compile(r"(?i)^memorytypeindex$")


def check_b_family(mi):
    """Chaos exec (docs/CHAOS_EXEC.md 2.1 pass 3): every queue-family / memory-type member of an allowed struct and every such
    parameter of a mirrored command is named by b_family, b_family_barrier, b_family_hw or b_memtype_hw, so a registry bump cannot
    hand B an unmapped index."""
    ov, missing = mi.ov, []
    named = set(mi.b_family_used) | ov.b_family_hw | ov.b_memtype_hw
    for st, t in sorted(mi.structs.items()):
        for m in t.members:
            key = "%s.%s" % (st, m.name)
            if (B_FAMILY_RE.match(m.name) or B_MEMTYPE_RE.match(m.name)) and key not in named:
                missing.append(key)
    for name in sorted(set(mi.gen) | set(mi.hw)):
        cmd = mi.reg.commands.get(name)
        if cmd is None:
            continue
        for p in cmd.params:
            key = "%s.%s" % (name, p.name)
            if (B_FAMILY_RE.match(p.name) or B_MEMTYPE_RE.match(p.name)) and key not in named:
                missing.append(key)
    if missing:
        die("chaos exec: queue family / memory type values that reach B unmapped (name them in mirror_overrides.txt with b_family, "
            "b_family_barrier, b_family_hw or b_memtype_hw): " + ", ".join(missing))


def emit_mirror(reg, ext_policy, allow_path, overrides_path, requires_fn=None):
    """-> (files, report). ext_policy(name) -> ext_policy.txt policy string. requires_fn(reg, struct): gen.py feature_requires
    (the chaos-exec property tables, codegen/hetero.py)."""
    mi = Mirror(reg, ext_policy, load_allow(allow_path), Overrides(overrides_path))
    check_guards(mi)
    files = {}
    files.update(emit_handles(mi))
    f, n_bearing, n_filt = emit_unwrap(mi)
    files.update(f)
    check_b_family(mi)
    f, classes = emit_cmds(mi)
    files.update(f)
    files.update(emit_table(mi))
    files.update(emit_policy(mi))
    files.update(emit_dep_hooks(mi))
    hetero_report = None
    if requires_fn is not None:
        import hetero
        f, hetero_report = hetero.emit_hetero(reg, mi, requires_fn)
        files.update(f)
    check_overrides(mi)
    # the table declaration lives with the other command declarations
    files["mirror_cmds.h"] = files["mirror_cmds.h"].replace(
        "\n}  // namespace wdb::mirror\n",
        "\n// Name -> entry point (generated or hand-written); see mirror_table.cpp.\n"
        "PFN_vkVoidFunction find_mirror_cmd(const char* name, uint32_t* core_version, const char** exts);\n"
        "\n}  // namespace wdb::mirror\n")
    guarded_members = len(mi.guards_used)
    report = {
        "generated": len(mi.gen), "classes": classes, "hand_written": len(mi.hw),
        "bearing": n_bearing, "pnext_walk": len(mi.P), "guards": guarded_members,
        "required_guards": len(required_guards(mi)), "wrapped": len(mi.wrapped),
        "hw_guards": sum(1 for k in required_guards(mi) if mi.ov.guard.get(k) == "hw"),
        "filterable": n_filt,
        "hetero": hetero_report,
    }
    return files, report
