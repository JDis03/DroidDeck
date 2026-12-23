#!/usr/bin/env python3
"""Fetch a vulkan.gpuinfo.org report as a Khronos profiles JSON, with the identity filled in and
what the export leaves out taken from the report's page.

    fetch_gpuinfo.py <report id> <out.json> [--name "Mali-G715"] [--registry vk.xml]

gpuinfo's profile export (api/v3/getprofile.php) leaves out extensions and feature structs its
exporter does not know: the G925 r49p1's page lists 158 extensions, the export 142 (no
VK_KHR_maintenance6, VK_KHR_load_store_op_none, VK_KHR_dynamic_rendering_local_read). The report's
page (displayreport.php, every tab in one page) has them all, so its extensions, core features
(1.0-1.4) and extension features are merged in: an extension or feature struct the export lacks is
added (a struct's VkBool32 members from vk.xml: the profiles layer's own, else third_party's), a value
that differs takes the page's. What was added or changed is in "x-malibridge".from_report_page.
Properties and formats stay as the export has them (absent: the desktop driver's values).

Also the report's memory heaps and types, as "x-malibridge" (devprofile_check.sh picks the
bridge's own imitation of that memory table when it has one).
gpuinfo's profile export leaves deviceName, deviceID, driverVersion and deviceType out of
VkPhysicalDeviceProperties; the bridge's per-GPU paths key on those (and on driverInfo, which the
export has). They are filled in from the report's listing (GPU name, driver "54.3.0" ->
VK_MAKE_VERSION(54, 3, 0), as Arm encodes it) unless the profile already has them.

Every response is kept in $VKB_DEVPROFILE_CACHE/gpuinfo (a second run asks the site nothing), and
requests to the site are spaced VKB_GPUINFO_DELAY seconds apart (default 3).
"""
import html, json, os, re, sys, time, urllib.parse, urllib.request
import xml.etree.ElementTree as ET

MEMFLAGS = {"DEVICE_LOCAL_BIT": 0x1, "HOST_VISIBLE_BIT": 0x2, "HOST_COHERENT_BIT": 0x4, "HOST_CACHED_BIT": 0x8,
            "LAZILY_ALLOCATED_BIT": 0x10, "PROTECTED_BIT": 0x20}
CACHE = os.path.join(os.environ.get("VKB_DEVPROFILE_CACHE") or os.path.expanduser("~/.cache/malibridge-devprofile"), "gpuinfo")
DELAY = float(os.environ.get("VKB_GPUINFO_DELAY", "3"))
HERE = os.path.dirname(os.path.abspath(__file__))
REGISTRIES = [os.path.join(os.path.dirname(CACHE), "vp/external/Release/64/Vulkan-Headers/registry/vk.xml"),
              os.path.join(HERE, "../../third_party/Vulkan-Headers-1.4.341/registry/vk.xml")]
CORE_FEATURES = {"features_core_10": "VkPhysicalDeviceFeatures", "features_core_11": "VkPhysicalDeviceVulkan11Features",
                 "features_core_12": "VkPhysicalDeviceVulkan12Features", "features_core_13": "VkPhysicalDeviceVulkan13Features",
                 "features_core_14": "VkPhysicalDeviceVulkan14Features"}
_last = [0.0]

def get(url):
    """The response to url, from the cache or (spaced DELAY seconds from the last request) the site"""
    key = re.sub(r"[^\w.=-]+", "_", url.split("vulkan.gpuinfo.org/", 1)[-1])[:200]
    path = os.path.join(CACHE, key)
    if os.path.exists(path):
        return open(path, "rb").read()
    time.sleep(max(0.0, _last[0] + DELAY - time.time()))
    try:
        with urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": "malibridge-devprofile"}), timeout=120) as r:
            body = r.read()
    finally:
        _last[0] = time.time()
    os.makedirs(CACHE, exist_ok=True)
    open(path + ".part", "wb").write(body)
    os.replace(path + ".part", path)
    return body

def listing(rid):
    # the report's row in the listing (GPU name, driver); the listing has no id filter, so page down to it
    for start in range(0, 20000, 100):
        q = urllib.parse.urlencode({"start": start, "length": 100, "draw": 1, "order[0][column]": 0,
                                    "order[0][dir]": "desc", "columns[0][data]": "id", "filter[platform]": "android"})
        rows = json.loads(get("https://vulkan.gpuinfo.org/api/internal/reports.php?" + q))["data"]
        if not rows: return None
        for r in rows:
            if r["id"] == rid: return r
        if rows[-1]["id"] < rid: return None
    return None

def section(page, sid):
    """The HTML of the report page's tab <div id=sid> (up to the next tab), or ''"""
    m = re.search(r"<div id='%s'" % sid, page)
    if not m: return ""
    n = re.search(r"<div id='\w+' class='tab-pane", page[m.end():])
    return page[m.start():m.end() + n.start()] if n else page[m.start():]

def memory(page):
    """The report's memory heaps and types (the profile export has none), from its page"""
    i = page.find("id='memorytypes'")
    if i < 0: return None
    seg = page[i:page.find("</tody>", i)]
    heaps, types = [], []
    for key, val, heap in re.findall(r"<td class='subkey'[^>]*>([^<]*)</td><td>(.*?)</td><td>Memory heap (\d+)</td>", seg):
        flags = sum(MEMFLAGS.get(f, 0) for f in re.findall(r"(\w+_BIT)", val))
        if key == "Flags": heaps.append({"flags": flags})
        elif key == "Size" and heaps: heaps[-1]["size"] = int(val.split()[0].replace(",", ""))
        elif key.startswith("Memory type"): types.append({"propertyFlags": flags, "heapIndex": int(heap)})
    return {"memoryHeaps": heaps, "memoryTypes": types}

def page_caps(page):
    """(extensions {name: spec version}, core features {struct: {member: bool}},
    extension features [(extension, member, bool)]) of a report page"""
    ext = {html.unescape(n): int(v) for n, v in re.findall(
        r"<td><a href='displayextensiondetail\.php\?extension=[^']*'>(\w+)</a></td><td>r\.(\d+)</td>", section(page, "extensions"))}
    core = {}
    for sid, struct in CORE_FEATURES.items():
        rows = re.findall(r"<td class='subkey'>(\w+)</td><td class='(?:un)?supported'>(true|false)</td>", section(page, sid))
        if rows: core[struct] = {k: v == "true" for k, v in rows}
    extf = [(e, k, v == "true") for k, v, e in re.findall(
        r"<td class='subkey'>(\w+)</td><td><div class='(?:un)?supported'>(true|false)</div><td>(\w+)</td>", section(page, "features_extensions"))]
    return ext, core, extf

class Registry:
    """vk.xml's feature structs: each one's VkBool32 members, aliases, and the extensions' own"""
    def __init__(self, path):
        reg = ET.parse(path).getroot()
        self.alias, self.members = {}, {}
        for t in reg.find("types").findall("type"):
            if t.get("category") != "struct" or t.get("api") == "vulkansc": continue
            if t.get("alias"): self.alias[t.get("name")] = t.get("alias"); continue
            if "VkPhysicalDeviceFeatures2" not in (t.get("structextends") or "").split(","): continue
            self.members[t.get("name")] = [m.find("name").text for m in t.findall("member")
                                           if m.get("api") != "vulkansc" and m.find("type").text == "VkBool32"]
        self.members["VkPhysicalDeviceFeatures"] = [m.find("name").text for m in
                                                    reg.find("types").find("type[@name='VkPhysicalDeviceFeatures']").findall("member")]
        self.ext = {}
        for e in reg.find("extensions").findall("extension"):
            self.ext[e.get("name")] = [t.get("name") for r in e.findall("require") for t in r.findall("type")
                                       if self.canon(t.get("name")) in self.members]

    def canon(self, name):
        while name in self.alias: name = self.alias[name]
        return name

def find(feats, reg, struct):
    """The name the profile has struct under (it or an alias), or None"""
    c = reg.canon(struct)
    return next((s for s in feats if reg.canon(s) == c), None)

def merge_page(caps, page, reg):
    """Adds to caps (a profile's device capabilities) what the report page has and the export lacks"""
    ext, core, extf = page_caps(page)
    feats = caps.setdefault("features", {})
    added_ext = [e for e in sorted(ext) if e not in caps["extensions"]]
    for e in added_ext: caps["extensions"][e] = ext[e]
    added, changed, unknown = [], [], []

    def put(struct, k, v):
        have = find(feats, reg, struct)
        if have is None:
            feats[struct] = {}
            have = struct
            added.append(struct)
        s = feats[have]
        if k not in s:
            if have not in added: added.append(f"{have}.{k}")
        elif bool(s[k]) != v:
            changed.append(f"{have}.{k}: {s[k]} -> {v}")
        s[k] = v

    for struct, vals in core.items():
        for k, v in vals.items():
            if k in reg.members.get(reg.canon(struct), ()): put(struct, k, v)
    for e, k, v in extf:
        cands = [s for s in reg.ext.get(e, ()) if k in reg.members[reg.canon(s)]]
        # an extension whose struct came with a later core version (shaderDrawParameters): the
        # profile's struct that has the member
        cands = cands or [s for s in feats if k in reg.members.get(reg.canon(s), ())]
        # else the one struct (core versions' aside) that has it
        own = [s for s, m in reg.members.items() if k in m and not re.match(r"VkPhysicalDeviceVulkan\d+Features$", s)]
        cands = cands or (own if len(own) == 1 else [])
        if not cands:
            unknown.append(f"{e}.{k}")
            continue
        put(cands[0], k, v)
    return {"extensions_added": added_ext, "features_added": added, "features_changed": changed,
            "features_unknown": unknown, "page_extensions": len(ext)}

def main():
    a = sys.argv[1:]
    if len(a) < 2: sys.exit(__doc__)
    rid, out = int(a[0]), a[1]
    name = a[a.index("--name") + 1] if "--name" in a else None
    regp = a[a.index("--registry") + 1] if "--registry" in a else next((p for p in REGISTRIES if os.path.exists(p)), None)
    if not regp: sys.exit("no vk.xml: pass --registry")
    d = json.loads(get(f"https://vulkan.gpuinfo.org/api/v3/getprofile.php?id={rid}"))
    page = get(f"https://vulkan.gpuinfo.org/displayreport.php?id={rid}").decode("utf8", "replace")
    caps = next(iter(d["capabilities"].values()))
    prof = next(iter(d["profiles"].values()))
    row = None if name else listing(rid)
    if row: name = row["gpuname"]
    m = re.search(r"driver (\d+)\.(\d+)\.(\d+)", prof.get("label", ""))
    props = caps["properties"].setdefault("VkPhysicalDeviceProperties", {})
    if name: props.setdefault("deviceName", name)
    if m:
        ma, mi, pa = map(int, m.groups())
        props.setdefault("driverVersion", (ma << 22) | (mi << 12) | pa)
    props.setdefault("deviceType", "VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU")
    props.setdefault("deviceID", 0)
    n_export = len(caps["extensions"])
    merged = merge_page(caps, page, Registry(regp))
    mem = memory(page)
    # not profiles fields (the layer does not imitate memory): devprofile_check.sh reads them
    x = d.setdefault("x-malibridge", {"gpuinfo_report": rid})
    if mem: x["memory"] = mem
    x["from_report_page"] = merged
    prof["description"] = (prof.get("description", "") + f" (gpuinfo report {rid}, merged with its page)").strip()
    json.dump(d, open(out, "w"), indent=1)
    print(f"{out}: {prof.get('label')}, {name}, Vulkan {prof.get('api-version')}; extensions {n_export} in the export, "
          f"{merged['page_extensions']} on the page, {len(merged['extensions_added'])} added; feature structs/members added "
          f"{len(merged['features_added'])}, changed {len(merged['features_changed'])}, unknown {len(merged['features_unknown'])}")

if __name__ == "__main__":
    main()
