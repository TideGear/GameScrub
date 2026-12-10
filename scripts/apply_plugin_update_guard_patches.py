#!/usr/bin/env python3
"""
Hold back same-schema PC-engine plugin updates in a decompiled GameHub tree.

WHY
---
GameHub's launch path asks the server for a newer PC-engine plugin and downloads
whatever comes back, even when the installed plugin is Ready. So the plugin moves
BETWEEN GameHub releases (6.3.1: 107 -> 108; 6.3.2: 109 -> 110, same base, same
schemaVersion). GameScrub's shadow dex is cut against one exact plugin, so each
swap costs dual-motor rumble AND the plugin-side privacy stubs until a rebuild.

WHAT THIS PATCHES
-----------------
Two calls. First, at the top of the plugin/latest request (6.3.2: Lhg9;->a):

    BhPluginUpdateGuard.noteRequest(arg1, arg2, arg3)

so the guard can tell a routine update check from a repair/install request, which
the host sends with the installed version blank and which must never be blocked.
Second, in the host's update check right after it unwraps the server's update
record (6.3.2: Lfg9;->k, the check-cast to Lypp;):

    record = BhPluginUpdateGuard.filter(record)

filter() returns null to suppress the update. Null is exactly what the host
already handles for the server's own "no update" answer (it takes the stock
"nothing to do" exit), so no new code path is introduced. See
extension/BhPluginUpdateGuard.java for the policy, and for why every failure
there fails OPEN (the update goes through) rather than closed.

HOW IT IS LOCATED (no R8 letters are pinned)
--------------------------------------------
  1. API class: the smali file holding the endpoint literal
     "game/mobile/v1/plugin/latest"; its (String,String,String,ContinuationImpl)
     Object method is the request.
  2. Record class: the kotlinx serializer carrying the element names
     "plugin_version", "schema_version" and "apk_url". It allocates exactly itself
     plus the data class, so `new-instance` minus self is the record type.
  3. Injection site: the call to (1) that is followed, in the same method, by
        check-cast wrapper ; invoke-virtual wrapper->x()Object ;
        move-result-object r ; check-cast r, <record>
     That unwrap-and-cast is what separates the UPDATE check from the other
     caller of the same API, which passes three nulls and returns the raw result
     (the "install the plugin" request, which must never be blocked).
Exactly one such site must exist, or the script fails rather than guessing.

Usage:
    python3 apply_plugin_update_guard_patches.py <apktool_decompile_dir>
"""
import re
import sys
from pathlib import Path

GUARD = "Lcom/xj/winemu/vibration/BhPluginUpdateGuard;"
ENDPOINT = '"game/mobile/v1/plugin/latest"'
API_SIG = ("(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;"
           "Lkotlin/coroutines/jvm/internal/ContinuationImpl;)Ljava/lang/Object;")
RECORD_ELEMENTS = ('"plugin_version"', '"schema_version"', '"apk_url"')
MARKER = "# BH: hold back same-schema PC-engine plugin updates"


def die(msg):
    print(f"ERROR: {msg}", file=sys.stderr)
    sys.exit(1)


def read(p: Path) -> str:
    return p.read_text(encoding="utf-8", errors="replace")


def smali_files(root: Path):
    for d in sorted(root.glob("smali*")):
        if d.is_dir():
            yield from d.rglob("*.smali")


def type_of(root: Path, p: Path) -> str:
    rel = p.relative_to(root).as_posix()
    return "L" + rel.split("/", 1)[1][:-len(".smali")] + ";"


def locate_api(root: Path, files):
    """(file, type, method name) of the plugin/latest request."""
    hits = []
    for f in files:
        src = read(f)
        if ENDPOINT not in src:
            continue
        for m in re.finditer(
                r"^\.method [^\n]*? (\w+)" + re.escape(API_SIG) + r"\n", src, re.M):
            end = src.find("\n.end method", m.end())
            if end >= 0 and ENDPOINT in src[m.end():end]:
                hits.append((f, type_of(root, f), m.group(1)))
    if len(hits) != 1:
        die(f"expected exactly one method with signature {API_SIG} that uses "
            f"{ENDPOINT}, found {len(hits)}: "
            f"{[(h[1], h[2]) for h in hits]} - re-anchor.")
    f, t, name = hits[0]
    print(f"    update API: {t}->{name}  ({f.relative_to(root).as_posix()})")
    return hits[0]


def locate_record(root: Path, files) -> str:
    """Type of the server's update record, via its generated serializer."""
    sers = [f for f in files
            if all(e in (s := read(f)) for e in RECORD_ELEMENTS)
            and "GeneratedSerializer" in s]
    if len(sers) != 1:
        die(f"expected exactly one serializer carrying {RECORD_ELEMENTS}, found "
            f"{len(sers)}: {[type_of(root, f) for f in sers]} - re-anchor.")
    ser = sers[0]
    own = type_of(root, ser)
    allocs = {a for a in re.findall(r"new-instance [vp]\d+, (L[\w$/]+;)", read(ser))
              if a != own and not a.startswith(("Lkotlin", "Ljava", "Landroid"))}
    if len(allocs) != 1:
        die(f"serializer {own} allocates {sorted(allocs)}; expected exactly one "
            f"record class besides itself - re-anchor.")
    rec = allocs.pop()
    print(f"    update record: {rec}  (serializer {own})")
    return rec


def build_chain(record: str) -> re.Pattern:
    skip = r"(?:[ \t]*\.line \d+\n|[ \t]*\n)*"
    return re.compile(
        r"[ \t]*check-cast (?P<w>[vp]\d+), (?P<wt>L[\w$/]+;)\n" + skip +
        r"[ \t]*invoke-virtual \{(?P=w)\}, (?P=wt)->\w+\(\)Ljava/lang/Object;\n" + skip +
        r"[ \t]*move-result-object (?P<r>[vp]\d+)\n" + skip +
        r"[ \t]*check-cast (?P=r), " + re.escape(record) + r"\n")


def inject(root: Path, files, api_type: str, api_name: str, record: str):
    call = re.compile(
        r"invoke-virtual \{[^}]*\}, " + re.escape(api_type) + "->" +
        re.escape(api_name) + re.escape(API_SIG))
    chain = build_chain(record)
    sites = []          # (file, src, method_end, match)
    already = 0
    for f in files:
        src = read(f)
        if api_type + "->" + api_name not in src:
            continue
        if f"{GUARD}->filter(" in src:
            already += 1
            continue
        for mm in re.finditer(r"^\.method[^\n]*\n", src, re.M):
            end = src.find("\n.end method", mm.end())
            if end < 0:
                continue
            body_start = mm.end()
            for c in call.finditer(src, body_start, end):
                m = chain.search(src, c.end(), end)
                if m:
                    sites.append((f, src, m))
    if already and not sites:
        print("OK: plugin update guard already injected")
        return
    if len(sites) != 1:
        die(f"expected exactly one call to {api_type}->{api_name} that unwraps and "
            f"casts its result to {record}, found {len(sites)}: "
            f"{[(type_of(root, s[0])) for s in sites]}. The other caller must be "
            f"the null-argument install request; if the update check was "
            f"restructured, re-anchor.")
    f, src, m = sites[0]
    reg = m.group("r")
    if int(reg[1:]) > 15:
        die(f"result register {reg} needs invoke-static/range; extend the script.")
    patch = (
        "\n"
        f"    {MARKER}.\n"
        "    # filter() returns null to suppress the update (the host already treats\n"
        "    # null as the server's own \"no update\"), and returns the record\n"
        "    # unchanged on any doubt. See BhPluginUpdateGuard for the policy.\n"
        f"    invoke-static {{{reg}}}, {GUARD}->filter(Ljava/lang/Object;)Ljava/lang/Object;\n"
        f"    move-result-object {reg}\n"
        f"    check-cast {reg}, {record}\n"
    )
    out = src[:m.end()] + patch + src[m.end():]
    with open(f, "w", encoding="utf-8", newline="") as fh:
        fh.write(out)
    print(f"OK: {type_of(root, f)}: plugin update check -> BhPluginUpdateGuard.filter "
          f"(result register {reg})")


def inject_request_note(root: Path, api_file: Path, api_name: str):
    """Top of the plugin/latest request: tell the guard what was asked.

    A routine update check carries all three arguments. The host sends the same
    request with the installed version BLANK when it has no usable plugin (first
    install, schema change, or a broken install being repaired), and the guard
    must never block that one. The arguments are the method's three String
    parameters p1..p3; they sit above .locals, so the /range form is required.
    """
    src = read(api_file)
    if f"{GUARD}->noteRequest(" in src:
        print("OK: plugin update request note already injected")
        return
    m = re.search(r"^\.method [^\n]*? " + re.escape(api_name) +
                  re.escape(API_SIG) + r"\n", src, re.M)
    if not m:
        die(f"could not re-find {api_name}{API_SIG} in {api_file.name}")
    end = src.find("\n.end method", m.end())
    reg = re.compile(r"^[ \t]*\.(?:locals|registers)[ \t]+\d+[ \t]*\n",
                     re.M).search(src, m.end(), end)
    if not reg:
        die(f"no .locals/.registers in {api_file.name}'s {api_name}")
    patch = (
        "\n"
        "    # BH: tell BhPluginUpdateGuard whether this is a routine update check\n"
        "    # (all three arguments present) or a repair/install request (a blank\n"
        "    # one), which it must never block.\n"
        f"    invoke-static/range {{p1 .. p3}}, {GUARD}->noteRequest("
        "Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V\n"
    )
    with open(api_file, "w", encoding="utf-8", newline="") as fh:
        fh.write(src[:reg.end()] + patch + src[reg.end():])
    print(f"OK: {type_of(root, api_file)}->{api_name}: request arguments -> "
          f"BhPluginUpdateGuard.noteRequest")


def main():
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        sys.exit(2)
    root = Path(sys.argv[1])
    if not root.is_dir():
        die(f"{root} is not a directory")
    files = list(smali_files(root))
    print("=== Plugin update guard ===")
    api_file, api_type, api_name = locate_api(root, files)
    record = locate_record(root, files)
    inject(root, files, api_type, api_name, record)
    inject_request_note(root, api_file, api_name)


if __name__ == "__main__":
    main()
