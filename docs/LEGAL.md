# Legal — what may be reused, and what must ship with it

Same position as `AC Origins DLSS`, because the same components are involved. That project's
`docs/LEGAL.md` carries the full reasoning and the evidence; this is the operative summary plus the
two things that are specific to Wildlands.

## 1. Luma Framework — off limits as source, free as knowledge

Luma Framework is **Custom MIT, © Filippo Tarpini**. Copying its files would require carrying its
copyright notice, which defeats publishing this as original work.

> **Techniques, API knowledge and hard-won facts are free to reuse. Specific source code is not.**

This applies to the **Luma Graphics Analyzer** (`C:\Claude\Luma-Graphics-Analyzer`) too, and the
distinction is sharper there because it is convenient to read. It is a pruned fork of Luma carrying
Luma's source wholesale, kept as **internal tooling only**. Use it to *look at the game* — trace
dumps, shader dumps, resource inspection. Its output (hashes, slot numbers, formats, resource
lineage) is fact about Ubisoft's renderer and is ours to record and act on. Its **code** is not ours
to copy, and nothing from it is in this binary.

## 2. The game's own bytecode — and this game hands you all of it

Two routes into Ubisoft's compiled shaders here, and they are the same category of thing:

- `[Debug] DumpShaders=1` writes each matched shader to disk at runtime.
- `tools/extract-shaders.py` pulls any shader out of `shadercontainer_engine_win64_f.dll` offline,
  because Wildlands stores its whole shader set there as plain DXBC (`docs/ARCHITECTURE.md` §1a).
  This is how the entire recon was done.

Both are **read locally for interoperability recon** — the same category as the hashes and the slot
mapping, and the reason this mod can replace a pass at all. Neither output is **ever redistributed**.
`*.cso`, `*.asm` and the whole of `recon/` are gitignored so a dump cannot be committed by accident,
and `DumpShaders` ships off.

A disassembly is a *derived form* of Ubisoft's shader; committing one would be redistributing it.
The FACTS read out of it — register assignments, field offsets, the motion-vector convention, the
depth ordering — are fact about how the renderer works, are ours to record and act on, and live in
`docs/ARCHITECTURE.md` and `src/shaders/mv_compose.hlsl`.

## 2a. Easy Anti-Cheat

The game folder carries EasyAntiCheat. Wildlands only arms it for its online modes; this is a
graphics add-on for single-player, and the mod page must say so plainly alongside the standard
advice not to run mods in multiplayer. Nothing in this repository touches, bypasses, or interacts
with EAC in any way.

## 3. What must ship alongside the binaries

| component | licence | obligation |
|---|---|---|
| **ReShade** (our `dxgi.dll` is a modified build) | BSD-3-Clause, © 2014 Patrick Mours | reproduce the copyright notice and disclaimer; **the mod page must state that the bundled `dxgi.dll` is a modified ReShade**; clause 3 forbids using the author's name to promote this mod |
| **ReShade add-on SDK** (`external/reshade/`) | BSD-3-Clause OR MIT | notice |
| **crc32_hash.hpp** | Gary S. Brown, 1986 — "use without restriction" | none; credited anyway |
| **NVIDIA DLSS / NGX** (`nvngx_dlss.dll`, the static libs) | NVIDIA's own terms — get the SDK from https://github.com/NVIDIA/DLSS and accept them | not redistributed by this repo; read NVIDIA's terms before bundling the runtime in a release archive |
| **NVIDIA Reflex via NvAPI** | resolved at runtime out of the driver's own `nvapi64.dll` | nothing vendored, nothing to ship |
| **RCAS** (`src/shaders/rcas.hlsl`) | algorithm from AMD's published FidelityFX FSR1/FSR3 description, MIT | implemented from the description rather than copied; AMD credited because attribution is cheap and being wrong about it on a mod page is not |
| **ImGui** (`external/imgui/`, headers only, resolved through ReShade) | MIT | notice |

`dist/THIRD-PARTY-LICENCES.txt` is the file that discharges these and is **mandatory**, not a
polish item.

## 4. The mod itself

Every line of `src/` is the author's own, ported from the author's own Assassin's Creed Odyssey
mod, itself ported from the author's own Assassin's Creed Origins mod. It is published as original
work, with the ReShade asterisk in §3 stated plainly.
