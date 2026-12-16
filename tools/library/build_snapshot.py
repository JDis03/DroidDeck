#!/usr/bin/env python3
"""Build the Library tab's bundled data from the site's site.json.

Usage: build_snapshot.py <catalog repo> <output.json>

Keeps MaliBridge-route results only (app stack "malibridge", no separate driver stack), drops the marker rows
(canaries), and blanks any note that names an outside driver or other project. Then the WHOLE output is scanned for those
names (game names, ids, device names, everything), with ALLOW listing the exact strings that are real game names; any other
hit fails the build. "schema" is the data schema the app reads (MbSyncConfig.SCHEMA).
"""
import json
import re
import sys

BANNED_NOTE = re.compile(
    r"pan\s*vk|panfrost|turnip|freedreno|venus|bannerlator|winlator|gamenative|gamehub|mesa|radv|zink|wonderkast|zenithblue|fristonerr|faux123|wallentx|pocket[\s-]*foundry|jdmg",
    re.I,
)
# Exact strings in the output that contain a banned word but are a game's own name or id (case-sensitive, removed before the scan).
ALLOW = (
    "Black Mesa",
    "black-mesa",
)
SCHEMA = 1
PREFIX = "https://shared.akamai.steamstatic.com/store_item_assets/steam/apps/"
FIXED_MARKERS = {
    "lumora-pad-x9",
    "korvex-nova-12-pro",
    "hades--lumora-pad-x9--player_report",
    "celeste--lumora-pad-x9--player_report",
    "dead-cells--korvex-nova-12-pro--player_report",
}


def banned_hits(text: str) -> list:
    """Every banned name left in the text once the allowed game names are taken out."""
    for name in ALLOW:
        text = text.replace(name, " ")
    return sorted({m.group(0) for m in BANNED_NOTE.finditer(text)})


def ours(result: dict) -> bool:
    route = result.get("route") or {}
    return (route.get("app") or {}).get("stack") == "malibridge" and not route.get("driver")


def tail(url):
    return url[len(PREFIX):] if url and url.startswith(PREFIX) else url


def note_of(result: dict) -> str:
    note = (result.get("note") or "").strip()
    return "" if BANNED_NOTE.search(note) else note


def settings_of(result: dict):
    raw = result.get("settings")
    if not raw:
        return None
    out = {}
    if raw.get("renderResolution"):
        out["res"] = raw["renderResolution"]
    if raw.get("perfMode"):
        out["mode"] = raw["perfMode"]
    if raw.get("proton"):
        out["proton"] = raw["proton"]
    layer = raw.get("translation") or {}
    if layer.get("layer"):
        out["tl"] = " ".join(x for x in (layer["layer"], layer.get("version")) if x)
    options = (raw.get("inGame") or {}).get("options") or []
    if options:
        out["ing"] = options[0]
    return out or None


def compact_result(r: dict) -> dict:
    out = {"d": r["deviceId"], "t": (r.get("date") or "")[:10], "e": r.get("evidence"), "s": r.get("source")}
    if r.get("rating"):
        out["r"] = r["rating"]
    fps = r.get("fps")
    if fps:
        out["l"], out["h"] = fps["min"], fps["max"]
        if fps.get("approx"):
            out["a"] = 1
        if fps.get("menu"):
            out["m"] = 1
    version = (r.get("route") or {}).get("app", {}).get("version")
    if version:
        out["v"] = version
    note = note_of(r)
    if note:
        out["n"] = note
    custom = r.get("customDevice")
    if custom:
        out["c"] = {k: v for k, v in {"n": custom.get("name"), "g": custom.get("gpuModel"), "f": custom.get("familyId"), "r": custom.get("driver")}.items() if v}
    settings = settings_of(r)
    if settings:
        out["S"] = settings
    return out


def build(site: dict) -> dict:
    meta = json.loads(site["meta"])
    devices = [
        {k: v for k, v in {"i": d["id"], "n": d["name"], "g": d.get("gpuModel"), "c": d.get("cores"), "r": d.get("driver"), "f": d.get("familyId")}.items() if v is not None}
        for d in meta["devices"]
        if d["id"] not in FIXED_MARKERS
    ]
    families = [[f["id"], f["gpuModel"], f.get("minDriver"), f.get("maxDriver"), f.get("label")] for f in meta["families"]]
    games = []
    results_by_game = {}
    for payload in site["games"].values():
        p = json.loads(payload)
        marker = p.get("k")
        game = p["game"]
        rows = [r for r in p["results"] if r.get("id") != marker and r.get("id") not in FIXED_MARKERS and r.get("deviceId") not in FIXED_MARKERS and ours(r)]
        results_by_game[game["id"]] = rows
        images = game.get("images") or {}
        entry = {"i": game["id"], "n": game["name"]}
        if game.get("appid"):
            entry["a"] = game["appid"]
        if game.get("genres"):
            entry["g"] = game["genres"]
        if game.get("year"):
            entry["y"] = game["year"]
        cap, hero = tail(images.get("capsule")), tail(images.get("hero"))
        if cap:
            entry["c"] = cap
        if hero:
            entry["h"] = hero
        if rows:
            entry["r"] = [compact_result(r) for r in rows]
        games.append(entry)
    games.sort(key=lambda g: g["n"].lower())
    # The site's recent list carries no result ids: keep an item only when it is one of the MaliBridge-route rows just kept.
    by_appid = {g.get("a"): results_by_game[g["i"]] for g in games if g.get("a")}
    recent = []
    for item in site["reports"]:
        rows = by_appid.get(item.get("appid"), [])
        hit = any(
            (r.get("date") or "")[:10] == item.get("day")
            and r.get("fps")
            and r["fps"]["min"] == item.get("fpsLo")
            and (item.get("fpsHi") is None or r["fps"]["max"] == item.get("fpsHi"))
            for r in rows
        )
        if not hit:
            continue
        recent.append({k: v for k, v in {
            "a": item.get("appid"), "g": item["game"], "f": item.get("family"), "c": item.get("chip") or None,
            "l": item.get("fpsLo"), "h": item.get("fpsHi"), "v": item.get("ver") or None,
            "d": item["day"], "s": 1 if item.get("sendLogs") else None,
        }.items() if v is not None})
        if len(recent) == 16:
            break
    return {"schema": SCHEMA, "v": site.get("version"), "d": site.get("generated"), "base": PREFIX, "fam": families, "dev": devices, "games": games, "recent": recent}


def main() -> int:
    repo, output = sys.argv[1], sys.argv[2]
    with open(f"{repo}/worker/data/site.json", encoding="utf-8") as f:
        site = json.load(f)
    snap = build(site)
    text = json.dumps(snap, ensure_ascii=False, separators=(",", ":"), sort_keys=False)
    hits = banned_hits(text)
    if hits:
        raise SystemExit(f"banned word(s) in the snapshot: {', '.join(hits)} (add a real game name to ALLOW, or fix the data)")
    if "lumora" in text.lower() or "korvex" in text.lower():
        raise SystemExit("marker row left in the snapshot")
    with open(output, "w", encoding="utf-8") as f:
        f.write(text)
    print(f"games {len(snap['games'])} results {sum(len(g.get('r', [])) for g in snap['games'])} devices {len(snap['dev'])} recent {len(snap['recent'])} bytes {len(text.encode())}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
