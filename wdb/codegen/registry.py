"""Small registry model over Khronos vk.xml (api="vulkan" only).

Parsed directly with ElementTree rather than via the vendored reg.py/generator.py:
those drive a callback-based, header-emission-oriented pipeline and pull in
apiconventions/spec_tools; we only need a queryable model (commands, params,
structs, enums, extensions) and want output that cannot shift when the Khronos
Python API is refactored between releases.

The model is deliberately wider than WP2's outputs need. Stage 1 (handle wrapping,
per-device deep pNext unwrapping) reads the same facts:
  * Param/Member: type, pointer depth, const-ness, fixed arrays, len expressions,
    optional, externsync -> which arguments carry handles and how many.
  * Type.category/dispatchable/parent -> which handle types need wrapping.
  * Struct: members, structextends, sType value -> pNext chain walking.
  * Interface (feature or extension): requires, promotedto, availability ->
    which structs/commands exist on a given device.
"""

import re
import xml.etree.ElementTree as ET
from dataclasses import dataclass, field
from typing import Dict, List, Optional

API = "vulkan"


def _api_ok(attr):
    """True if an `api=` attribute (comma list, or absent) includes vulkan."""
    return attr is None or API in attr.split(",")


def flat_text(e):
    """Declaration text of a <param>/<member>, comments dropped, whitespace normalised."""
    parts = [e.text or ""]
    for c in e:
        if c.tag != "comment":
            parts.append(flat_text(c) if len(c) else (c.text or ""))
        parts.append(c.tail or "")
    return " ".join("".join(parts).split())


@dataclass
class Param:
    """A command parameter or struct member."""
    name: str
    type: str
    decl: str                      # full C declaration, e.g. "const float blendConstants[4]"
    const: bool                    # pointee/value is const
    ptr: int                       # pointer depth
    array: List[str]               # fixed array extents (strings; may be enum names)
    len: List[str]                 # len= expressions ("null-terminated", "count", ...)
    optional: bool
    externsync: bool
    values: List[str]              # sType value(s) for struct members
    attrs: Dict[str, str]


def parse_param(e) -> Param:
    t = e.find("type")
    n = e.find("name")
    prefix = e.text or ""
    between = t.tail or ""
    after = n.tail or ""
    for c in list(e)[list(e).index(n) + 1:]:
        if c.tag == "enum":
            after += (c.text or "")
        after += c.tail or ""
    return Param(
        name=n.text,
        type=t.text,
        decl=flat_text(e),
        const="const" in prefix.split(),
        ptr=between.count("*"),
        array=re.findall(r"\[([^\]]*)\]", after),
        len=e.get("len", "").split(",") if e.get("len") else [],
        optional=(e.get("optional", "false").split(",")[0] == "true"),
        externsync=e.get("externsync") is not None,
        values=e.get("values", "").split(",") if e.get("values") else [],
        attrs=dict(e.attrib),
    )


@dataclass
class Type:
    name: str
    category: str                  # handle|enum|bitmask|basetype|struct|union|funcpointer|external
    alias: Optional[str] = None
    # handle
    dispatchable: bool = False
    parent: Optional[str] = None
    objtype: Optional[str] = None
    # basetype/bitmask: underlying C type (VkFlags -> uint32_t chain resolved by Registry.scalar)
    underlying: Optional[str] = None
    bits: Optional[str] = None     # bitmask: FlagBits enum name
    # struct/union
    members: List[Param] = field(default_factory=list)
    structextends: List[str] = field(default_factory=list)
    returnedonly: bool = False


@dataclass
class EnumValue:
    name: str
    alias: Optional[str]
    source: str                    # "" for base definition, else interface name
    available: bool = True         # False if only provided by excluded (provisional/vulkansc/beta-guarded) items
    protect: Optional[str] = None  # per-enumerant preprocessor guard (e.g. platform headers)


@dataclass
class EnumType:
    name: str
    kind: str                      # "enum" | "bitmask"
    bitwidth: int
    values: List[EnumValue] = field(default_factory=list)


@dataclass
class Command:
    name: str
    alias: Optional[str]
    ret: str
    params: List[Param]
    attrs: Dict[str, str]

    @property
    def is_alias(self):
        return self.alias is not None


@dataclass
class Interface:
    """A <feature> (core version) or <extension>."""
    name: str
    kind: str                      # "feature" | "instance" | "device"
    number: int
    available: bool                # vulkan-supported, non-provisional
    provisional: bool = False
    protect: Optional[str] = None  # platform preprocessor guard
    promotedto: Optional[str] = None
    deprecatedby: Optional[str] = None
    obsoletedby: Optional[str] = None
    depends: Optional[str] = None
    # (item kind, name, api_ok) in document order; kind in type|command|enum
    requires: List[tuple] = field(default_factory=list)


class Registry:
    def __init__(self, path):
        root = ET.parse(path).getroot()
        self.types: Dict[str, Type] = {}
        self.enums: Dict[str, EnumType] = {}
        self.commands: Dict[str, Command] = {}
        self.interfaces: List[Interface] = []
        self.platforms: Dict[str, str] = {}
        self.header_version = ""
        self._reqs: Dict[tuple, List[bool]] = {}
        self._parse_platforms(root)
        self._parse_types(root)
        self._parse_enums(root)
        self._parse_commands(root)
        self._parse_interfaces(root)
        self._parse_version(root)

    # ---- parsing -------------------------------------------------------------
    def _parse_platforms(self, root):
        for p in root.iter("platform"):
            self.platforms[p.get("name")] = p.get("protect")

    def _parse_version(self, root):
        build, mm = "", "1.x"
        for t in root.iter("type"):
            if t.get("category") != "define":
                continue
            text = "".join(t.itertext())
            m = re.search(r"#define VK_HEADER_VERSION\s+(\d+)", text)
            if m and API in (t.get("api") or "").split(","):
                build = m.group(1)
            m = re.search(r"VK_MAKE_API_VERSION\s*\(0,\s*(\d+),\s*(\d+),\s*VK_HEADER_VERSION\)", text)
            if m and (t.get("api") or "").startswith("vulkan"):
                mm = "%s.%s" % m.groups()
        self.header_version = "%s.%s" % (mm, build)

    def _parse_types(self, root):
        for t in root.find("types").findall("type"):
            if not _api_ok(t.get("api")):
                continue
            cat = t.get("category")
            name = t.get("name")
            if cat in ("struct", "union"):
                ty = Type(name, cat, alias=t.get("alias"))
                ty.structextends = t.get("structextends", "").split(",") if t.get("structextends") else []
                ty.returnedonly = t.get("returnedonly") == "true"
                for m in t.findall("member"):
                    if _api_ok(m.get("api")):
                        ty.members.append(parse_param(m))
                self.types[name] = ty
            elif cat == "handle":
                if t.get("alias"):
                    self.types[name] = Type(name, cat, alias=t.get("alias"))
                    continue
                name = t.find("name").text
                disp = (t.find("type").text == "VK_DEFINE_HANDLE")
                self.types[name] = Type(name, cat, dispatchable=disp, parent=t.get("parent"),
                                        objtype=t.get("objtypeenum"))
            elif cat == "enum":
                self.types[name] = Type(name, cat, alias=t.get("alias"))
            elif cat == "bitmask":
                if t.get("alias"):
                    self.types[name] = Type(name, cat, alias=t.get("alias"))
                else:
                    self.types[t.find("name").text] = Type(
                        t.find("name").text, cat, underlying=t.find("type").text,
                        bits=t.get("requires") or t.get("bitvalues"))
            elif cat == "basetype":
                n, ty = t.find("name"), t.find("type")
                if n is not None and ty is not None and "*" not in (ty.tail or ""):
                    self.types[n.text] = Type(n.text, cat, underlying=ty.text)
                elif n is not None:
                    self.types[n.text] = Type(n.text, "external")
            elif cat == "funcpointer":
                n = t.find("name") if t.find("name") is not None else t.find("proto/name")
                if n is not None:
                    self.types[n.text] = Type(n.text, cat)

    def _parse_enums(self, root):
        for e in root.findall("enums"):
            kind = e.get("type")
            if kind not in ("enum", "bitmask"):
                continue
            et = EnumType(e.get("name"), kind, int(e.get("bitwidth", "32")))
            for v in e.findall("enum"):
                if _api_ok(v.get("api")):
                    et.values.append(EnumValue(v.get("name"), v.get("alias"), ""))
            self.enums[et.name] = et

    def _parse_commands(self, root):
        for c in root.find("commands").findall("command"):
            if not _api_ok(c.get("api")):
                continue
            if c.get("alias"):
                self.commands[c.get("name")] = Command(c.get("name"), c.get("alias"), "", [], dict(c.attrib))
                continue
            proto = c.find("proto")
            params = [parse_param(p) for p in c.findall("param") if _api_ok(p.get("api"))]
            self.commands[proto.find("name").text] = Command(
                proto.find("name").text, None, proto.find("type").text, params, dict(c.attrib))
        for cmd in self.commands.values():
            if cmd.alias:
                tgt = self.commands[cmd.alias]
                cmd.ret, cmd.params = tgt.ret, tgt.params

    def _parse_interfaces(self, root):
        for f in root.findall("feature"):
            vk = _api_ok(f.get("api"))
            self._add_interface(Interface(f.get("name"), "feature", int(f.get("number").replace(".", "")),
                                          vk), f, keep=vk)
        exts = root.find("extensions")
        for x in exts.findall("extension"):
            supported = x.get("supported", "")
            vk = API in supported.split(",")
            prov = x.get("provisional") == "true"
            plat = x.get("platform")
            iface = Interface(
                x.get("name"), x.get("type") or "", int(x.get("number")),
                available=vk and not prov, provisional=prov,
                protect=self.platforms.get(plat) if plat else None,
                promotedto=x.get("promotedto"), deprecatedby=x.get("deprecatedby"),
                obsoletedby=x.get("obsoletedby"), depends=x.get("depends"))
            self._add_interface(iface, x, keep=vk)  # disabled/vulkansc-only still mark their types unavailable

    def _add_interface(self, iface, el, keep):
        for r in el.findall("require"):
            ok = _api_ok(r.get("api")) and iface.available
            for item in r:
                if item.tag in ("type", "command", "enum"):
                    iface.requires.append((item.tag, item.get("name"), ok and _api_ok(item.get("api"))))
                    self._reqs.setdefault((item.tag, item.get("name")), []).append(
                        ok and _api_ok(item.get("api")))
                    prot = item.get("protect")
                    beta = prot == "VK_ENABLE_BETA_EXTENSIONS"
                    if item.tag == "enum" and item.get("extends") in self.enums:
                        self.enums[item.get("extends")].values.append(
                            EnumValue(item.get("name"), item.get("alias"), iface.name,
                                      ok and _api_ok(item.get("api")) and not beta, prot))
        if keep:
            self.interfaces.append(iface)

    # ---- queries -------------------------------------------------------------
    def canon(self, name):
        """Follow type aliases to the canonical type name."""
        seen = set()
        while name in self.types and self.types[name].alias and name not in seen:
            seen.add(name)
            name = self.types[name].alias
        return name

    def canon_cmd(self, name):
        while self.commands[name].alias:
            name = self.commands[name].alias
        return name

    def available(self, kind, name):
        """Part of a vulkan, non-provisional interface (or required by none at all)."""
        flags = self._reqs.get((kind, name))
        return True if flags is None else any(flags)

    def type_available(self, name):
        """Alias-aware: a type is available if it or any alias of it is required."""
        c = self.canon(name)
        if self.available("type", c):
            return True
        return any(t.alias and self.canon(t.name) == c and self.available("type", t.name)
                   for t in self.types.values())

    def protect_of(self, kind, name):
        """Platform guard for an item, or None if it is also provided unguarded."""
        guards = []
        for i in self.interfaces:
            if i.available and any(k == kind and n == name and ok for k, n, ok in i.requires):
                guards.append(i.protect)
        if not guards or None in guards:
            return None
        return guards[0]

    def scalar(self, name):
        """Resolve a basetype/bitmask chain to a builtin C scalar, or None."""
        name = self.canon(name)
        seen = set()
        while name in self.types and name not in seen:
            seen.add(name)
            u = self.types[name].underlying
            if not u:
                return None
            name = u
        return name if name not in self.types else None

    def command_level(self, cmd):
        """'device' if dispatched through a VkDevice-derived first parameter, else 'instance'."""
        t = self.canon(cmd.params[0].type) if cmd.params else ""
        while t:
            if t == "VkDevice":
                return "device"
            ty = self.types.get(t)
            if ty is None or ty.category != "handle":
                return "instance"
            t = ty.parent
        return "instance"
