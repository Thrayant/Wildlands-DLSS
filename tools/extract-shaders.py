#!/usr/bin/env python3
"""Pull the game's own shader bytecode out of shadercontainer_engine_win64_f.dll, by hash.

WHY THIS EXISTS, AND WHY IT IS THE MOST USEFUL FILE IN THIS FOLDER
------------------------------------------------------------------
The `dlss-modding` skill puts shader DISASSEMBLY at the top of the ground-truth hierarchy, above
captured traces, above logs, above intuition. Getting there normally costs a test run: the add-on
has to match a shader by hash at pipeline-creation time, write its DXBC blob to disk, and the user
has to launch the game and play until the pass fires. Both sibling projects paid that price, and
the Odyssey port's only real bug was a constant carried across from Origins *without* being
re-derived from the bytecode.

Ghost Recon Wildlands does not require the run. It ships its entire shader set as PLAIN,
UNCOMPRESSED DXBC blobs inside `shadercontainer_engine_win64_f.dll` (7.2 MB, 1932 of them), and
the CRC-32 of each blob is exactly the identity the Luma Graphics Analyzer's trace reports and
exactly the identity this add-on matches on. So a trace names a pass, and this script hands you
that pass's bytecode, offline, in about a second.

That is what let the whole of Phase 0 - hashes, register assignments, the jitter's byte offset, the
motion-vector convention and sign, the depth ordering, and the fact that the TAA writes both its
render targets identically - be established before a single line of Wildlands-specific code ran.

USAGE
-----
    py -3 tools\\extract-shaders.py 0xB7909055 0x4671BB12 ...
    py -3 tools\\extract-shaders.py --all-matching        (dumps every blob, by hash)

Then disassemble, which is where the answers actually are:

    "C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.26100.0\\x64\\fxc.exe" ^
        /nologo /dumpbin recon\\shader_B7909055.cso /Fc recon\\shader_B7909055.asm

LEGAL
-----
The bytecode is Ubisoft's. It is read locally for interoperability recon - the same thing the
hashes and the register map already are - and is never redistributed. `recon/` is gitignored for
exactly that reason; what belongs in this repository is the FACTS taken from it, in docs/ and in
src/shaders/mv_compose.hlsl. See docs/LEGAL.md.
"""

import os
import re
import struct
import sys
import zlib

DEFAULT_DLL = r"D:\Games\Tom Clancy's Ghost Recon Wildlands\shadercontainer_engine_win64_f.dll"
OUT_DIR = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "recon")


def blobs(data):
    """Yield (offset, size, crc32) for every plausible DXBC container in `data`.

    A DXBC header is: 'DXBC' | 16-byte digest | uint32 version | uint32 totalSize | uint32 chunks.
    The size field at +24 is what makes an exact extraction possible - and an exact extraction is
    what makes the CRC-32 match the one the runtime computes over the same buffer. A byte too many
    or too few and every hash is wrong, with nothing to say so.
    """
    for m in re.finditer(b"DXBC", data):
        off = m.start()
        if off + 32 > len(data):
            continue
        total = struct.unpack_from("<I", data, off + 24)[0]
        chunks = struct.unpack_from("<I", data, off + 28)[0]
        # Sanity, so a random occurrence of the four bytes inside some other data cannot produce a
        # multi-megabyte "shader" or a zero-chunk one.
        if total < 32 or total > 4_000_000 or off + total > len(data):
            continue
        if chunks == 0 or chunks > 32:
            continue
        yield off, total, zlib.crc32(data[off:off + total]) & 0xFFFFFFFF


def main(argv):
    dll = DEFAULT_DLL
    wanted = set()
    dump_all = False

    for arg in argv[1:]:
        if arg == "--all-matching":
            dump_all = True
        elif arg.lower().endswith(".dll"):
            dll = arg
        else:
            wanted.add(int(arg, 16) if arg.lower().startswith("0x") else int(arg, 16))

    if not os.path.isfile(dll):
        print("not found: %s" % dll)
        print("pass the path to shadercontainer_engine_win64_f.dll as an argument")
        return 1

    with open(dll, "rb") as f:
        data = f.read()

    os.makedirs(OUT_DIR, exist_ok=True)

    seen = 0
    written = 0
    for off, total, crc in blobs(data):
        seen += 1
        if not dump_all and crc not in wanted:
            continue
        path = os.path.join(OUT_DIR, "shader_%08X.cso" % crc)
        with open(path, "wb") as out:
            out.write(data[off:off + total])
        written += 1
        print("0x%08X  offset %-9d  %-7d bytes  ->  %s" % (crc, off, total, path))

    print("\n%d DXBC blobs in %s; %d written to %s" % (seen, os.path.basename(dll), written, OUT_DIR))

    missing = wanted - {crc for _, _, crc in blobs(data)}
    if missing:
        # A miss is information, not a failure: it means the hash came from somewhere else, or the
        # game has been patched since the trace. Say so rather than exiting quietly.
        print("\nNOT FOUND: " + ", ".join("0x%08X" % h for h in sorted(missing)))
        print("Either the hash is not this install's, or that shader lives outside this container.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
