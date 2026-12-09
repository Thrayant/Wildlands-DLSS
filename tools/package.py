#!/usr/bin/env python3
"""Stage, manifest and verify the release payload - and say so when the three copies disagree.

    py -3 tools\\package.py stage    copy bin\\Release\\*.addon64 into dist\\release\\ and regenerate
                                     dist\\PACKAGE-MANIFEST.txt from what is actually there
    py -3 tools\\package.py verify   check every copy against every other; exit 1 on any mismatch
    py -3 tools\\package.py zip 1.2.0   stage + verify, then dist\\Wildlands-DLSS-1.2.0.zip (read back, sha256 beside it)
    py -3 tools\\package.py deploy   stage, then push the payload to the game folder, keeping one
                                     .rollback, PRESERVING the player's overlay settings, and
                                     forcing LogLevel=2 (below that, no counters are printed)

WHY THIS FILE EXISTS. On 2026-09-07 the three copies of this mod had drifted into three different
binaries - bin\\Release at WL-011 post-ini-rework, dist\\release at WL-011 PRE-ini-rework, and the
game folder still at WL-010 beside an ini two reworks old. Two different binaries carried the same
build marker, which is the one thing that marker exists to prevent, and PACKAGE-MANIFEST.txt still
described a payload that had not existed for a fortnight. Nothing was broken in-game and nothing
warned, because no single location can see the disagreement. See docs\\ROADMAP.md, current state.

So the marker is read OUT OF THE BINARY BEING HASHED, never out of build_info.h: a manifest that
names a build it did not hash is exactly the failure being guarded against.
"""

import hashlib
import io
import os
import re
import shutil
import sys
import datetime

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.join(REPO, "bin", "Release", "Wildlands-DLSS.addon64")
REL = os.path.join(REPO, "dist", "release")
MAN = os.path.join(REPO, "dist", "PACKAGE-MANIFEST.txt")
DIST_INI = os.path.join(REPO, "dist", "Wildlands-DLSS.ini")
GAME = r"D:\Games\Tom Clancy's Ghost Recon Wildlands"

# The shipping order is the install order, not alphabetical: the two files a user drops in first,
# then the configuration, then the payload DLL, then the paperwork.
PAYLOAD = [
    "dxgi.dll",
    "Wildlands-DLSS.addon64",
    "Wildlands-DLSS.ini",
    "ReShade.ini",
    "ReShadePreset.ini",
    "nvngx_dlss.dll",
    "README.txt",
    "THIRD-PARTY-LICENCES.txt",
]

# Text files edited in dist/ and copied into dist/release/ by stage (verify checks they match).
MASTERS = ["Wildlands-DLSS.ini", "README.txt", "THIRD-PARTY-LICENCES.txt", "ReShade.ini", "ReShadePreset.ini"]

# Deployed to the game folder; ReShade.ini and ReShadePreset.ini are the user's own once installed
# and are never overwritten by a redeploy.
DEPLOY = ["Wildlands-DLSS.addon64", "Wildlands-DLSS.ini", "dxgi.dll", "nvngx_dlss.dll"]

NOTES = """dxgi.dll             MUST NOT BE REBUILT. Byte-identical to the AC Origins and AC Odyssey
                     release copies - verified 2026-08-21, all three sha256 37665c98...
                     Antivirus clearance is tied to this exact hash.
nvngx_dlss.dll       NVIDIA DLSS 310.9.1, "rel" build. Shipped under the DLSS SDK licence;
                     see docs/LEGAL.md section 3 and THIRD-PARTY-LICENCES.txt.
Wildlands-DLSS.ini   1.2.0 (WL-025): [DLSS] = the panel's settings (Enabled, Preset, SharpnessPercent,
                     OptimalLodBias, LodBiasHundredths, ReflexMode); [Debug] = recovery switches
                     (LogLevel, Upscaling, DlssResetOnCut, AdaptiveExposure, ExposureCap,
                     JitterScaleFix, MoverMotionFix, ReflexSleepPlacement). Shipping values: Preset=11,
                     SharpnessPercent=0, OptimalLodBias=1, ReflexMode=0, LogLevel=0, every fix on.
                     Earlier files are archived at docs/ini-history/.

Do NOT ship: Wildlands-DLSS.log, ReShade.log, *.cso, *.rollback, *.crash.log, *.pre-rework*.ini."""

fails = []


def ok(label, passed, detail=""):
    print(("  PASS  " if passed else "  FAIL  ") + label + ("   " + detail if detail else ""))
    if not passed:
        fails.append(label)
    return passed


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def markers(path):
    """Every distinct WL-nnn string in a binary. More than one means stale objects were linked in
    and the build marker no longer identifies the build - which is worse than a wrong marker,
    because a log line could then honestly name either."""
    return sorted(set(m.decode() for m in re.findall(rb"WL-\d{3}", open(path, "rb").read())))


def one_marker(path, label):
    m = markers(path)
    if len(m) != 1:
        print("  FAIL  %s carries %d build markers: %s" % (label, len(m), m))
        fails.append(label + " marker")
        return None
    return m[0]


def group(n):
    return "{:,}".format(n).replace(",", " ")


def write_manifest():
    build = one_marker(os.path.join(REL, "Wildlands-DLSS.addon64"), "payload addon64")
    if build is None:
        sys.exit("refusing to write a manifest for a binary whose build is ambiguous")

    rows, total = [], 0
    for name in PAYLOAD:
        p = os.path.join(REL, name)
        size = os.path.getsize(p)
        total += size
        rows.append((name, size, sha256(p)))

    lines = ["PACKAGE MANIFEST - dist/release/", "=" * 80, "",
             "Generated %s from the actual payload. Regenerate after ANY change to dist/release/."
             % datetime.date.today().strftime("%Y-%m-%d"),
             "Build in the add-on: %s   (read out of the binary below, not out of build_info.h)" % build,
             "", "%-30s%12s  sha256" % ("file", "bytes"), "-" * 80]
    lines += ["%-30s%12s  %s" % (n, group(s), h) for n, s, h in rows]
    lines += ["-" * 80, "%-30s%12s" % ("TOTAL (uncompressed)", group(total)), "",
              "Payload is exactly the %d expected files. Nothing extra, nothing missing." % len(PAYLOAD),
              "", "NOTES", "-----", NOTES, ""]

    with io.open(MAN, "w", encoding="utf-8", newline="\r\n") as f:
        f.write("\n".join(lines))
    print("  manifest regenerated: %s, %d files, %s bytes" % (build, len(rows), group(total)))
    return build


def stage():
    print("STAGE")
    if not os.path.exists(BIN):
        sys.exit("no build at %s - run MSBuild first" % BIN)

    # Anything in dist/release/ that is not payload would ship. The archive copy of a superseded
    # ini belongs in docs/ini-history/, and two of them had been left here.
    for name in sorted(os.listdir(REL)):
        if name not in PAYLOAD:
            os.remove(os.path.join(REL, name))
            print("  removed non-payload file: %s" % name)

    shutil.copy2(BIN, os.path.join(REL, "Wildlands-DLSS.addon64"))
    print("  addon64 staged from bin/Release")

    # The dist/ files are the edited masters; dist/release/ holds copies of them, never the other way
    # round, or an edit made in the payload would survive one stage and vanish at the next. 1.2.0: this
    # copied only the ini, so an edited README.txt never reached the payload (caught before upload).
    for name in MASTERS:
        src = os.path.join(REPO, "dist", name)
        if os.path.exists(src):
            shutil.copy2(src, os.path.join(REL, name))

    missing = [n for n in PAYLOAD if not os.path.exists(os.path.join(REL, n))]
    if missing:
        sys.exit("payload incomplete, missing: %s" % missing)
    return write_manifest()


def deploy():
    print("\nDEPLOY -> %s" % GAME)
    if not os.path.isdir(GAME):
        sys.exit("game folder not found: %s" % GAME)

    live = os.path.join(GAME, "Wildlands-DLSS.addon64")
    if os.path.exists(live):
        # Exactly one rollback, and it is the build that was live until this moment - the last one
        # the user actually ran, which is the only thing worth rolling back to.
        #
        # Not when the live build IS the one being deployed, though: a redeploy that only changes
        # the ini would otherwise overwrite a useful rollback with a copy of the current build,
        # quietly leaving no way back. Keep the older one.
        if sha256(live) == sha256(os.path.join(REL, "Wildlands-DLSS.addon64")):
            print("  rollback untouched: the live binary is already this build (%s)"
                  % (markers(live + ".rollback") if os.path.exists(live + ".rollback") else "none"))
        else:
            shutil.copy2(live, live + ".rollback")
            print("  rollback kept: %s" % (markers(live + ".rollback"),))

    # 🔴 THE PLAYER'S OWN SETTINGS SURVIVE A DEPLOY.
    #
    # Deploying used to copy the shipping ini straight over the installed one, so every build
    # silently reset every control the user had touched in the overlay back to its shipping
    # default. ReflexMode is the one that showed up - set it, play, and it is Off again next
    # session - but Preset, Sharpness, Upscaling and Enabled were all being reset the same way.
    # The mod's own config::save() was working perfectly the whole time; the tooling was undoing
    # it between runs, which is the worst place for it because the user is testing THIS mod and
    # would reasonably conclude the mod cannot remember anything.
    #
    # LogLevel is deliberately NOT preserved - runs need it forced, and it is set below.
    keep = {}
    live_ini = os.path.join(GAME, "Wildlands-DLSS.ini")
    if os.path.exists(live_ini):
        for line in io.open(live_ini, encoding="utf-8"):
            line = line.strip()
            if not line or line.startswith((";", "#", "[")) or "=" not in line:
                continue
            k, v = line.split("=", 1)
            if k.strip() not in ("LogLevel",):
                keep[k.strip()] = v.strip()

    for name in DEPLOY:
        src = os.path.join(REL, name)
        dst = os.path.join(GAME, name)
        if os.path.exists(dst) and os.path.getsize(dst) == os.path.getsize(src) \
                and sha256(dst) == sha256(src):
            continue
        shutil.copy2(src, dst)
        print("  deployed %s" % name)

    if keep:
        text = io.open(live_ini, encoding="utf-8").read()
        changed = []
        for k, v in keep.items():
            # Only re-apply keys the SHIPPING ini still carries. A key retired between builds must
            # not be resurrected out of an installed file - that is how a stale key survives a
            # rework, and this project has already paid for one of those.
            pat = re.compile(r"^(%s)=(.*)$" % re.escape(k), re.M)
            m = pat.search(text)
            if m is None:
                print("  ini: dropped retired key %s=%s" % (k, v))
                continue
            if m.group(2) != v:
                text = pat.sub("%s=%s" % (k, v), text, count=1)
                changed.append("%s=%s (shipping default %s)" % (k, v, m.group(2)))
        if changed:
            io.open(live_ini, "w", encoding="utf-8", newline="\n").write(text)
            print("  ini: kept the player's settings - %s" % ", ".join(changed))

    # The shipping ini is quiet; a build nobody can read a log from is not worth running.
    #
    # 🔴 LEVEL 2, NOT 1. The PERIODIC INTERVAL REPORT is gated on `log_level() >= 2` in
    # interception.cpp, and that report is where every counter this project reasons from lives:
    # captured/evaluated/delivered, evaluate ok/failed, the jitter own-vs-fallback split, the
    # chain/hdr/renodx lines, the cb churn profile. Level 1 prints the startup block and the
    # one-shot lines and NOTHING ELSE - which looks exactly like a working log until you go
    # looking for a number. Deploying at 1 cost runs 2, 3 and 4 their entire interval data.
    ini = os.path.join(GAME, "Wildlands-DLSS.ini")
    text = io.open(ini, encoding="utf-8").read()
    if "\nLogLevel=0" in text:
        io.open(ini, "w", encoding="utf-8", newline="\n").write(text.replace("\nLogLevel=0", "\nLogLevel=2", 1))
        print("  deployed ini forced to LogLevel=2 for the run (2 = intervals; 1 prints no counters)")

    # 🔴 ARCHIVE, NEVER DELETE. A run's log is the only record of what the game did, and deleting
    # it on the next deploy destroyed run 6's counters before its gameplay churn lines had been
    # read - the third time this script has thrown away information it had no business owning.
    # The build must still start from an empty log (a stale one reads as the new run's), so the
    # old one moves aside rather than going away.
    runs = os.path.join(REPO, "docs", "runs")
    os.makedirs(runs, exist_ok=True)
    for stale in ("Wildlands-DLSS.log", "ReShade.log"):
        p = os.path.join(GAME, stale)
        if not os.path.exists(p):
            continue
        build = "unknown"
        try:
            first = io.open(p, encoding="utf-8", errors="replace").readline()
            m = re.search(r"WL-\d{3}", first)
            if m:
                build = m.group(0)
        except Exception:
            pass
        stamp = datetime.datetime.fromtimestamp(os.path.getmtime(p)).strftime("%Y%m%d-%H%M%S")
        dest = os.path.join(runs, "%s.%s.%s" % (os.path.splitext(stale)[0], build, stamp) + ".log")
        shutil.move(p, dest)
        print("  archived %s -> docs/runs/%s" % (stale, os.path.basename(dest)))


def verify():
    for name in MASTERS:
        src = os.path.join(REPO, "dist", name)
        if os.path.exists(src):
            ok("dist/%s matches its payload copy" % name, sha256(src) == sha256(os.path.join(REL, name)))
    print("\nVERIFY")
    if not os.path.exists(MAN):
        sys.exit("no manifest at %s" % MAN)
    man = io.open(MAN, encoding="utf-8").read()

    build = one_marker(os.path.join(REL, "Wildlands-DLSS.addon64"), "dist/release addon64")
    if build:
        ok("manifest names the payload's own build (%s)" % build,
           ("Build in the add-on: %s" % build) in man)

    hdr = io.open(os.path.join(REPO, "src", "build_info.h"), encoding="utf-8").read()
    declared = re.search(r'DLSSDX11_BUILD\s+"(WL-\d{3})"', hdr).group(1)
    ok("build_info.h (%s) agrees with the payload" % declared, declared == build)

    if os.path.exists(BIN):
        ok("bin/Release is the same binary as the payload",
           sha256(BIN) == sha256(os.path.join(REL, "Wildlands-DLSS.addon64")),
           "an older staged copy is exactly how WL-011 came to mean two things")

    rows = re.findall(r"^(\S+)\s+([\d ]+)\s+([0-9a-f]{64})$", man, re.M)
    ok("manifest lists %d files" % len(PAYLOAD), len(rows) == len(PAYLOAD), "found %d" % len(rows))
    for name, size, digest in rows:
        p = os.path.join(REL, name)
        if not ok("%-28s present" % name, os.path.exists(p)):
            continue
        ok("%-28s size + sha256" % name,
           os.path.getsize(p) == int(size.replace(" ", "")) and sha256(p) == digest)
    ok("payload has nothing extra", set(os.listdir(REL)) == set(PAYLOAD),
       "extra: %s" % sorted(set(os.listdir(REL)) - set(PAYLOAD)))

    live = os.path.join(GAME, "Wildlands-DLSS.addon64")
    if not os.path.exists(live):
        print("  SKIP  game folder has no add-on installed")
        return
    ok("deployed addon64 is the shipped one",
       sha256(live) == sha256(os.path.join(REL, "Wildlands-DLSS.addon64")))
    ship = io.open(os.path.join(REL, "Wildlands-DLSS.ini"), encoding="utf-8").read().splitlines()
    dep = io.open(os.path.join(GAME, "Wildlands-DLSS.ini"), encoding="utf-8").read().splitlines()
    diff = [(a, b) for a, b in zip(ship, dep) if a != b]
    # Same KEYS, not same values: the player's overlay choices are preserved across a deploy and
    # LogLevel is forced, so a value difference is expected and a key difference is a packaging bug.
    ok("deployed ini has exactly the shipped key set",
       len(ship) == len(dep)
       and all(a.split("=")[0] == b.split("=")[0] for a, b in diff),
       "diff: %s" % diff)
    ok("deployed ini is at LogLevel=2 (interval reports on)",
       any(l.strip() == "LogLevel=2" for l in dep),
       "level 1 prints no counters at all")
    if diff:
        print("        (player settings kept: %s)" % ", ".join(b for _, b in diff))
    # At most one: a first deploy into a folder that never held the add-on has nothing to roll
    # back to, and that is not a packaging fault.
    ok("at most one .rollback in the game folder",
       len([f for f in os.listdir(GAME) if f.endswith(".rollback")]) <= 1)


def make_zip(version):
    """dist/Wildlands-DLSS-<version>.zip from dist/release: exactly PAYLOAD, flat, deflated; then read back
    and compared byte for byte with the staged files, and its sha256 written beside it."""
    import zipfile
    print("\nZIP %s" % version)
    path = os.path.join(REPO, "dist", "Wildlands-DLSS-%s.zip" % version)
    if os.path.exists(path):
        os.remove(path)
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for name in PAYLOAD:
            z.write(os.path.join(REL, name), name)
    with zipfile.ZipFile(path) as z:
        names = z.namelist()
        ok("zip holds exactly the payload", sorted(names) == sorted(PAYLOAD), str(names))
        for name in PAYLOAD:
            ok("zip %-26s identical to dist/release" % name,
               z.read(name) == open(os.path.join(REL, name), "rb").read())
    digest = sha256(path)
    with io.open(path + ".sha256.txt", "w", encoding="utf-8", newline="\r\n") as f:
        f.write("%s  %s\n" % (digest, os.path.basename(path)))
    print("  %s  %s bytes  sha256 %s" % (os.path.basename(path), group(os.path.getsize(path)), digest))


if __name__ == "__main__":
    cmd = sys.argv[1] if len(sys.argv) > 1 else "verify"
    if cmd == "stage":
        stage()
        verify()
    elif cmd == "deploy":
        stage()
        deploy()
        verify()
    elif cmd == "verify":
        verify()
    elif cmd == "zip":
        if len(sys.argv) < 3:
            sys.exit("usage: package.py zip <version>")
        stage()
        verify()
        if not fails:
            make_zip(sys.argv[2])
    else:
        sys.exit(__doc__)

    print()
    print("ALL CHECKS PASS" if not fails else "FAILURES (%d): %s" % (len(fails), "; ".join(fails)))
    sys.exit(1 if fails else 0)
