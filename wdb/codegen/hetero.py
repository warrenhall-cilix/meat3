"""Chaos exec (docs/CHAOS_EXEC.md section 4): the property and limit merge tables -> src/generated/hetero_props.{h,cpp}.

For every property struct that extends VkPhysicalDeviceProperties2 and is allowed in mirror mode, and for VkPhysicalDeviceProperties,
VkPhysicalDeviceLimits and VkPhysicalDeviceSparseProperties, a table {sType, size, members {name, offset, kind, count, rule}}. The
rules come from codegen/hetero_merge.txt (`<Struct>.<member-glob> <rule>`; `*.<glob>` matches every struct; a pattern matching nothing
fails generation) and the defaults of section 4.1. A member of a struct provided by a core version without a rule fails generation; a
struct provided by extensions only with such a member (or a member ruled `hide`) puts its extensions into kHeteroHiddenExts. The merge
itself is hand-written and unit-tested (hetero_logic.cpp merge_struct); this file emits data only.
"""
import fnmatch
import os
import re

HERE = os.path.dirname(os.path.abspath(__file__))
RULES_PATH = os.path.join(HERE, "hetero_merge.txt")
RULES = ("a", "min", "max", "and", "range", "pick", "eq", "hide")
NESTED = {"VkPhysicalDeviceLimits", "VkPhysicalDeviceSparseProperties"}
SCALAR_KIND = {"uint32_t": "U32", "int32_t": "I32", "uint64_t": "U64", "int64_t": "I64", "float": "F32", "size_t": "U64",
               "VkDeviceSize": "U64", "VkBool32": "Bool", "uint8_t": "Bytes", "char": "Bytes"}
CAPABILITY = re.compile(r"^(shader|max|supports)|Support")


def die(msg):
    raise SystemExit("hetero: " + msg)


def load_rules(path):
    rules = []
    with open(path, encoding="utf-8") as f:
        for no, raw in enumerate(f, 1):
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            toks = line.split()
            if len(toks) != 2:
                die("%s:%d: '<Struct>.<member-glob> <rule>'" % (path, no))
            pat, rule = toks
            base = rule.split(":", 1)[0]
            if base not in RULES:
                die("%s:%d: unknown rule %s" % (path, no, rule))
            sp, _, mp = pat.partition(".")
            for s in expand(sp):
                for m in expand(mp):
                    rules.append([s, m, rule, "%s:%d" % (path, no), False])
    return rules


def expand(s):
    m = re.search(r"\{([^{}]*)\}", s)
    if not m:
        return [s]
    out = []
    for part in m.group(1).split(","):
        out += expand(s[:m.start()] + part + s[m.end():])
    return out


class Gen:
    def __init__(self, reg, mi, requires_fn):
        self.reg, self.mi, self.requires_fn = reg, mi, requires_fn
        self.rules = load_rules(RULES_PATH)
        self.hidden = set()
        self.errors = []

    def explicit(self, st, m):
        for r in self.rules:
            if fnmatch.fnmatchcase(st, r[0]) and fnmatch.fnmatchcase(m, r[1]):
                r[4] = True
                return r[2]
        return None

    def default(self, m, kind, count):
        n = m.name
        if kind == "Bool":
            return "and" if CAPABILITY.search(n) else None
        if kind in ("Flags32", "Flags64"):
            return "and"
        if kind == "U32" and n.endswith("Mask"):
            return "and"
        if n.startswith("max"):
            return "min"
        if n.startswith("min"):
            return "max"
        if "Alignment" in n or "Granularity" in n or "AtomSize" in n:
            return "max"
        if kind in ("U32", "I32", "U64") and n.endswith("Bits"):
            return "min"
        if kind == "F32" and count == 2 and n.endswith("Range"):
            return "range"
        return None

    def kind_of(self, st, m):
        reg = self.reg
        T = reg.canon(m.type)
        ty = reg.types.get(T)
        if m.ptr:
            return "Ptr", None
        if T in SCALAR_KIND:
            return SCALAR_KIND[T], None
        if ty is not None and ty.category == "enum":
            return "Enum", None
        if ty is not None and ty.category == "bitmask":
            return ("Flags64" if reg.scalar(T) == "uint64_t" else "Flags32"), None
        if ty is not None and ty.category == "basetype":
            s = reg.scalar(T)
            if s in SCALAR_KIND:
                return SCALAR_KIND[s], None
        if T in NESTED:
            return "Struct", T
        if T == "VkExtent2D":
            return "Extent2D", None
        if ty is not None and ty.category == "struct":
            return "Opaque", None  # VkConformanceVersion and the like: rule a only
        die("%s.%s: unsupported member type %s" % (st, m.name, m.type))

    def count_of(self, m):
        n = 1
        for e in m.array:
            if e.isdigit():
                n *= int(e)
            else:
                return "sizeof(%s) / sizeof(%s[0])" % ("%s", "%s")  # resolved by the caller
        return n

    def members(self, st):
        """-> list of rows (name, kind, nested, count_expr, rule) and whether every member has a rule."""
        reg = self.reg
        t = reg.types[st]
        rows, complete, hide = [], True, False
        for m in t.members:
            if m.name in ("sType", "pNext"):
                continue
            kind, nested = self.kind_of(st, m)
            arr = 1
            arr_expr = None
            for e in m.array:
                if e.isdigit():
                    arr *= int(e)
                else:
                    arr_expr = e
            rule = self.explicit(st, m.name)
            if rule is None:
                if kind in ("Bytes", "Opaque", "Ptr"):
                    rule = None
                elif kind == "Struct":
                    rule = "nested"
                else:
                    rule = self.default(m, kind, arr if arr_expr is None else 0)
            if rule is None:
                complete = False
                self.errors.append("%s.%s (%s)" % (st, m.name, kind))
                rule = "a"
            if rule == "hide":
                hide = True
                rule = "a"
            if rule != "a" and kind in ("Bytes", "Opaque", "Ptr"):
                die("%s.%s: rule %s on a %s member" % (st, m.name, rule, kind))
            if kind == "Enum" and rule not in ("a", "eq") and not rule.startswith("pick"):
                if rule != "min":  # an enum holding a single sample count bit (e.g. FragmentShadingRate) may take min
                    die("%s.%s: enum member needs a, eq, min or pick" % (st, m.name))
            rows.append((m.name, kind, nested, arr, arr_expr, rule))
        return rows, complete, hide

    def providers(self, st):
        ifs = self.mi.prov.get(("type", st), [])
        core = any(i.kind == "feature" for i in ifs)
        exts = sorted({i.name for i in ifs if i.kind != "feature"})
        return core, exts

    def prop_structs(self):
        reg = self.reg
        out = []
        for name, t in sorted(reg.types.items()):
            if t.category != "struct" or t.alias or not reg.type_available(name):
                continue
            if "VkPhysicalDeviceProperties2" not in [reg.canon(e) for e in t.structextends]:
                continue
            if not self.mi.allowed_key(("type", name)) or self.mi.ov.hidden_struct(name):
                continue
            out.append(name)
        return out


def stype_of(reg, st):
    for m in reg.types[st].members:
        if m.name == "sType" and m.values:
            return m.values[0]
    return None


def pick_values(reg, st, member, rule):
    """pick:<v1>,<v2>... -> enum constant names of the member's type (short names expanded)."""
    T = reg.canon(next(m.type for m in reg.types[st].members if m.name == member))
    et = reg.enums.get(T)
    names = [v.name for v in et.values] if et else []
    out = []
    for short in rule.split(":", 1)[1].split(","):
        hit = [n for n in names if n.endswith("_" + short) or n == short]
        if not hit:
            die("%s.%s: pick value %s is not a %s value" % (st, member, short, T))
        out.append(min(hit, key=len))
    return out


def emit_hetero(reg, mi, requires_fn):
    g = Gen(reg, mi, requires_fn)
    structs = g.prop_structs()
    tables = []   # (name, rows, stype, core, exts, requires)
    core_errors = []
    for st in ["VkPhysicalDeviceLimits", "VkPhysicalDeviceSparseProperties", "VkPhysicalDeviceProperties"] + structs:
        before = len(g.errors)
        rows, complete, hide = g.members(st)
        core, exts = g.providers(st)
        if st in NESTED or st == "VkPhysicalDeviceProperties":
            core, exts = True, []
        if not complete and core:
            core_errors += g.errors[before:]
        if (not complete or hide) and not core:
            g.hidden.update(exts)
        tables.append((st, rows, stype_of(reg, st), core, exts, requires_fn(reg, st) if st not in NESTED and st != "VkPhysicalDeviceProperties" else ""))
    if core_errors:
        die("members of core property structs without a merge rule (add them to codegen/hetero_merge.txt): " + ", ".join(core_errors))
    unused = ["%s.%s %s (%s)" % (r[0], r[1], r[2], r[3]) for r in g.rules if not r[4]]
    if unused:
        die("rules matching no member: " + ", ".join(unused))

    banner = "// GENERATED by codegen/gen.py (codegen/hetero.py, codegen/hetero_merge.txt) from vk.xml %s — do not edit\n" % reg.header_version
    h = [banner, """#pragma once

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>

namespace wdb::gen {

// Chaos exec (docs/CHAOS_EXEC.md section 4): how each member of a property struct is merged across A and B.
enum class MergeKind : uint8_t { U32, I32, U64, I64, F32, Bool, Flags32, Flags64, Enum, Bytes, Opaque, Ptr, Extent2D, Struct };
enum class MergeRule : uint8_t { A, Min, Max, And, Range, Pick, Eq, Nested };
struct MergeStruct;
struct MergeMember {
    const char* name;
    uint32_t offset;            // offsetof(struct, member)
    uint32_t size;              // sizeof the member (all elements)
    uint32_t count;             // array elements (1 for a scalar)
    MergeKind kind;
    MergeRule rule;
    const int32_t* pick;        // Pick: the enum values, least capable first
    uint32_t npick;
    const MergeStruct* nested;  // Struct: the member's own table
};
struct MergeStruct {
    VkStructureType stype;      // VK_STRUCTURE_TYPE_MAX_ENUM for the structs without sType
    const char* name;
    uint32_t size;
    const MergeMember* members;
    uint32_t count;
    bool core;                  // provided by a core version
    const char* exts;           // providing extensions, comma separated ("" for core-only structs)
    const char* requires_;      // as FeatureStructInfo::requires_ ("" = always)
};

extern const MergeStruct kPropertiesStruct;  // VkPhysicalDeviceProperties (limits and sparseProperties nested)
extern const MergeStruct kLimitsStruct;      // VkPhysicalDeviceLimits
extern const MergeStruct kPropStructs[];     // every allowed struct extending VkPhysicalDeviceProperties2, sorted by name
extern const size_t kPropStructCount;
const MergeStruct* find_prop_struct(VkStructureType stype);

// Extensions whose property structs cannot be merged member by member: hidden from the application under hetero.
extern const char* const kHeteroHiddenExts[];
extern const size_t kHeteroHiddenExtCount;

}  // namespace wdb::gen
"""]
    c = [banner, '#include "hetero_props.h"\n\n#include <cstddef>\n\nnamespace wdb::gen {\nnamespace {\n\n']
    kind_cpp = lambda k: "MergeKind::" + k
    rule_cpp = {"a": "A", "min": "Min", "max": "Max", "and": "And", "range": "Range", "eq": "Eq", "nested": "Nested"}
    ident = {}
    for st, rows, stype, core, exts, req in tables:
        guard = reg.protect_of("type", st)
        body = ""
        for name, kind, nested, arr, arr_expr, rule in rows:
            if rule.startswith("pick"):
                vals = pick_values(reg, st, name, rule)
                body += "const int32_t k%s_%s_pick[] = {%s};\n" % (st, name, ", ".join(vals))
        body += "const MergeMember k%s_m[] = {\n" % st
        for name, kind, nested, arr, arr_expr, rule in rows:
            cnt = "1" if arr == 1 and arr_expr is None else "static_cast<uint32_t>(sizeof(%s::%s) / sizeof(%s::%s[0]))" % (st, name, st, name) if kind != "Bytes" else "1"
            if rule.startswith("pick"):
                pk, npk, r = "k%s_%s_pick" % (st, name), "static_cast<uint32_t>(sizeof(k%s_%s_pick) / sizeof(int32_t))" % (st, name), "Pick"
            else:
                pk, npk, r = "nullptr", "0", rule_cpp[rule]
            nest = "&k%s" % nested if nested else "nullptr"
            body += '    {"%s", static_cast<uint32_t>(offsetof(%s, %s)), static_cast<uint32_t>(sizeof(%s::%s)), %s, %s, MergeRule::%s, %s, %s, %s},\n' % (
                name, st, name, st, name, cnt, kind_cpp(kind), r, pk, npk, nest)
        body += "};\n"
        if st in NESTED:
            body += 'const MergeStruct k%s = {VK_STRUCTURE_TYPE_MAX_ENUM, "%s", sizeof(%s), k%s_m, %d, true, "", ""};\n' % (st, st, st, st, len(rows))
        c.append(guard and "#ifdef %s\n%s#endif\n" % (guard, body) or body)
    c.append("\n}  // namespace\n\n")
    c.append('const MergeStruct kLimitsStruct = kVkPhysicalDeviceLimits;\n')
    c.append('const MergeStruct kPropertiesStruct = {VK_STRUCTURE_TYPE_MAX_ENUM, "VkPhysicalDeviceProperties", sizeof(VkPhysicalDeviceProperties), '
             'kVkPhysicalDeviceProperties_m, %d, true, "", ""};\n\n' % len(tables[2][1]))
    c.append("const MergeStruct kPropStructs[] = {\n")
    for st, rows, stype, core, exts, req in tables[3:]:
        guard = reg.protect_of("type", st)
        ent = '    {%s, "%s", sizeof(%s), k%s_m, %d, %s, "%s", "%s"},\n' % (stype, st, st, st, len(rows), "true" if core else "false",
                                                                     ",".join(exts), req)
        c.append(guard and "#ifdef %s\n%s#endif\n" % (guard, ent) or ent)
    c.append("};\nconst size_t kPropStructCount = sizeof(kPropStructs) / sizeof(kPropStructs[0]);\n\n")
    c.append("""const MergeStruct* find_prop_struct(VkStructureType stype) {
    for (size_t i = 0; i < kPropStructCount; ++i)
        if (kPropStructs[i].stype == stype) return &kPropStructs[i];
    return nullptr;
}

""")
    hidden = sorted(g.hidden)
    c.append("const char* const kHeteroHiddenExts[] = {\n")
    for e in hidden:
        c.append('    "%s",\n' % e)
    if not hidden:
        c.append("    nullptr,\n")
    c.append("};\nconst size_t kHeteroHiddenExtCount = %d;\n\n}  // namespace wdb::gen\n" % len(hidden))
    return {"hetero_props.h": "".join(h), "hetero_props.cpp": "".join(c)}, (len(tables) - 3, len(hidden), sorted(set(g.errors)))
