# Wildlands DLSS — a DLSS + Reflex mod for Tom Clancy's Ghost Recon Wildlands

This file is the standing brief and the entry point. It loads automatically every session.

**For where the project actually is right now, read `docs/ROADMAP.md` — its "Current state" block
at the top is the single source of truth for build number, phase and next action.**

| you need | read |
|---|---|
| what phase we're in, what the last run proved, what to do next | `docs/ROADMAP.md` |
| why the design is the way it is, and the Wildlands recon | `docs/ARCHITECTURE.md` |
| what may and may not be reused or shipped | `docs/LEGAL.md` |
| how the ReShade fork is built and what must never change in it | `reshade-fork/README.md` |
| switching the game folder between the analyzer and this mod | `tools/grw-stack.ps1` |
| **the game's own shader bytecode, by hash, offline** | **`tools/extract-shaders.py`** |
| **staging, deploying and proving the three copies agree** | **`tools/package.py stage\|deploy\|verify`** |

## What this project is

A **port of `AC Odyssey DLSS` (build `ODY-006`) to Ghost Recon Wildlands**, which is in turn a port
of `AC Origins DLSS`. Same host, same design, same phases. `C:\Claude\AC Odyssey DLSS` and
`C:\Claude\AC Origins DLSS` are the references and are **read-only** from here.

It replaces the game's TAA resolve with DLSS Super Resolution on **native D3D11**, and injects
**NVIDIA Reflex** through NvAPI. It ships as two files — our own minimal-GUI **ReShade 6.8.0** build
as `dxgi.dll`, plus `Wildlands-DLSS.addon64` — and deliberately depends on none of: Luma Framework,
DXVK, FSR frame generation, or a frame-limiter add-on.

**Target:** `D:\Games\Tom Clancy's Ghost Recon Wildlands\GRW.exe`.

## ⚠ THE ONE THING THAT MAKES THIS PORT DIFFERENT

**Wildlands is a different engine generation from the two Assassin's Creed titles, and it does not
tell you when you get that wrong.** Eight inherited facts are false here and seven of them fail in
complete silence — no crash, no warning, no log line. They are tabulated in `docs/ROADMAP.md`
("The eight things this port got wrong for free") and argued in `docs/ARCHITECTURE.md` §2.

The operative rule, which is the skill's own and which this project has already paid for once:

> **When you port a constant, port the METHOD that produced it, not the number.**

Here that is unusually cheap, and it is the single most useful thing to know about this game:

> ### 🔴 Wildlands ships its entire shader set as plain DXBC in `shadercontainer_engine_win64_f.dll`
>
> 1932 uncompressed blobs, each addressable by exactly the CRC-32 the analyzer trace reports and
> this add-on matches on. `tools/extract-shaders.py 0xB7909055` + `fxc /dumpbin /Fc` gets you the
> disassembly in about a second, offline, with no test run. **The whole of Phase 0 was closed this
> way before a line of Wildlands-specific code existed.** Do not guess at anything a shader could
> tell you.
>
> ⚠ **But know where the bytecode stops.** Six of the eight were caught this way; the other two
> were not, and could not be. The game fills its anti-aliasing constant buffer with
> `UpdateSubresource` rather than `Map`/`Unmap`, so the inherited jitter shadow never fired and DLSS
> ran an entire session on a constant `(0,0)` — looking, to the eye, like a success.
> **Which CPU-side API wrote a buffer is not a property of any shader.** Disassembly settles what
> the GPU reads; only an instrumented run settles how the CPU put it there.
>
> The same boundary caught a second thing, so treat it as a category rather than an anecdote:
> **the game's jitter is a symmetric 2-phase diagonal (±0.25, ±0.25) - the D3D 2x MSAA pair -
> and the disassembly settles what the GAME means by that field while saying nothing about what
> NVIDIA's DLL means by `InJitterOffsetX/Y`.** A live 5-way sweep settled it in one run where
> separate builds would have cost four, and the answer was that **all four sign conventions are
> indistinguishable** - which is the finding, not a failed test. Two positions on one diagonal
> give DLSS almost nothing to reconstruct from, so on this game it is a temporal antialiaser
> rather than an upscaler-grade reconstructor. **Anything on the far side of a binary you cannot
> read is measured, never argued.**

## Hard constraints — do not violate these

1. **No Luma source, ever.** Luma Framework is Custom MIT (© Filippo Tarpini). Techniques, API
   knowledge and hard-won facts are free to reuse; specific source code is not. The **Luma Graphics
   Analyzer** at `C:\Claude\Luma-Graphics-Analyzer` is internal tooling built on Luma's source —
   use it to *look at* the game, never to copy code out of.
2. **Native D3D11 only.** No Vulkan interop, no DXVK, no `vulkan-1` shim. NGX's **D3D11** backend.
3. **Must coexist with other ReShade add-ons.** The fork keeps `RESHADE_ADDON=2`.
4. **Fail toward vanilla, never toward broken.** Every gate is a positive identification; when it
   misses, the game renders its own TAA frame as if the mod were not installed.
5. **Never issue a GPU→CPU sync on the render thread.** No `Map(READ)`, no staging readback.

## Project rules

The global rules in `~/.claude/CLAUDE.md` apply — Thrayant directs and tests; you decide, build,
deploy and commit, and push per the global rule 1 (when work is meant to go out; never force-push main). What this project adds:

- **You cannot run the game, and compiling is not verification.** Every behavioural claim comes
  from a log line, a trace, a disassembly, or Thrayant's own report.
- **Ground truth has a hierarchy:** shader disassembly/reflection > captured traces > logs > user
  reports > intuition about what engines usually do. On this game the top of it is free — see above.
- **A diagnostic that can report a value it never measured is worse than none.** Log liveness or a
  generation counter alongside any value, and make every probe state its own null.
- **Deploy with `py -3 tools\package.py deploy`, not hand copies** — it stages, manifests, deploys
  and proves all three copies (`bin\Release`, `dist\release`, the game folder) agree. The `.addon64`
  and its `.ini` go together, with exactly one `.rollback` copy.
- **"Committed" is not "shipped", and neither one is "run".** A two-week drift once left two
  different binaries both claiming `WL-011`; run `tools\package.py verify` before believing any of
  them. A commit that reaches into this repo from a session testing something else owes it a build,
  a deploy and a marker bump, or owes `docs/ROADMAP.md` a line saying it did not.
- **Bump `DLSSDX11_BUILD` in `src/build_info.h` for every build Thrayant runs.** If the log's first
  line does not name the build you just made, fix the deploy before reading anything else.
- **Never delete diagnostics and change behaviour in the same commit. On anything already working,
  the default is don't touch it.**
- New knowledge goes in this repo's `docs/`: `ARCHITECTURE.md` for decisions and recon, `ROADMAP.md`
  for phase state and run results.

## Toolchain (verified on this machine)

- MSBuild: `C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\MSBuild.exe`
  — **run it through the PowerShell tool**; Git Bash mangles `/p:` arguments into paths.
- Build: `MSBuild build\Wildlands-DLSS.vcxproj /p:Configuration=Release /p:Platform=x64
  /p:DlssSdkDir="C:\Claude\dlss-sdk"` → `bin\Release\Wildlands-DLSS.addon64`.
- The ReShade fork: `reshade-fork\build.ps1` → `dxgi.dll`. Build the **`.sln`**, not the vcxproj,
  and the platform is called **`64-bit`** — both traps cost a build each. The resulting binary is
  identical in function to the two Assassin's Creed ones; any of them can be shipped.
- `fxc.exe`: `C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe`
  — **also run it through PowerShell**; Git Bash turns `/dumpbin` into a path.
- **DLSS SDK: `C:\Claude\dlss-sdk`** — headers in `include\`, static libs in
  `lib\Windows_x86_64\x64\` (`nvsdk_ngx_s.lib` for our static-CRT build).
- Python is `py -3`, not `python`.
- Game folder: `D:\Games\Tom Clancy's Ghost Recon Wildlands`
- Game settings: `%USERPROFILE%\Documents\My Games\Ghost Recon Wildlands\GRW.ini`
  (`AntiAliasingMode` must be the temporal option; `Supersampling` is the render scale)
- The recon trace: `recon\TraceDump_2026-08-18_03-38-04.jsonl` — moved out of the game folder
  2026-08-21. Gitignored (21 MB of Ubisoft-derived capture), so it lives on this machine only:
  the FACTS taken from it are in `docs/ARCHITECTURE.md`, which is what survives a reclone.
