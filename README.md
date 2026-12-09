# Wildlands-DLSS

**NVIDIA DLSS Super Resolution for Tom Clancy's Ghost Recon Wildlands**, as a ReShade add-on for
native Direct3D 11. It replaces the game's temporal anti-aliasing resolve with DLSS, and adds RCAS
sharpening, an automatic texture LOD bias and NVIDIA Reflex.

**Status: 1.2.0.** DLAA at your native resolution and true DLSS upscaling below it, plus RCAS
sharpening, a texture LOD bias (automatic or set by hand) and Reflex. 1.2.0's image fixes are listed
[below](#what-120-fixed).

Measured on an RTX 3090 at 3440x1440, preset K, in one session: **60 fps at 100% and 79 fps at 50%**,
with DLSS reconstructing the 50% frame to full resolution. The 50% figure was recorded in a *busier*
spot than the 100% one, so it understates the gap rather than flattering it.

One thing about this game is worth knowing up front: **its anti-aliasing moves the camera between
just two sub-pixel positions on one diagonal.** DLSS is designed around a much longer sequence of
positions - that is how it recovers detail - so on Wildlands it has very little extra information to
work with and behaves as a very good temporal anti-aliaser rather than as a reconstructor. That is a
property of the game, not of the mod.

**True upscaling works.** Lower the game's own **Resolution Scale** and the mod reconstructs the
frame at your screen resolution instead of letting the game stretch it. It works by taking over the one three-instruction draw that does that stretch,
which was identified from the game's own bytecode rather than guessed at. The HUD is drawn after
that pass and is never touched. If anything looks wrong, `[Debug] Upscaling=0` in the ini gives the
game its own scaling back. See `docs/ROADMAP.md` Phase 4 and `docs/ARCHITECTURE.md` §2m.

It depends on no other framework. A single `.addon64` that loads into any ReShade 6.8.0+ install
and coexists with other add-ons.

This is a port of my Assassin's Creed Odyssey DLSS mod, which is itself a port of the Origins one.
The first commit in this repository is the Odyssey tree verbatim, so `git diff` against it is an
exact statement of what a port to a *different generation* of the same engine family costs — and
that turned out to be a great deal more than the Origins→Odyssey port did.

**Single-player only.** The game ships with EasyAntiCheat for its online modes. Nothing here touches
it, but no graphics mod belongs in a multiplayer session.

## Download

**→ [Get the complete build on Nexus Mods](https://www.nexusmods.com/ghostreconwildlands/mods/119)**, or the
same archive from this repository's [Releases](https://github.com/Thrayant/Wildlands-DLSS/releases).

That archive has everything you need and an install guide (`README.txt` inside it). **This repository is
the source code** — you only need it if you want to read, modify or build the add-on yourself.

Requires an NVIDIA RTX graphics card.

## Written by AI

**Every line of code here was written by AI** — Claude, by Anthropic, over a series of sessions.

I set the priorities, ran every in-game test and decided what was good enough. The AI made the
technical decisions and wrote all of the C++ and HLSL. It is stated up front because it is material
if you are going to read, fork or trust this code.

It was not written blind. The AI could not run the game, so nothing was accepted on the strength of
"it compiles" — every behavioural claim behind this code came from a log line, a shader
disassembly, or a measured run in game.

---

## The thing worth knowing about this game

> ### Wildlands ships its entire shader set as plain DXBC
>
> `shadercontainer_engine_win64_f.dll` in the game folder holds **1932 uncompressed DXBC blobs**,
> each addressable by exactly the CRC-32 that a ReShade add-on computes over the same buffer
> (`utils/crc32_hash.hpp`, polynomial `0xEDB88320` — zlib's `crc32`).
>
> So `tools/extract-shaders.py 0xB7909055` plus `fxc /dumpbin /Fc` gets you the game's own
> disassembly in about a second, offline, with no test run. **The entire reconnaissance phase of
> this project was done that way** — shader hashes, register assignments, the sub-pixel jitter's
> byte offset, the motion-vector convention and sign, the depth ordering — before a line of
> Wildlands-specific code existed.
>
> On the two Assassin's Creed ports, every one of those facts cost a build and an in-game test run.

## How it works

DLSS replaces a game's temporal anti-aliasing pass, so it needs everything that pass consumes. On
this game the shape is unusually direct, because **the TAA runs on the immediate context**:

```
  immediate context, at the game's own TAA draw
  ─────────────────────────────────────────────
  identify by shader hash  (0xB7909055)
  read the jitter out of the shadowed constant buffer
  snapshot the colour
  compose motion vectors + write the depth   (one compute dispatch, see below)
  NGX evaluate
  RCAS sharpen
  deliver into BOTH of the render targets the draw had bound
  skip the game's draw
```

No pending queue, no command-list identity chain, no ready latch — all of which the Assassin's
Creed versions need, because there the TAA is recorded on a *deferred* context and NGX's D3D11
evaluate cannot be recorded into one. That machinery is still present here as a fallback path, and
it is expected never to run.

### Eight things a naive port gets wrong, seven of them silently

This is the useful part if you are adapting a mod between two games on the same engine family.

| inherited from the AC mods | what Wildlands actually does |
|---|---|
| the one-capture-per-frame latch is a `bool`, released by deferred-context events | the TAA is on the **immediate** context, so it would latch on frame one — picture frozen, HUD still moving |
| NGX output is `R8G8B8A8_UNORM` | the target is `R10G10B10A2_UNORM`, and `CopyResource` across that is a **silent no-op** — perfect counters, nothing on screen |
| `InMVScaleX = -renderWidth` | this TAA fetches history at `uv + mv`, not `uv - mv`. Every vector points backwards |
| the velocity texture is the motion-vector buffer | it covers **moving objects only**; static geometry and sky are reprojected from depth *inside* the TAA. DLSS would get zero motion across most of the frame |
| depth is linear view-space, so no `DepthInverted` | this game feeds the real depth-stencil buffer, and it is reversed-Z |
| snapshot the depth with `CopyResource` | that buffer is **typeless** (`R32G8X24_TYPELESS`). Nothing can view it with a null description, `CopyResource` cannot retype it, and the upscaler has to make a view. The compose pass writes a plain `R32_FLOAT` instead |
| the anti-aliasing constants arrive through `Map`/`Unmap` | they arrive through **`UpdateSubresource`**. The shadow that reads the sub-pixel jitter never fires, DLSS is handed a constant `(0,0)`, and it quietly becomes a temporal blur instead of a reconstruction - which looks *good*, just not sharp |
| the sub-pixel jitter passes through to NGX unchanged | **its sign is inverted here.** This engine's screen-space direction convention is flipped — which the port DID catch for motion vectors and did not catch for the jitter, because the only thing linking them is one sentence in NVIDIA's guide. On a symmetric 2-phase pattern the wrong sign maps the sample set onto itself and only swaps which frame is which: invisible when still, a fine wobble in motion |

Only the first of those produces a visible failure you could not mistake for something else. The last two are not in any shader: one is which CPU function wrote a buffer, the other is a sign convention that lives inside NVIDIA's DLL. Both cost a test run to find.

And only the first six were catchable from the bytecode. The seventh took a real test run, because
which CPU-side API filled a constant buffer is not a property of any shader - the disassembly names
the jitter's register correctly and is silent on how those bytes got there. What made it findable in
one run rather than several is that the diagnostic distinguishes *"read it, and it is zero"* from
*"never read it"*: the counter that said `unresolved` was the whole diagnosis.

### Other details worth knowing

- **Motion vectors are composed, not decoded.** `src/shaders/mv_compose.hlsl` is a transcription of
  the branch the game's own TAA takes: read the velocity texture where the colour buffer's alpha
  says a pixel has one, and reproject through a clip-to-previous-clip matrix everywhere else. It is
  dispatched at the draw because the two constant buffers it needs are bound on the pixel stage
  there and nowhere else.
- **Jitter never comes from a GPU readback.** The engine's TAA constant buffer is shadowed at
  `Map`/`Unmap` time through an open-addressed watch table, so there is no `Map(READ)` and no
  pipeline stall anywhere in the frame. The value lives at `cb5[12].xy`, in pixels.
- **The TAA writes two render targets with identical content** (`mov o0, r1` / `mov o1, r1`), one
  feeding the history copy and one feeding the post chain. Replacing the pass means writing both.
- **HDR is not a code path** — the game has no HDR output mode. The `hdr` flag is still derived from
  the colour texture's own format at the draw rather than hard-coded, so a wrapper that produced
  FP16 would be followed rather than assumed away.
- **Every gate is a positive identification.** When a shader hash stops matching — a game patch,
  say — the mod quietly does nothing and the game renders its own frame. It never fails toward
  broken.

## What 1.2.0 fixed

Found by capturing exactly what DLSS receives in the game (colour, depth, motion vectors, jitter, and
every constant-buffer write of the frame) and replaying it through NGX offline - D3D11 and Vulkan gave
byte-identical output, which separates "DLSS does this with these inputs" from "something on the path
does". Each fix has a `[Debug]` switch in the ini.

| what | cause | fix |
|---|---|---|
| daylight skies settle into streak rows with preset K after the camera stops | the exposure below lifted bright skies above 1.0; K builds the rows into its history once motion stops | the exposure is capped so the brightest 2% of the frame stay at or below 1.0 (`ExposureCap`) |
| a vehicle's lights and shadow smear behind it at night (K) | display-referred input at night is too dark for K to reject stale light | IsHDR plus an exposure measured from each frame (`AdaptiveExposure`) |
| screen edges smear while panning on J and K | the game's vignette was in DLSS's input | the tonemap draws without it; it goes back on after DLSS |
| below 100% Resolution Scale, DLSS was told twice the real sample spacing | **the TAA constant says +-0.25 render px; the projection actually moves the frame by +-0.25 *display* px around a half-pixel alignment** - read out of the view constant buffer, confirmed by the measured shift between two still frames | NGX gets the projection's displacement (`JitterScaleFix`) |
| vehicles, characters and wind-blown grass carried a quarter-pixel wobble | the TAA adds its current jitter to mover vectors (`prevUV = uv + mv + cb5[12].zw`), but the velocity buffer is already jitter-free | dropped for DLSS (`MoverMotionFix`) |
| the LOD bias reset to automatic at every launch | it had been hardcoded | `[DLSS] OptimalLodBias` / `LodBiasHundredths` |

The jitter and mover-vector rows belong with the eight silent errors above: neither shows up in any
shader, and neither is visible in whole-frame statistics.

## A guide for building DLSS mods with an AI agent

[`llm-guide/`](llm-guide/) holds the knowledge behind this mod as a skill for an AI coding agent (Claude Code
or any other): the input contract DLSS needs, the phases of an integration, a triage table, and 55 bugs
root-caused on four games - for anyone who wants to put DLSS into another game. See
[`llm-guide/README.md`](llm-guide/README.md).

## Requirements

| | |
|---|---|
| Visual Studio 2026 | v145 toolset, C++20 |
| Windows SDK | 10.0 (for `fxc`, which compiles the two compute shaders) |
| [NVIDIA DLSS SDK](https://github.com/NVIDIA/DLSS) | **not included** — headers and `nvsdk_ngx_s.lib` |
| ReShade 6.8.0+ | at runtime. The add-on SDK headers are vendored in `external/` |

## Building

```powershell
msbuild build\Wildlands-DLSS.vcxproj /p:Configuration=Release /p:Platform=x64
```

Output: `bin\Release\Wildlands-DLSS.addon64`.

Point the build at the DLSS SDK if it is not at the default path:

```powershell
msbuild build\Wildlands-DLSS.vcxproj /p:Configuration=Release /p:Platform=x64 /p:DlssSdkDir=C:\path\to\dlss-sdk
```

The two HLSL compute shaders are compiled by `fxc` as part of the build and their bytecode headers
regenerated — editing a `.hlsl` and rebuilding does what you expect.

To install, drop the `.addon64` and `Wildlands-DLSS.ini` next to `GRW.exe` alongside any
ReShade 6.8.0+ `dxgi.dll`, plus NVIDIA's `nvngx_dlss.dll`. Press **Home** in game for the panel.

## Layout

```
src/
  addon.cpp           ReShade entry point, device/swapchain lifecycle
  interception.cpp    shader-hash matching, the draw handlers, the jitter shadow
  capture.cpp         input snapshots, the inline evaluate, delivery
  dlss.cpp            NGX init, feature lifecycle, evaluate, RCAS dispatch
  samplers.cpp        texture mip LOD bias (NVIDIA's formula, or the player's) via sampler substitution
  vignette.cpp        draws the tonemap without its vignette and re-applies it after DLSS
  reflex.cpp          NVIDIA Reflex, resolved from the driver's nvapi64.dll
  overlay.cpp         the in-game panel
  config.cpp          ini, presets
  crashguard.cpp      unhandled-exception handler that names the faulting module
  log.cpp             off by default; LogLevel=1 or 2 in the ini turns it on
  shaders.h           every game-specific constant — hashes, slots, cbuffer offsets
  shaders/
    mv_compose.hlsl   the game's own two motion sources, combined into one MV image
    exposure.hlsl     the per-frame exposure DLSS is given (mean luma, capped at the highlights)
    vignette.hlsl     the game's vignette, re-applied after DLSS
    rcas.hlsl         AMD's RCAS
build/                the vcxproj
tools/
  extract-shaders.py  pull the game's own bytecode out of its shader container, by hash
  grw-stack.ps1       switch the game folder between the analyzer and this mod
docs/                 the recon, the design decisions and every measurement behind them
external/             ReShade add-on SDK and Dear ImGui headers, with their licences
```

`src/shaders.h` is where a port to another title would start: it holds the shader hashes, the SRV
and cbuffer slots and the constant-buffer offsets, and nothing else in the source names a register.

## Known limitations

Stated plainly, because they are structural rather than bugs:

- **DLSS costs frame rate on D3D11.** `NGX_D3D11_EVALUATE_DLSS_EXT` rendezvouses with the GPU
  inside NVIDIA's DLL, which collapses CPU/GPU pipelining. NGX's D3D12 backend does not have this
  problem, because there the evaluate only records into a command list instead of waiting; that is
  not something a mod can reach in a D3D11 game.
- **Enabling Reflex clears a driver-level frame cap.** `minimumIntervalUs` is a frame limiter and
  the mod sets it to zero, which overwrites whatever RivaTuner's Reflex limiter mode or the NVIDIA
  App put there. Inventing a cap nobody asked for would be worse, and there is no way to read back
  what another tool installed.
- **Preset K can leave a faint ghost behind a moving vehicle in daylight** (a copy of its underside on
  the road just behind it). The inputs are correct there - depth, motion and the game's own frame were
  checked from a capture; it is how K weighs history. F, L and M do not do it.
- **Some edge softening while panning on J and K remains** for pixels entering from off-screen, which
  have no history. 1.2.0 removed the main cause (the vignette); F, L and M are the least prone.
- **Transparent effects trail.** The game produces no motion vectors for them, so no upscaler can
  track them.
- **No HDR**, because the game has none.
- **The game's own post-processing runs before the upscaler.** Film grain, the game's Sharpen
  slider and its lens effects are applied at the render resolution and are then reconstructed
  along with everything else - because the pass the mod takes over sits after them, which is also
  the only place the finished frame exists. If you upscale from a low resolution, turn the game's
  own Sharpen down; it is sharpening an image half the size of the one you end up looking at.

## Authors

- **Thrayant** - direction, every in-game test, and the decisions about what was good enough.
- **Claude** (Anthropic) - the code, the investigations and the documentation, across many sessions
  (see *Written by AI* above).

## Licence

[MIT](LICENSE), covering everything under `src/`, `build/` and `llm-guide/`.

Third-party components and their terms are in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
The short version: the ReShade add-on SDK and Dear ImGui headers are vendored under `external/`
with their own licences; the **NVIDIA DLSS SDK is required to build and is not included here**;
and `rcas.hlsl` implements AMD's RCAS algorithm, which is theirs.
