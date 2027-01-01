#!/usr/bin/env python3
"""
Install the microSD write fix for GameHub's native Steam downloader.

Symptom: large Steam downloads (tens of GB) to an exFAT/FAT microSD card stall
after a few hundred MB and stop. Cause: libsteamkit_core.so sizes every depot
file to its final length and writes its chunks in random order. exFAT/FAT have
no sparse files, so the kernel zero-fills each gap first: the card writes
everything twice, single writes block for minutes, and GameHub's stall
watchdog cancels the download. The library stages each large file on internal
storage and copies it to the card sequentially once complete. Full write-up in
native/bh_sd_write_fix.c.

What this script does
---------------------
1. Injects one call, BhSdWriteFix.install(), into the Steam bridge factory,
   directly after
       const-string pN, "steamkit_core"
       ...
       invoke-static {pN, vM}, Lcom/sun/jna/Native;->load(...)
       move-result-object vX
   At that point the library is mapped and no bridge (so no download) exists
   yet. The call takes no registers, so .locals is untouched.
2. Holds GameHub's Steam stall watchdog while the SD card is still writing.
   The method that decides a download "made no progress for too long" (6.3.2:
   Luv3;->X(Ljqa;)Z, fires after 5 min without byte progress) gets a guard at
   its head: if BhSdWriteFix.holdStallWatchdog() is true it returns false (not
   stalled). Needed because a chunk written past a file's current end still
   makes exFAT zero-fill the gap inside that one write(), which on a multi-GB
   pack file outlasts the 5 minutes while the card is writing flat out; the
   watchdog then cancelled the download (observed on device: "progressWatchdog
   event=failed"). Located by content: the param type is the class whose
   toString names "DownloadStallFence(", and the method compares a TimeMark's
   elapsedNow() against a Duration.
3. Copies the prebuilt libbhsdwritefix.so (argv[2]) into lib/arm64-v8a/.

The factory class is an R8 letter (6.3.2: .../steam_sdk/bridge/a), so it is found
by content: the one smali file that both names "steamkit_core" and calls
Native.load. Fails loudly if that is not exactly one file / one site.
"""
import re
import shutil
import sys
from pathlib import Path

INVOKE = "Lcom/xj/winemu/storage/BhSdWriteFix;->install()V"
HOLD = "Lcom/xj/winemu/storage/BhSdWriteFix;->holdStallWatchdog()Z"
MARK = "# BH: SD write fix"
HOLD_MARK = "# BH: SD stall-watchdog hold"

LOAD_RE = re.compile(
    r"(const-string (?P<reg>[vp]\d+), \"steamkit_core\"\n"
    r"(?:(?!\.end method).*\n)*?"
    r"[ \t]*invoke-static \{(?P=reg), [vp]\d+\}, "
    r"Lcom/sun/jna/Native;->load\(Ljava/lang/String;Ljava/lang/Class;\)Lcom/sun/jna/Library;\n"
    r"(?:[ \t]*\n|[ \t]*\.line \d+\n)*"
    r"[ \t]*move-result-object [vp]\d+\n)"
)


def patch_stall_watchdog(root: Path) -> bool:
    fences = [p for p in root.glob("smali*/**/*.smali")
              if '"DownloadStallFence(appId="' in p.read_text(encoding="utf-8", errors="replace")]
    if len(fences) != 1:
        print(f"ERROR: expected one DownloadStallFence class, found "
              f"{[str(p) for p in fences]}", file=sys.stderr)
        return False
    fence = "L" + fences[0].relative_to(root).as_posix().split("/", 1)[1][:-6] + ";"
    meth_re = re.compile(
        r"^\.method public final (\w+)\(" + re.escape(fence) + r"\)Z\n"
        r"(?P<body>(?:(?!\.end method).*\n)*?)\.end method", re.M)
    hits = []
    for p in root.glob("smali*/**/*.smali"):
        t = p.read_text(encoding="utf-8", errors="replace")
        if fence + ")Z" not in t:
            continue
        for m in meth_re.finditer(t):
            b = m.group("body")
            if ("Lkotlin/time/TimeMark;->elapsedNow" in b and
                    "Lkotlin/time/Duration;->compareTo" in b):
                hits.append((p, t, m))
    if len(hits) != 1:
        print(f"ERROR: expected one stall-watchdog method taking {fence}, found "
              f"{[(str(p), m.group(1)) for p, _, m in hits]}", file=sys.stderr)
        return False
    path, text, m = hits[0]
    if HOLD_MARK in m.group(0):
        print(f"Stall-watchdog hold already injected in {path.relative_to(root)}")
        return True
    loc = re.search(r"^[ \t]*\.locals (\d+)\n", m.group(0), re.M)
    if not loc or int(loc.group(1)) < 1:
        print("ERROR: stall-watchdog method has no free local register", file=sys.stderr)
        return False
    at = m.start() + loc.end()
    inject = (f"\n    {HOLD_MARK}: exFAT gap fill is progress, not a stall\n"
              f"    invoke-static {{}}, {HOLD}\n"
              f"    move-result v0\n"
              f"    if-eqz v0, :bh_sd_no_hold\n"
              f"    const/4 v0, 0x0\n"
              f"    return v0\n"
              f"    :bh_sd_no_hold\n")
    text = text[:at] + inject + text[at:]
    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write(text)
    print(f"Injected stall-watchdog hold into {path.relative_to(root)}->{m.group(1)}({fence})Z")
    return True


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: apply_sd_write_patches.py <apktool_out> <libbhsdwritefix.so>",
              file=sys.stderr)
        return 2
    root = Path(sys.argv[1])
    so = Path(sys.argv[2])
    if not so.is_file():
        print(f"ERROR: {so} not found (build native/bh_sd_write_fix.c first)",
              file=sys.stderr)
        return 1

    cands = []
    for p in sorted(root.glob("smali*/**/*.smali")):
        t = p.read_text(encoding="utf-8", errors="replace")
        if '"steamkit_core"' in t and "Lcom/sun/jna/Native;->load(" in t:
            cands.append((p, t))
    if len(cands) != 1:
        print(f"ERROR: expected exactly one Steam bridge factory, found "
              f"{[str(p) for p, _ in cands]}", file=sys.stderr)
        return 1
    path, text = cands[0]

    if MARK in text:
        print(f"SD write fix already injected in {path}")
    else:
        hits = list(LOAD_RE.finditer(text))
        if len(hits) != 1:
            print(f"ERROR: expected one Native.load(\"steamkit_core\") site in "
                  f"{path}, found {len(hits)}", file=sys.stderr)
            return 1
        m = hits[0]
        inject = (f"\n    {MARK}: stop exFAT zero-fill of every depot file\n"
                  f"    invoke-static {{}}, {INVOKE}\n")
        text = text[:m.end()] + inject + text[m.end():]
        with open(path, "w", encoding="utf-8", newline="") as f:
            f.write(text)
        print(f"Injected BhSdWriteFix.install() after Native.load in "
              f"{path.relative_to(root)}")

    if not patch_stall_watchdog(root):
        return 1

    dest = root / "lib" / "arm64-v8a" / "libbhsdwritefix.so"
    if not dest.parent.is_dir():
        print(f"ERROR: {dest.parent} missing - not an arm64 GameHub tree?",
              file=sys.stderr)
        return 1
    shutil.copyfile(so, dest)
    print(f"Copied {so.name} -> {dest.relative_to(root)} ({dest.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
