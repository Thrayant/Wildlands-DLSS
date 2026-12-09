# Architecture — the port, and what the game forced

This project is a port of **`AC Odyssey DLSS` build `ODY-006`** — itself a port of `AC Origins DLSS`
`P4-017` — to **Tom Clancy's Ghost Recon Wildlands**. The host, the phase structure, the ini, the
Reflex layer, the sampler bias, the crash guard and every non-obvious line of the implementation come
from there, and those projects' `docs/ARCHITECTURE.md` remain the evidence for all of it.

**This document does not repeat them.** It records three things:

1. §1 — the Wildlands recon, in full, and **how it was obtained without a single test run**.
2. §2 — what the port had to change, and which measured fact forced each change.
3. §3 — what is still open, and the run that will close it.

Everything not mentioned here is unchanged from Odyssey and its reasoning stands unaltered.

> **Wildlands is a different engine generation from the two Assassin's Creed titles.** Both of those
> are AnvilNext 2.0 and are near-identical to each other; Wildlands is AnvilNext too, and it is
> *not* near-identical to either. **Six** of the facts a naive port would have carried across are
> wrong here, and five of them fail SILENTLY. §2 is mostly that list.

---

## 1. The Wildlands recon

Two sources, and the second is the interesting one.

### 1a. 🔴 The game ships its entire shader set as plain DXBC — the whole of Phase 0 closed offline

`shadercontainer_engine_win64_f.dll` in the game folder is 7.2 MB and contains **1932 uncompressed
DXBC blobs**, each addressable by exactly the CRC-32 that the Luma Graphics Analyzer's trace reports
and that this add-on matches on (plain CRC-32 over the whole blob, ReShade's `utils/crc32_hash.hpp`,
polynomial `0xEDB88320` — i.e. zlib's `crc32`).

So the workflow is:

1. capture one trace with the analyzer → it names the passes and their bound resources;
2. `py -3 tools/extract-shaders.py 0xB7909055 …` → pulls that pass's exact bytecode out of the DLL;
3. `fxc /nologo /dumpbin … /Fc` → the disassembly.

**Everything in §1b–§1f came out of step 3.** The `dlss-modding` skill puts shader disassembly at
the top of its ground-truth hierarchy, above traces, above logs; on both Assassin's Creed projects
climbing to that level cost a build and a user test run, and on Odyssey the one constant that was
*not* re-derived from bytecode was the port's only real bug (its §3a). Here it cost about a second,
before any Wildlands-specific code existed.

`recon/` holds the extracted `.cso` and `.asm` files. It is gitignored: the bytecode is Ubisoft's,
read locally for interoperability recon and never redistributed. What is committed is the facts.

### 1b. The frame's late chain, by resource lineage

Read off `TraceDump_2026-08-18_03-38-04.jsonl` (3440×1440, `Supersampling=1.0`,
`AntiAliasingMode=2`, SDR) by following which pass writes each full-resolution texture and which
reads it.

```
 i=35627   0x8E587008   depth-of-field upscale     ->  FP16 scene, 3440x1440
 i=35641   0x0B34EFD7   TONEMAP    FP16 scene + 1x1 exposure + bloom + an R8 mask
                                   ->  R10G10B10A2 LDR colour   (alpha = the velocity flag)
 i=35649   0xB7909055   TAA  <== THE PASS.  RTV0 and RTV1, both R10G10B10A2
 i=35654   0xBB135639   save this frame's pre-TAA colour for the next one
 i=35655                CopyResource  RTV0 -> the history texture
 i=35656                ClearResource on the LDR colour  ->  it is recycled below
 i=35661   0x93F69600   CS, full-res: TAA RTV1 + a linear depth  ->  the recycled LDR colour
 i=35668   0x0178C19F   |
 i=35675   0xC7A3961D   |  half-res grain / vignette chain
 i=35681   0x1B7ACDF6   |  -> back into the LDR colour at full res
 i=35687   0x4671BB12   full-screen copy: LDR colour  ->  the UI layer
 ...                    UI and HUD draw into the UI layer, on DEFERRED lists
 i=37049   0x4671BB12   full-screen copy: UI layer    ->  SWAPCHAIN
```

Two things in that listing matter more than the rest:

- **the TAA and the whole post chain are on the IMMEDIATE context** (no `cl` field in the trace,
  thread 4496). Only the UI is deferred. §2a is the consequence, and it is the largest single
  difference from either sibling project;
- **`0x4671BB12` is a one-instruction bilinear copy the engine reuses for at least three unrelated
  jobs**, one of which is the final blit of the finished, UI-composited image into the swapchain.
  §2f is why that matters.

### 1c. The TAA resolve — `0xB7909055`

`ps_5_0`, VS `0x6FDEE99B`, a **plain non-indexed `Draw(6)`** of a two-triangle full-screen quad,
`TRIANGLELIST`, viewport `0,0,3440,1440`, depth and stencil disabled. **One draw per frame.**

| slot | format @ 3440×1440 | role |
|---|---|---|
| `t0` | `R10G10B10A2_UNORM` | **colour**, post-tonemap and **gamma-encoded**. Its **alpha** is the "this pixel has a velocity" flag |
| `t1` | `R10G10B10A2_UNORM` | previous frame's colour — game TAA internals, unused by us |
| `t2` | `R32_FLOAT_X8X24_TYPELESS` on `R32G8X24_TYPELESS` | **the depth-stencil buffer**, reversed-Z |
| `t3` | `R10G10B10A2_UNORM` | previous frame's resolved output (history) — unused by us |
| `t4` | `R10G10B10A2_UNORM` | previous frame's pre-TAA colour — unused by us |
| `t5` | `R16G16_FLOAT` | **motion vectors — dynamic objects only.** §1d |
| `b1` | `CB1[161]`, 3008 bytes bound | engine globals; we read `cb1[160].x` |
| `b5` | `CB5[19]`, 320 bytes bound | sizes, **jitter**, the reprojection matrix |
| RTV0 | `R10G10B10A2_UNORM` | feeds the history copy |
| RTV1 | `R10G10B10A2_UNORM` | feeds the post chain and the screen |

**The two render targets receive identical content.** The shader's last three instructions are

```
mov o0.xyzw, r1.xyzw
mov o1.xyzw, r1.xyzw
ret
```

so replacing the pass means writing both, and the mod does.

The TemporalAA cbuffer, by float index (`float4 cb5[n]` = floats `[4n..4n+3]`):

| field | float index | what it is |
|---|---|---|
| `cb5[11].xy` | 44, 45 | 1 / renderWidth, 1 / renderHeight |
| `cb5[11].zw` | 46, 47 | renderWidth, renderHeight |
| **`cb5[12].xy`** | **48, 49** | **sub-pixel jitter, IN PIXELS** |
| `cb5[12].zw` | 50, 51 | a UV bias added to the reprojected history UV |
| `cb5[13]`, `cb5[14]`, `cb5[16]` | 52–55, 56–59, 64–67 | rows producing previous clip X, Y and W |
| `cb5[17].x` | 68 | horizontal UV scale for the *previous* frame's buffers |
| `cb5[18].xy` | 72, 73 | the game's own final blend weights — not ours |

The jitter's units and sign come from the pass's very first instruction:

```
mad r0.yz, cb5[11].zzwz, v1.xxyx, -cb5[12].xxyx      // pixel = uv * size - jitter
```

Pixels, subtracted — the same convention `InJitterOffsetX/Y` uses, so the value goes through
unchanged. (Applying a UV→pixel conversion to an already-pixel jitter was a real shipped bug on the
Origins project. The shape of that one instruction is what rules it out here.)

### 1d. 🔴 The velocity buffer is not a motion-vector buffer

This is the finding that would have been invisible from the trace, and it is worth stating on its
own. The game's TAA branches:

```
lt   r0.y, r4.z, l(0.005000)          // reversed-Z: is this far away?
movc r0.y, r0.y, l(0), r3.w           // far -> 0, else the colour's ALPHA
lt   r0.z, l(0), r0.y                 // "does this pixel have a velocity of its own?"
if_nz r0.z
  sample r1.zw, r1.xy, t5.zwxy        // the velocity texture
  mul    r1.zw, r1.zzzw, l(_,_,0.5,0.5)
  max    r0.w, |r1.w|, |r1.z|
  lt     r0.w, l(0.050000), r0.w
  movc   r1.zw, r0.wwww, l(0,0,0,0), r1.zzzw     // discard absurd velocities
  add    r1.zw, r1.zzzw, v1.xxxy                 // prevUV = uv + mv
  add    r2.zw, r1.zzzw, cb5[12].zzzw
else
  mad  r4.xy, v1.xyxx, l(2,-2,_,_), l(-1,1,_,_)  // uv -> NDC   (r4.z is the depth sample)
  mov  r4.w,  l(1.000000)
  dp4  r7.x,  r4, cb5[13]
  dp4  r7.y,  r4, cb5[14]
  dp4  r0.w,  r4, cb5[16]
  div  r4.xy, r7.xy, r0.w
  mad  r2.zw, r4.xxxy, l(_,_,0.5,-0.5), l(_,_,0.5,0.5)
endif
```

**`t5` covers moving objects only.** Static geometry and the sky take the `else` branch, where the
previous position is reconstructed per pixel from depth and a clip-to-previous-clip matrix. Handing
`t5` to DLSS raw would give it **zero motion across most of the screen whenever the camera moves** —
bug-catalogue B3 applied to the majority of the frame, and it would look like a general smear rather
than like a missing input.

`src/shaders/mv_compose.hlsl` transcribes both branches and emits `prevUV - uv` in UV space.

**And the sign is the opposite of both sibling mods.** This TAA fetches history at `uv + mv`; theirs
fetch at `uv - mv`. Theirs therefore store (current − previous) and need `InMVScaleX = -width`; this
one stores (previous − current), which is already what NGX wants, so the scale is **`+width` /
`+height`**. Nothing distinguishes a sign error from a scale error by eye — both just smear.

### 1e. The depth is reversed-Z, and both AC mods' depth is not

`t2` is the actual depth-stencil buffer. Two things in the pass above say it is reversed-Z
(near = 1, far = 0):

1. `lt r0.y, r4.z, l(0.005000)` selects "far away, reproject from depth". A 0.005 threshold only
   means *far* on a reversed-Z buffer; on a conventional one it would select the first half-percent
   of the frustum and the branch would be dead code.
2. the pass normalises its neighbourhood depth comparisons with `div 1.0 / depth`, which is
   proportional to linear view depth only under reversed-Z.

And the reprojection consumes that value directly as a clip-space Z, which is what a *device* depth
buffer is and a linearised one is not. So `NVSDK_NGX_DLSS_Feature_Flags_DepthInverted` is **set** —
where Origins and Odyssey, which feed a linearised view-space `R32_FLOAT`, deliberately do not.

### 1f. Colour is display-referred, so there is no HDR question

The tonemap `0x0B34EFD7` ends with exposure × scene, bloom, vignette, a Reinhard-shaped curve, then
`log / mul cb5[11].w / exp` — a gamma encode — then contrast and saturation, into `R10G10B10A2_UNORM`.
Its alpha is a straight copy of a full-res `R8_UNORM` mask at its `t7`, which is where the TAA's
velocity flag comes from.

So the DLSS `hdr` flag (which means *"the input colour is linear"*, not *"the output is HDR"*) is
**false**, and the game has no HDR output mode at all: the chain is `R10G10B10A2_UNORM` from the
tonemap to the final blit, whose target is `R8G8B8A8_UNORM`. `capture.cpp` still derives the flag
from the actual colour format at the draw, so a future patch or a wrapper producing FP16 would be
followed rather than assumed away.

### 1g. What the game's own settings file says

`%USERPROFILE%\Documents\My Games\Ghost Recon Wildlands\GRW.ini`:

- **`AntiAliasingMode`** — must be the temporal option or there is no pass to take over. `2` in the
  capture.
- **`Supersampling`** — the render-scale multiplier, `1.00000` in the capture. This is what the
  game's own **Resolution Scale** video option writes (user-confirmed 2026-08-19), so the game does
  render below display resolution natively and Phase 4 has a pass to take over. §3.
- `SharpenLevel` — the game's own sharpening, which stacks with ours.
- `DisplayWidth` / `DisplayHeight` / `WindowMode`.

---

## 2. What the port changed, and what forced it

Everything in this section is a change from the Odyssey source. Nothing else was touched.

### 2a. 🔴 The TAA is on the IMMEDIATE context — the evaluate runs inline

Odyssey (and Origins) record their TAA on a **deferred** context. NGX's D3D11 evaluate cannot be
recorded into a deferred command list, so those projects need the whole apparatus that exists to
displace it in time: a pending queue, a `FinishCommandList` identity chain, a ready latch, and
private snapshots of every input so the game cannot rewrite them across the gap.

Wildlands records its TAA on the **immediate** context. The evaluate can therefore run *at the draw*,
in the same command stream, delivering into the two render targets that draw had bound.
`capture_taa_draw` now ends in `run_evaluate` directly.

**The deferred path is kept, not deleted.** If a patch, a graphics setting or a wrapper ever moves
this pass onto a deferred context, the pending queue still works exactly as it does on Odyssey. The
alternative was to strip it and have that case silently do nothing.

### 2b. 🔴 `taa_captured` had to become a frame stamp, and this is the port's most dangerous inherited line

Odyssey's one-capture-per-recording latch is a `bool`, released in `reset_command_list` and in
`execute_secondary_command_list`. **Both are deferred-context events.** The immediate context is
never `Reset` and is never anybody's secondary, so on this game neither release site would ever
fire: the bool would latch true on the first captured frame and every subsequent TAA draw would be
skipped *without capturing*.

The picture would have frozen on frame one while the HUD carried on moving — the same symptom as the
Origins P4-011 freeze, arrived at from the opposite direction, and it would have read as a delivery
bug rather than a latch bug.

`CommandListData::taa_captured_frame` is a frame number compared against `status::frames + 1`. Still
per-list, so worker threads cannot race; expires by itself on both context types.

### 2c. 🔴 The NGX output format follows the delivery target

Both Assassin's Creed titles resolve TAA into `R8G8B8A8_UNORM`, so their `ensure_feature` could
hard-code `hdr ? FP16 : RGBA8` and the delivery `CopyResource` always matched. **Wildlands resolves
into `R10G10B10A2_UNORM`.**

`CopyResource` between `R8G8B8A8` and `R10G10B10A2` is not a conversion and not an error — it is a
**no-op with a debug-layer message nobody sees**. The carried-across constant would have produced a
mod that initialised cleanly, logged `captured == evaluated == delivered` every interval, and put
nothing whatsoever on screen.

`ensure_feature` now takes the format the caller is going to copy into, checks it can be a typed UAV
(`R10G10B10A2_UNORM` is in D3D11.3's *additional* set, not the required one — every RTX card has it,
and DLSS needs an RTX card), and the delivery path refuses a mismatch **out loud**.

### 2d. Registers, and there is no overlap with either sibling

|  | Origins | Odyssey | **Wildlands** |
|---|---|---|---|
| colour | `t86` | `t85` | **`t0`** |
| motion | `t87` | `t86` | **`t5`** |
| depth | `t88` | `t87` | **`t2`** |
| camera / globals CB | `b1` | `b2` | **`b1`** |
| TemporalAA CB | `b5` (128 B) | `b6` (128 B) | **`b5` (320 B)** |
| jitter, float index | `[12][13]` | `[12][13]` | **`[48][49]`** |
| composite scene slot | `t87` | `t86` | **`t0`** |

The jitter shadow's fingerprint (`looks_like_taa_cbuffer`) was rewritten around `cb5[11]` —
two integer-valued dimensions and two exact reciprocals — and the shadow grew from 32 floats to 80.

### 2e. The motion-vector pass replaces the decode pass

`src/shaders/mv_decode.hlsl` is gone; `src/shaders/mv_compose.hlsl` replaces it. The AC shader
*unpacks* 12-bit pairs out of an RGBA8 texture and has a far-depth branch because that packing is
invalid past a threshold. Wildlands needs no unpacking at all — `t5` is already `R16G16_FLOAT` — and
needs a branch for an entirely different reason: §1d.

It is dispatched at the same place and for the same reason: the TemporalAA and global cbuffers are
bound on the **pixel** stage of the TAA draw and nowhere else.

### 2f. 🔴 `DlaaDelivery` is removed, not defaulted off

The three AC mods carry a `DlaaDelivery` key (0 or 2, never 1) for bug B24 — their engine issues no
temporal resolve on 15–25 % of cutscene frames, and what flickers is which half of its *rotating
pair* of output textures the later composite reads.

Neither half of that mechanism exists here, and the key would have been worse than dead:

1. **There is no rotating pair to get wrong.** The evaluate is inline, into the targets the draw had
   bound. A frame the engine chooses to repeat simply re-presents our own last result.
2. **Route 2's redirect would be actively dangerous.** It rebinds a full-screen copy's source, and
   on this game the shader it matches (`0x4671BB12`) is *also* the final blit of the finished,
   UI-composited image into the swapchain. Redirecting that one would replace the whole picture,
   HUD and all, with the bare DLSS output.

The redirect therefore still requires the source to be a texture we have watched the TAA draw into.
That gate is what keeps the match positive rather than merely plausible — and it is also why Phase 4
does not engage yet (§3).

The `0`/`2` numbering rule (*"never renumber"*) applies to the AC family, where the key means
something.

### 2h. 🔴 The depth NGX gets is WRITTEN, not copied - the game's is typeless

Both Assassin's Creed titles feed their TAA a linearised view-space `R32_FLOAT`, so their port can
`CopyResource` it into a snapshot and hand NGX the snapshot. Wildlands feeds the actual
depth-stencil buffer: resource format `R32G8X24_TYPELESS` (`D32_FLOAT_S8X24_UINT`), viewed by the
game as `R32_FLOAT_X8X24_TYPELESS`.

A typeless resource has no format of its own, so `CreateShaderResourceView` with a null description
on one fails - and creating views for the resources it is handed is exactly what NGX has to do.
`CopyResource` cannot help either: it demands the same format or the same typeless family, and
`R32_FLOAT` is in neither with `R32G8X24_TYPELESS`.

Whether NGX's D3D11 layer maps this particular typeless family to the right float view is not
something this project knows, and both failure modes are expensive: a feature that refuses to create,
or depth that is silently wrong. So `mv_compose.hlsl` writes a plain `R32_FLOAT` as its **second UAV
output**, `Load`ed at the pixel's own coordinate rather than the un-jittered one - that is the depth
belonging to the colour sample DLSS is reconstructing from, and the game rendered both through the
same jittered projection.

Three consequences, all deliberate:

- **the dispatch is no longer gated on `UseMotionVectors`.** It is load-bearing either way now, and
  the key decides only whether the MOTION half of its result is handed to NGX - which is the A/B the
  key exists for. One code path, always exercised, no untested branch;
- **a frame where the dispatch cannot run fails the capture** and the game draws its own, with an
  always-on line naming which of the three reasons it was;
- **the full-resolution depth `CopyResource` is gone**, which pays for the extra store several times
  over.

### 2i. 🔴 The TAA cbuffer is written with `UpdateSubresource`, and the Map shadow never fired

**The one thing Phase 0 could not close from the bytecode, and it cost a run.**

Both Assassin's Creed games write their TAA constants into a `D3D11_USAGE_DYNAMIC` buffer through
`Map(WRITE_DISCARD)` / `Unmap`. The inherited jitter shadow is built on exactly that: it hooks
`map_buffer_region` to record the mapped pointer, and `unmap_buffer_region` — which ReShade fires
*before* the driver's `Unmap`, so the pointer is still live — to copy, fingerprint and store the
contents. No `Map(READ)`, no readback, no stall.

Wildlands' is a `D3D11_USAGE_DEFAULT` buffer written with **`ID3D11DeviceContext::UpdateSubresource`**.
That reaches a ReShade add-on as `update_buffer_region` and **never** as `map_buffer_region`. Run 1:

```
jitter own=0 fallback=120 unresolved=120 | map writes=0 rejected=11621
```

every interval, for the whole session. The buffer was **identified correctly** — `resolve_jitter`
pulled it off the TAA draw's own `b5` slot and watched three distinct 320-byte objects — and was
never once observed being written. Every evaluate got `InJitterOffsetX/Y = 0`.

**Why no shader could have told us.** §1a closed six other inherited facts offline because each of
them is *in the bytecode*: the register map, the reprojection branch, the depth ordering, the motion
convention. Which CPU-side API filled a constant buffer is not a property of any shader. The
disassembly says `cb5[12].xy` is the jitter — correctly — and is silent on how those bytes arrived.

**Why it presented as success.** A constant zero tells DLSS every sample sits at the pixel centre.
The network then has no sub-pixel pattern to reconstruct from, and averages a stack of
slightly-offset frames instead: temporally stable, pleasant, and a blur where the point was detail.
The user's report — "DLAA works well, no artifacts" — is entirely consistent with it.

**What made it diagnosable at all** was the liveness field. `unresolved` counts draws where the
buffer was found but its `generation` was still 0 — *"found it, never saw it written"*. Without
that, `own=0` would have been indistinguishable from a wrong cbuffer slot, a wrong byte width, a
wrong fingerprint, or the mod not running. That is methodology §17's rule, and this is the second
project where it has paid for itself.

**The fix, and the shape it takes.** D3D11 leaves exactly three ways to put bytes into a constant
buffer, so the space is closed rather than open-ended:

| route | event | watched |
|---|---|---|
| `Map` / `Unmap` on a `DYNAMIC` buffer | `map_buffer_region` + `unmap_buffer_region` | ✅ (inherited) |
| `UpdateSubresource` on a `DEFAULT` buffer | `update_buffer_region`, and `update_buffer_region_command` if the host routes recorded updates separately | ✅ (`WL-002`) |
| `CopySubresourceRegion` from an upload buffer | `copy_buffer_region` | ✗ — no data pointer, and no engine writes per-frame constants this way. Left as the remaining hypothesis if the run comes back with all routes at zero |

`absorb_taa_cbuffer_write()` is the single point every route funnels into, so the fingerprint, the
per-buffer shadow, the generation counter and the global fallback cannot drift apart between them.

The `update_*` path is *simpler* than the Map path in two ways worth noting, because the inherited
complexity does not carry over: the write is one atomic event rather than a map/unmap pair, so there
is no live-pointer bookkeeping and no unmatched-unmap hazard; and `size` is the write's own length,
so adoption needs no `get_resource_desc` call and therefore no negative cache to make it affordable.

**And each route counts separately, with a fingerprint-rejection counter beside them.** The route
counters increment only *after* the fingerprint passes, so on their own `update=0` would mean two
opposite things — "the event never fires" and "the event fires and our fingerprint is wrong". That
is the identical ambiguity that made run 1's `map writes=0` unreadable in isolation, one layer down,
and reproducing it would have been unforgivable. `fprint-rejected` separates them, and the first
rejection prints the actual values it saw.

#### 2i-bis. 🔴 `size` is the write's, and it bounds the copy — the ~hourly crash (`WL-019`, 2026-09-09)

**"`size` is the write's own length" above was true, and the code did not use it.** For a buffer
already in the watch table, `absorb_update` handed `absorb_taa_cbuffer_write` the buffer's
**ByteWidth** (320) as the readable span, and the copy ran for 320 bytes from the game's pointer
whatever the write's length was. ReShade's contract, read out of its D3D11 hook at `v6.8.0`: `size`
is the `D3D11_BOX` extent when the game passed a box, and `UINT64_MAX` when it passed none (a
whole-buffer update, whose source is then exactly ByteWidth bytes). The engine reuses its 320-byte
constant-buffer objects for unrelated constants and writes those as **boxes** — 160, 224, 288 and
304 bytes were seen — so every such write into a tracked object read up to 160 bytes past the end
of the game's staging memory. The driver never faulted because the driver reads exactly the box.

**How it presented.** Three user reports in `bugs/`: `ACCESS_VIOLATION READ` inside the add-on at
`+0x3C981` (`WL-010`) and `+0x3C091` (1.1), about an hour into play, DLSS engaged or not, once
with stutter before it. The crash log's "last handler" said `draw` for a fault that happened in
`update_buffer_region` — the breadcrumb was one global word written by every thread, so it named
the busiest handler, not the guilty one. The fault address ended in `000` every time.

**What settled it, in order.** (1) One reporter read the registers out of a ScriptHook crash log:
`vmovdqu ymm5, [rdx+r8-0x20]` with `r8 = 0x140`, five faults, the source `0xA0`–`0x130` bytes before
a page boundary — every span a multiple of 16 and every one under 320. (2) The `WL-018` PDB maps
their caller address `+0xC9DE` to the return from `call memcpy` in `absorb_taa_cbuffer_write`, with
the length register set to `min(avail, 0x140)`, and `+0x3C091` to the CRT's AVX memcpy tail load;
`WL-010` carried the identical code. (3) The ReShade source gave the size contract. (4) The log had
been carrying the evidence for a fortnight: `fprint-rejected=600` per 600 frames — exactly those
unrelated writes into tracked objects, one a frame, in bursts of thousands during streaming — and
each one was an over-read.

**The rule, which is new to the crash-report doctrine.** A **page-aligned fault address under a
fixed-size READ is an overrun off the end of a smaller source**. A dead pointer faults at arbitrary
addresses; a null one at a small constant offset; this one at `xxxx000`, every time, with the
same instruction. Three signatures, three different bugs, and the address alone tells them apart.

**What `WL-019` changed.** `absorb_update` bounds the copy by `size` unless it is `UINT64_MAX`; the
copy itself runs under an SEH guard (`copy_from_game`) so a source shorter than its own box, or a
dead pointer, is a counted, logged skip and the driver — which reads the same bytes next — gets to
be the one that crashes, exactly as it would without the add-on. Writes shorter than the 208 bytes
the fingerprint reads are never copied (`short`); a TAA write that passes the fingerprint and is
shorter than its buffer counts as `partial`; guarded faults count as `faults`. The first write of
each distinct length into a tracked buffer prints once, so the next log carries the size profile
that this crash had to be reverse-engineered out of register dumps. The size-rejection counter is
striped by thread (it ran 5–12 thousand times a frame on one contended atomic), the breadcrumb is
`thread_local`, and the crash report writes registers, the bytes at `rip` and a module+offset stack
walk. Adoption through the update route still requires an exact-size box: a whole-buffer update
has no length without a desc query per call, and guessing 320 is precisely the overrun removed.

---

### 2j. Phase 4's consumer is not the full-screen copy — and the scanner that named it (→ §2l)

§2f argued that the pass Phase 4 must take over is `0x4671BB12`, the one-instruction full-screen
copy, on the strength of it being the shape both AC mods took over. **Run 1 killed that.** At
Resolution Scale 0.5 the game rendered 1720×720 into a 3440×1440 swapchain, and:

```
copy: source is NOT a TAA output, 1720x720 -> target 1720x720 | no scaling - not redirected
... composite draws=3.00/frame known=0 unknown=360 larger=0 redirected=0
```

360 draws in one interval, all render-res to render-res. `larger` stayed 0 for the entire session —
and it is computed from the *sampled texture's own* `GetDesc`, not from the source being one we
recognise, so it is a genuine negative rather than a counter that could never fire. That distinction
was designed in deliberately when the counter was written, and it is the whole reason this reads as
a finding instead of an absence of evidence.

**The remaining space is closed.** `CopyResource` requires identical dimensions and
`CopySubresourceRegion` copies a box 1:1 — neither can resize. So the pass is a **draw or a
dispatch**, and there is no third option.

`[Debug] ScanScaling=1` finds it by the one property such a pass cannot hide: **a target strictly
larger than something it reads.** Stated that way the test needs no knowledge of the engine, no
shader hash, and no guess about which slot the scene arrives on.

Design notes, because a scanner that costs frame rate would not survive to find anything:

- **Gated on the game actually rendering below its display resolution.** `status::render_width` is
  published from the TAA draw's own output texture — the swapchain is display-sized whatever the
  Resolution Scale says, and the game's ini is the game's, not ours. At 1.0 the scan never inspects
  a single draw.
- **The render-target query runs first.** In a reduced-resolution frame nearly every draw writes a
  render-res target, so the eight shader-resource queries only ever happen for the handful already
  writing display-res.
- **A full-screen pass is ≤ 6 vertices and one instance** — the game's own TAA is a plain `Draw(6)`.
  Testing that first keeps the scan off the ~9 600 geometry draws a frame this game issues.
- **Bounded twice**: a per-frame probe budget and a total-findings cap, so a mistaken gate costs a
  bounded number of COM calls rather than an unbounded one.
- **Compute is subscribed only when the key is on**, from `init_device` rather than `DllMain`
  (which runs under the loader lock, before the ini can be read). Subscribing to an event is what
  makes ReShade intercept it process-wide, so an always-on `dispatch` handler would tax every
  compute shader in the game forever to serve a switch that ships off.
- **It states its own null.** `scan: N display-res targets inspected, M named` distinguishes *"the
  scaling is neither a draw nor a dispatch"* from *"the switch is off"* from *"Resolution Scale is
  1.0"* — three states that would otherwise all be an empty log.

Every pixel **and compute** shader's CRC-32 is kept in a small open-addressed table so the report
can name the culprit by hash rather than by pipeline address; `tools/extract-shaders.py <hash>` then
pulls its bytecode, and Phase 4 gets designed from the disassembly rather than from a third run.

The pairing key still cannot be relaxed. Whatever the scan names will need a *second positive*
identification, for exactly the reason §2f gives: the redirect must never reach the engine's final
blit of the finished, UI-composited image into the swapchain.

---

### 2k. 🔴 The jitter is a 2-PHASE DIAGONAL, and that makes the sign convention undecidable from the bytecode

Run 2 read the game's jitter for the first time. It is not a Halton sequence. Every resolved frame
carried exactly `(+0.2500, +0.2500)` or `(-0.2500, -0.2500)`, alternating, with
`largest this interval 0.2500 px` — **identical at 1720×720 and 3440×1440**, so it is a fixed
sub-pixel pattern rather than anything derived from the resolution.

That pair is the D3D standard **2× MSAA sample position set**, used as a two-frame temporal AA. It
is a completely reasonable thing for a 2017 engine to do, and it is the degenerate case for DLSS,
which NVIDIA specify against a Halton sequence of at least 8 phases and recommend 32 for.

**Why the four sign conventions are not interchangeable here.** For an asymmetric sequence a sign
error is obvious: the values simply do not match. For a symmetric pair it is invisible in any single
frame, because

- **negating both components maps the set onto itself.** It does not change *where* the samples are,
  only *which frame is told it is where* — so every frame is misregistered by (0.5, 0.5) px, in the
  opposite direction to its neighbour.
- **negating one component rotates the pair onto the other diagonal**, which is a different set
  entirely.

All four are therefore plausible-looking, exactly one is right, and each wrong one produces a
half-pixel error whose sign flips every frame. A reprojection has nothing to reproject when the
camera is still, so the error is invisible standing still and plainly visible in motion. **That is
the exact shape of the run-2 report**, and it is why the convention is now a measured thing.

**What the bytecode can and cannot settle.** The game's own TAA opens with

```
mad r0.yz, cb5[11].zzwz, v1.xxyx, -cb5[12].xxyx     // pixel = uv * size - jitter
```

which settles the **units** (pixels, not UV — the value is subtracted from a pixel coordinate) and
settles what *the game* means by the field. FSR2's shaders subtract their `jitterOffset` the same
way, which is real corroboration that this is the common convention. What no shader anywhere can
settle is what **NVIDIA's DLL** means by `InJitterOffsetX/Y`, because that is a property of a binary
blob, not of any bytecode we can read. It is the same class of fact as the `UpdateSubresource` route
in §2i, and it gets the same treatment: measured, not argued.

**`[Debug] JitterTransform`** is the instrument — five positions (as-is, negate X, negate Y, negate
both, forced zero), live, saved, and **history-resetting on every change**, because the frames
already accumulated were placed under the old convention and the first second after a switch is
precisely the interval a tester would judge. Position 4 reproduces run 1 exactly, so the same sweep
also kills "the jitter is not the cause at all". It is exposed in the overlay only at `LogLevel=2`:
a control a player cannot evaluate does not belong in front of one.

#### How this compares to the two Assassin's Creed siblings — and it is not close

The obvious question is whether the AC mods do better here, and they do — because **their games
jitter properly**. From the Origins recon (`AC Origins DLSS`, ARCHITECTURE §5a, ROADMAP P2-004,
confirmed frame by frame rather than assumed):

> *"The jitter is an 8-phase Halton(2,3) sequence in PIXELS, verified frame by frame: X takes the
> base-2 values offset to ±0.5, Y the base-3 values, repeating with period exactly 8, max magnitude
> 0.4375."*

X: `0, ±0.125, ±0.25, ±0.375, −0.4375` · Y: `±0.05556, ±0.16667, ±0.27778, ±0.38889` —
independently generated from different prime bases, which is the entire point of a Halton sequence
and the reason the two axes never correlate.

| | AC Origins / Odyssey | **Ghost Recon Wildlands** |
|---|---|---|
| sequence | 8-phase Halton(2,3), in pixels | 2-phase, in pixels |
| distinct X positions | **8** | **2** |
| distinct Y positions | **8** | **2** |
| X and Y correlated? | no — different prime bases | **yes, perfectly: X always equals Y** |
| max magnitude | 0.4375 px | 0.25 px |
| coverage of a 2×2 sub-pixel grid | **4 of 4 (100%)** | 2 of 4 (50%), both on one diagonal |
| coverage of a 4×4 sub-pixel grid | **8 of 16 (50%)** | **2 of 16 (12%)** |
| what DLSS can do with it | reconstruct — both mods ship **true upscaling** | antialias |

That last row is the whole answer. DLSS recovers detail by accumulating samples that land in
*different* parts of the pixel; the AC games hand it eight well-spread positions per cycle, and
Wildlands hands it two points on a line. Half the sub-pixel plane — everything along the
anti-diagonal — is never sampled at all, no matter how many frames accumulate. **No integration can
create information the renderer never generated**, which is why the flat sign sweep is a statement
about Ghost Recon Wildlands and not about this port.

⚠ **Two honest caveats on that table.** Odyssey *inherited* the 8-phase claim from the Origins recon
rather than re-deriving it — same engine generation, byte-identical 128-byte cbuffer, same slot
role, and its fingerprint validates the layout and the jitter's magnitude bound, but it never logged
the sequence itself. And the Wildlands row is measured, at two resolutions, over sixteen consecutive
frames. The asymmetry is worth stating rather than smoothing over.

**Can the game be made to jitter properly? No, and not for want of trying.** The jitter reaches the
image through the projection matrix, which the engine builds on the CPU before any hook of ours
runs and distributes to every geometry pass. Rewriting `cb5[12]` — which we could, since we already
intercept the write — would only change what the *resolve* is told, not where the samples landed;
the frame has already been rasterised. Changing where they land would mean rewriting the
view-projection in the engine's 3008-byte global cbuffer, finding it without any shader that reads
it, excluding every shadow and cubemap pass, and then also correcting the reprojection matrix at
`cb5[13/14/16]` and the velocity buffer — all of which the engine derives from *its* jitter. That is
engine surgery with several silent failure modes and no way to fail toward vanilla. Ruled out.

**What this does NOT change is Phase 4.** Upscaling 1720×720 → 3440×1440 with a weak jitter is still
enormously better than the bilinear stretch `0xC07F32E0` currently does, because the comparison
there is against a two-tap filter rather than against a better DLSS. The reconstruction ceiling is
lower on this game than on Origins; the floor it is being measured against is far lower still.

#### 🔴 The sign IS inverted: NGX gets `-cb5[12].xy` — and run 3 said otherwise

**Run 3 reported all four sign conventions indistinguishable, and this section drew a confident
conclusion from that flatness: "NGX is extracting almost nothing from this game's jitter." Run 4
overturned it.** Given real dwell time — ~172 s on the negated convention against ~91 s on the raw
one, rather than run 3's two or three seconds apiece — they separate immediately: the raw value
*"just looks wrong in certain cases, has wobbling artifacts"*, the negated one is stable.

> ⭐ **A sweep needs dwell time proportional to what it measures.** Every change to this control
> clears DLSS's history by design (§2k above), so the seconds after a switch are a transient, not a
> setting. A flat result from a fast sweep measures the transient. Run 3's headline reached three
> documents before run 4 removed it, and it was wrong in the most expensive direction — it argued a
> real defect was not worth chasing.

**Four independent lines say `-cb5[12].xy`, and they were all available before run 4:**

1. **The game's own disassembly.** Its TAA finds the current-frame sample belonging to pixel centre
   `p` at `p - j`. For that to be correct the content belonging to `p` must *sit* at buffer position
   `p - j`, i.e. the jittered projection displaced the image by **−j**. NGX asks for the
   displacement applied to the projection matrix (guide §3.7.3.3). That is `-j`.

2. **NVIDIA require jitter and motion vectors to share a direction system.** Guide §3.7.3.4,
   verbatim: *"Use the same co-ordinate and direction system as motion vectors (see 3.6.1 above)."*
   This game's TAA fetches history at `uv + mv` where both Assassin's Creed titles use `uv - mv`,
   which is exactly why `InMVScaleX/Y` here are `+render_width`/`+render_height` where theirs are
   negative (§2e). **The two flips have to travel together.** The port caught the motion-vector one
   — it is loud, it smears, and §2e argues it at length — and missed its partner, because nothing
   connects them except that one sentence.

3. **NVIDIA expect engines to do this.** Guide §8.4: *"Different rendering engines implement
   sub-pixel jitter in different ways. Some flip or scale the amount of the offset."* §8.4.1.6.c
   prescribes the remedy: *"If negating or scaling one or both axes resolves the issue, in the game
   or engine, negate or scale the value of the appropriate component (or components) before calling
   DLSS."* This is the documented fix, not a workaround.

4. **The A/B.** Run 4, with minutes per setting.

**Why it survived four runs.** For a symmetric two-phase pattern, negating both components maps the
sample set **onto itself** — the positions are unchanged and only the frame-to-frame *assignment*
flips. Every frame is then misregistered by half a pixel in the opposite direction to its neighbour:
nothing to see in a still frame, a fine wobble in motion, and no counter anywhere that can name it.
It is the B5 signature exactly, and it is why the eighth row of the inherited-facts table exists.

#### What survives of the run-3 analysis, and what does not

**Dead:** "NGX extracts almost nothing from this jitter." It plainly does — a wrong sign wobbles, so
DLSS is doing real sub-pixel alignment with it.

**Alive:** the *reconstruction* ceiling is genuinely lower here. Two phases on one diagonal cover 12%
of a 4×4 sub-pixel grid against the AC games' 50% (table above), and that is why "no jitter at all"
remains competitive on apparent sharpness. Run 4 also closed that question the right way round: the
user's report of the no-jitter setting was *"sharper, can't really tell if it has more detail or
not"*, and **sharper with no more detail is less antialiasing, not more reconstruction.** RCAS is
the supported way to get crispness back; lying to DLSS about where its samples landed is not.

**Also closed by run 4:** the magnitude (halve and double both rejected; ±0.25 is the D3D 2× MSAA
pair and the game un-jitters by exactly it), and **preset F, which is worse than K on this game
across seven live switches** — so `methodology.md` §16's requirement to re-run a route across preset
generations before closing it is satisfied, and K stays the default.

#### Historical: how the flat sweep was originally read

All four sign conventions were **visually indistinguishable** at 3440×1440, with RCAS and the game's
own `SharpenLevel` both at 0. `Forced zero` — telling NGX there is no jitter at all — looked the
sharpest, with the most detail.

**Read the flatness, not the winner.** If NGX were extracting real sub-pixel information from this
pattern, the three wrong conventions would misregister every frame by half a pixel and look clearly
worse. They do not. Two positions on one diagonal give the network almost nothing to reconstruct
from — which is the degenerate case NVIDIA's "8 phases minimum, 32 recommended" exists to prevent.
What is left is the *cost* of telling DLSS a jitter: it resamples every frame onto a common grid,
and resampling filters detail away. Zero avoids the resample.

**On this game DLSS is therefore a temporal antialiaser rather than a reconstructor, and that is a
property of the engine's 2× TAA, not of this integration.** It is also why the mod still looks good:
a stabiliser at native resolution is exactly what DLAA is for.

Two things keep that from being settled, and run 4 has both: whether `forced zero` is genuinely
better or merely *sharper-looking* (a stabiliser that keeps each frame's own detail can read as
sharp while antialiasing less — the test is edge crawl on high-contrast lines, not sharpness), and
whether **preset F** changes the answer. F is a CNN, a different network generation with a different
set of inputs it actually consumes; a 2-phase jitter may be far less out-of-distribution for it, and
`methodology.md` §16 is explicit that a route must be re-run across preset generations before being
declared closed.

⚠ NVIDIA ship the same idea — `utils/DLSS_Debug_Jitter_Configs.txt` lists 20 jitter transforms
cycled with CTRL+ALT+F9, plus an X/Y swap on F10 — but only in the **development** DLL. What is
deployed here is a release build (58 977 904 bytes, newer than the SDK's own), so those hotkeys are
inert and the sweep has to be ours. Swapping in the dev DLL would have worked and would also have
changed the DLSS version, which is a second behavioural variable in a run designed to isolate one.

#### The instrument that could not have proved what it appeared to prove

Run 2's evidence for "2 phases" was 37 samples, every one on the same diagonal. That is not proof,
and noticing why is worth more than the conclusion:

> **The periodic report fires every `LogIntervalFrames`, and that number is even.** A once-per-interval
> sample of an alternating sequence can therefore only ever observe the **even-indexed phases**. A
> 4-phase rotated grid — `(+,+), (+,−), (−,−), (−,+)` — sampled at even indices yields `(+,+)` and
> `(−,−)` and nothing else: byte-identical output, opposite conclusion.

The lopsided 31-to-6 split between the two observed values is the same effect showing its working —
the report locks onto one parity and only leaves it when a dropped frame shifts the interval
boundary. `jitter seq` prints sixteen **consecutive** frames instead, which cannot alias.

**The general rule this is an instance of:** *a diagnostic's sampling period is part of the
diagnostic.* A probe that samples a periodic signal at a commensurate rate reports a stable value it
has no right to, and it looks exactly like a measurement.

#### ✅ The second suspect is dead, and the probe that killed it had the wrong verdict

Run 3 settled it, and how it settled it is the part worth keeping. The probe was built to test
`prevBias == the frame-to-frame jitter delta`, and it printed **NO MATCH in 184 of 185 intervals**.
It also printed the numbers:

```
jitter prevBias: -0.250 / -0.250 px vs jitter delta -0.500 / -0.500 px
```

Exactly half the delta — which for a two-phase pattern is the **current frame's jitter**. And
`prevBias × renderSize` reads `-0.250 px` at **1720×720 and at 3440×1440 alike**, so the raw UV
value halves as the width doubles. `cb5[12].zw = cb5[12].xy / renderSize`: one `float4` holding the
jitter twice, `(x_px, y_px, x_uv, y_uv)`. Testing it *at the render size* rather than in UV is what
made a resolution change part of the test, and a constant would not have survived that.

So the game adds its own current jitter, in UV, to the reprojected history UV; `mv_compose.hlsl`
transcribes that composition verbatim; **our motion vectors are clean.**

> ⭐ **The verdict string was wrong and the numbers beside it were right.** A probe that had printed
> only `NO MATCH` would have sent the next session hunting a motion-vector bug that does not exist —
> with a confident-sounding sentence to justify it. **Print the measurement next to the verdict: the
> verdict is a hypothesis, and only the number is evidence.**

#### Why the probe existed — the hypothesis it was built to test

The jitter convention is not the only thing that produces a wobble seen only in motion. The engine's
velocity buffer is written by object shaders from **jittered** clip positions, so a raw entry carries
`(jitter_prev − jitter_curr)` on top of the real motion — and with this game's alternating pattern
that is a half-pixel diagonal **that flips every frame**. Identical symptom, different cause.

`cb5[12].zw` is a UV bias the game adds to its reprojected history UV, but only in the
dynamic-object branch; `mv_compose.hlsl` transcribes it because the game does, and nobody has ever
measured what it *is*. If it equals the frame-to-frame jitter delta in pixels, the engine is already
cancelling the error and our motion vectors are clean. If it does not, our dynamic-object vectors
carry that error into NGX and the sweep alone will not fix it. `WL-003` prints both numbers side by
side with a verdict, so the run separates the two suspects rather than confounding them.

---

### 2l. Phase 4's consumer, named and disassembled: `0xC07F32E0`

§2j predicted that the scanner would name the pass and that Phase 4 would then be designed from its
disassembly rather than from another test run. That is what happened, in the first two seconds of
run 2:

```
SCALING DRAW: shader 0xC07F32E0 reads slot 0 1720x720 fmt=24 -> writes 3440x1440 fmt=28
SCALING DRAW: shader 0xC07F32E0 reads slot 1 1720x720 fmt=41 -> writes 3440x1440 fmt=28
```

fmt 24 is `R10G10B10A2_UNORM`, the TAA's own colour format; 41 is `R32_FLOAT`. `extract-shaders.py`
plus `fxc /dumpbin /Fc` gives 440 bytes and a three-instruction body:

```
sample o0.xyzw, v1.xy, t0.xyzw, s12      // colour, at the DESTINATION's uv
sample r0.x,    v1.xy, t1.xyzw, s10      // depth
mov    oDepth,  r0.x
```

Colour and depth, both sampled at the target's own UV, both written out — the pixel shader declares
`SV_Target` **and** `SV_Depth`. When the target is larger than the source the sampler does the
scaling, and that bilinear stretch is the whole of the game's "upscaler".

**Phase 4 is therefore small:** create the NGX feature render → display resolution and rebind `t0`
to the result. The stretch collapses to a 1:1 sample. The depth write is left completely alone — it
exists so the engine can depth-test what it draws afterwards, and has nothing to do with the image.

**The pairing question is now answered, and it is the awkward answer.** Run 3: `known=0` with
`larger=120` out of 120 frames and `1.00` draws a frame — this draw scales on **every single frame**,
and what it samples is **not** one of our TAA outputs. The post chain runs between the resolve and
the stretch, exactly as `note_composite_draw`'s comment predicted. **That did not mean the key could
be weakened; it meant a different key had to be built.** →  **§2m**, which is Phase 4 as shipped.

**And the scanner needed a bound it did not have.** It reported a 4×4 colour-grading LUT and a 64×64
noise texture as scaling sources, because a draw's SRV slots keep whatever the previous draw left
bound whether this shader reads them or not — `0xC07F32E0` declares only `t0` and `t1`, and the log
shows it "reading" slots 6 and 7. Eight of ten finding slots went that way in two seconds and the
scan then stopped looking. "Strictly smaller in both axes" is necessary and nowhere near sufficient;
`WL-003` bounds the **ratio** as well, at 4× per axis — DLSS's own most aggressive mode is 3×, and
every false positive here was under 1/25th.

---

### 2m. 🔴 Phase 4 as built — the evaluate MOVES, and the key gets stronger rather than looser

`WL-006`. Two things had to change, and neither of them is the one §2l predicted.

#### The evaluate moves to the blit, because that is the only place the frame exists

§2a is the reason DLAA evaluates inline: the TAA is on the immediate context, so we are already
standing where the resolve would have been, with its two targets still bound. **Upscaling cannot use
that site, and the trace says why in five lines.** From `TraceDump_2026-08-18_03-38-04.jsonl`,
immediately after the TAA draw at `i=35649` (RTV0 = `…046866`, RTV1 = `…409244`):

```
35654  PS 0xBB135639  rt0=420963  t0=661863                    the pre-TAA colour, elsewhere
35655  COPY  046866 -> 458350                                  RTV0 becomes the history
35661  CS 0x93F69600  t0=409244  t1=<linear depth>  u0=661863   RTV1 feeds the post chain
35668  PS 0x0178C19F  vp=1720x720   rt0=096212  t1=661863       a HALF-RES chain
35675  PS 0xC7A3961D  vp=1720x720   rt0=597296  t1=096212
35681  PS 0x1B7ACDF6  vp=3440x1440  rt0=661863  t1=597296       composited back
```

Everything between the resolve and the stretch is part of the picture — a compute pass that also
does the film grain (its own bytecode contains the hash-noise sequence), a half-resolution chain, and
a composite. Evaluating at the TAA draw would upscale the frame **before any of that** and then throw
the game's own copy away.

So in upscale mode the capture does three things and then stops: writes this frame's jittered colour
into the TAA targets, skips the game's resolve, and queues the entry with `ready = false`.
`upscale_at_blit` claims it a few hundred draws later at `0xC07F32E0`, snapshots what that draw was
about to sample, evaluates render → display, and hands back the SRV to rebind `t0`.

> **`ready` stays false on purpose.** It is `flush_ready`'s latch — the deferred DLAA fallback — and
> an upscale entry taken by that path would evaluate with no colour source and be consumed for
> nothing. The entry is claimed by **frame stamp**, not by queue position, so "the capture and the
> blit are the same frame" is a checked fact rather than an assumption about ordering.

#### 🔴 The passthrough writes BOTH render targets, and the second one is the load-bearing one

The reference implementation writes only RTV0, because on those engines that is the texture the post
chain reads. **Here it is the other one.** `i=35655` copies RTV0 into the history; `i=35661` reads
**RTV1**. Writing RTV0 alone would have left the post chain consuming the previous frame's content —
a whole-frame ghost, with no counter in this add-on able to report it, on a path that only runs at
reduced resolution.

This is the same shape as every other row in the eight-things table: an inherited line that is
correct on the engine it came from, silent on this one, and settled by looking rather than by
reasoning.

#### The key is seven positive conditions

The Assassin's Creed key — *"the source is a texture we watched the TAA write"* — is unusable here
(question 7). Replacing it with something **weaker** was never an option: `0x4671BB12`'s jobs include
the final blit of the finished, UI-composited image into the swapchain, and a redirect that reached
it would put the bare DLSS output on screen with no HUD. So it is replaced by something stronger.

| # | condition | why it cannot be dropped |
|---|---|---|
| 1 | the pixel shader is `0xC07F32E0` | the positive gate. A patch that changes the pass changes its hash and the mod quietly does nothing |
| 2 | a TAA draw has published a render size this session | without it conditions 3 and 4 compare against zero |
| 3 | the sampled texture is **exactly** that render size | this is what makes it *the game's own frame* rather than any texture that happens to be small |
| 4 | the target is strictly larger in both axes | the positive identification of an upscaler |
| 5 | the target is **exactly** the display size | rejects any same-shape offscreen user |
| 6 | the sampled texture's format is the TAA's own | it is on the colour chain. Also what separates it from `t1`, the `R32_FLOAT` depth |
| 7 | it is recording on the **immediate** context | the evaluate happens right here, and NGX's D3D11 evaluate cannot be recorded into a deferred list |

Every one is measured rather than assumed, and each failure logs which condition missed by name.
Condition 7 has never been observed to fail and is checked anyway — §7's rule: the engine is allowed
to record any pass anywhere, and this is not a soft failure if it does.

`note_composite_draw` correspondingly stops redirecting anything. Its counters stay — `known` /
`unknown` / `larger` are how the pipeline's shape gets re-checked after a patch, for one increment
on a draw already being inspected — but the redirect it carried could only ever have fired on a
coincidence, and that coincidence was the dangerous one.

#### 🔴 A failed upscale evaluate is NOT a vanilla frame, so failure disengages

Everywhere else in this mod, a failure returns false and the game draws its own frame. **Upscale mode
cannot do that**, and this is the one place the fail-toward-vanilla contract needed real machinery
rather than a return value: the TAA draw was already skipped and its targets hold raw jittered
colour, so a frame whose evaluate fails shows an *unresolved* image, not the game's.

One is a blink. A persistent failure is a mod that keeps insisting. So ten consecutive failures drop
the latch, loudly: captures return to DLAA at render resolution, the game's own bilinear stretch
comes back, and the picture is softer and correct for the rest of the session.

#### The state guard grew a full-graphics mode, used at exactly one site

Every other evaluate site has *just skipped* the game's draw, so the engine goes on to set up its
next one. This one stands between the game's bindings and the draw that consumes them: shader,
textures, samplers, viewport and target are all already set, and the very next thing to happen is the
draw. Any stage NGX leaves altered is a stage that draw inherits.

Whether NVIDIA's evaluate touches the graphics stages at all is **behind a DLL this project cannot
read** — the same class of fact as the `UpdateSubresource` route (§2i) and the jitter sign (§2k),
both of which cost a run each. So it is defended against rather than argued about: the pixel stage,
the input assembler, the rasteriser and the blend/depth state are saved, the pixel stage's textures
are cleared (our delivery texture was bound at `t0` by the previous frame's redirect, and writing to
a resource still bound for reading makes the runtime silently unbind it), and everything is put back
with the output merger last. About thirty COM calls, once a frame, at the one draw that matters most.

---

### 2n. 🔴 Phase 5 — dropping a subscription is only safe if something else can name what it hid

`WL-007`. Subscribing to a ReShade event is what makes ReShade intercept that event **for the whole
process**. This add-on subscribed to `draw`, `draw_indexed` and `draw_or_dispatch_indirect`, and the
last two were never for finding anything — they were there so that `TAA draws = 0.00/frame` could
never be ambiguous between *a wrong shader hash* and *a missing event route*. Those are opposite
problems with opposite fixes, and an add-on that cannot tell them apart burns a test run doing it.

The price was ~5 900 events a frame at 3440×1440 and ~8 400 at 1720×720 — essentially every draw the
game issues, each one built and dispatched so a handler could do a load, a compare against a tiny
array, and a return.

**The question is answered four times.** The disassembly said both matched passes are plain
non-indexed `Draw` calls before a line of this code existed, and runs 1, 3 and 5 measured
`indexed=0 indirect=0` for both — run 5 with Phase 4 built and the upscale blit actually running
through the branch. So only `draw` is subscribed, and `[Debug] SubscribeAllDrawRoutes=1` restores
the other two for a game patch that ever needs them.

#### But the ambiguity it existed to kill has to be killed a different way

Two things ship with the saving, and without them it would be a straight trade of frame time for
diagnosability rather than a win.

**1. A column nobody is watching must not print a number.** An unsubscribed counter is
*structurally* zero. Printed as `indexed=0`, it reads exactly like the measurement that justified
dropping the subscription — so the evidence would appear to renew itself, forever, from a probe that
had stopped measuring. That is §17's rule and §22's rule meeting: a diagnostic reporting a value it
never measured, in a form that looks like confirmation. The line now says `NOT SUBSCRIBED`, in those
words, and says that it is not the same as measuring zero.

**2. A cheaper instrument replaces the expensive one.** The TAA shader is matched at **pipeline
creation**, which happens whatever route its draws later arrive on. So the hash being right is known
independently of the route, and:

> **"the TAA shader was matched, and not one of its draws has reached us in 1 800 frames"** is the
> signature of a patch moving the resolve onto a route we stopped watching — and nothing else.

That is exactly the one failure this trade can introduce, and it is otherwise completely silent: an
add-on that never sees the pass does nothing at all and looks identical to one that is switched off.
It warns once, always-on, never gated on the log level, and names the ini key that would prove it.
**One compare per present replaces ~6 000 dispatched events per frame.**

⚠ Registered from the first `init_device`, not from `register_events()` — that runs inside `DllMain`
under the loader lock, before the ini has been read, so the key is not knowable there. Same
constraint `register_scan_events()` lives with, same solution.

---

### 2o. 🔴 Third-party HDR add-ons — the hazard is the ALPHA CHANNEL, not the colour

§1f settles the *game's* HDR question: there isn't one, the chain is `R10G10B10A2_UNORM` end to end.
That is not the same as saying the mod is indifferent to HDR, because a player can add one — Windows
Auto HDR at the OS level, or a ReShade HDR add-on such as RenoDX in the same process as us. The two
are not remotely the same risk.

**Windows Auto HDR is a non-event.** It is an OS/driver post-process applied *after* Present. The
swapchain stays `R8G8B8A8_UNORM`, the TAA colour stays `R10G10B10A2_UNORM`, and our `hdr` flag stays
false — which is correct, since NGX's `IsHDR` means *"the colour I am handed is linear"* and it is
post-tonemap and gamma-encoded. Nothing we do is visible to it and nothing it does is visible to us.
The only interaction is one of quality: Auto HDR boosts highlights, so RCAS ringing on specular
edges becomes more visible. That is a Sharpness setting, not a compatibility problem.

**An in-process HDR add-on is a different matter**, and the interesting part is not the one that
looks dangerous. Such a mod does three things: upgrades render-target formats (`UNORM` → FP16),
replaces the tonemapper by shader hash, and puts the swapchain into scRGB. Taken in order of how
badly each can go wrong here:

#### 1. The tonemap's alpha is a motion-vector input, and replacing it is silent

`0x0B34EFD7` writes the TAA colour's **alpha**, from a full-res `R8_UNORM` mask at its `t7`, and
that alpha is the per-pixel *"this pixel has a velocity of its own"* flag. `mv_compose.hlsl:133`
reads it and **branches on it**:

```hlsl
const float alpha = g_colour.SampleLevel(g_linear, uv_unjittered, 0.0).w;
const float flag  = (depth < 0.005) ? 0.0 : alpha;
if (flag > 0.0)  { /* the object's own velocity, from the game's t5 */ }
else             { /* reproject from depth and the camera matrix   */ }
```

A replacement tonemapper writing `float4(colour, 1.0)` — the most natural thing to write — sets that
flag **everywhere**. Every non-sky pixel then reads `t5`, which covers *moving objects only* and is
zero for static geometry (§1d), so the world gets no motion at all while the camera moves and the
frame smears on pan. Alpha dropped to `0` is the milder mirror image: static geometry stays correct
and vehicles and people ghost.

> **Neither has a counter.** The compose dispatch runs, motion decodes, delivery succeeds, every
> number in the report is perfect, and the only symptom is in the picture — where it looks exactly
> like a motion-vector sign error, which is a diagnosis this family has already paid for once (§2k).

`WL-008` watches for it: the tonemap hash is checked at **pipeline creation** and nowhere else, and
a warning fires if the TAA shader was matched while the tonemap was not — the TAA matching proves
the shader set is being hashed, so the tonemap's absence means something replaced it. It is
deliberately **not** a `shaders::Kind`: a Kind enters the tracked-handle array and therefore the
per-draw path, to answer a question pipeline creation answers completely.

#### 2. ✅ The `hdr` flag needed TWO facts, and a format is only one of them — fixed in `WL-009`

`WL-008` set it from `color_desc.Format == R16G16B16A16_FLOAT`, one line. Format-following is what
§2c's lesson bought and it is right for everything downstream — the NGX output format, the delivery
copy, RCAS's paper-white path all follow the chain rather than a constant. **But NGX's `IsHDR` is a
claim about an ENCODING, and a format is a container.**

That is not a hypothetical any more. It is what the `WL-008` witness caught on its first run:

```
  swapchain    R16G16B16A16_FLOAT, colour space scRGB (linear)
  TAA colour   upgraded to FP16
  the tonemap  0x0B34EFD7, UNTOUCHED
```

An HDR add-on built for the Assassin's Creed titles applies its **generic format upgrade** to this
game and cannot apply its **hash-keyed tonemapper replacement**, there being no Wildlands profile in
it. Format alone said "linear"; the values were still gamma-encoded and display-referred.

> ### ⚠️ CORRECTED 2026-09-07 — the second half of that paragraph is FALSE for the add-on people
> ### actually install, and §2q replaces it
>
> *"There being no Wildlands profile in it"* was inferred from one log line reading `the tonemap
> 0x0B34EFD7, UNTOUCHED`, and it is the wrong reading. The add-on on Nexus for this game is
> **`renodx-anvilnext2.addon64`** — the **engine**-level AnvilNext 2 profile — and its binary
> contains this game's tonemap hash *and* this game's TAA hash as replacement targets. `UNTOUCHED`
> did not mean "RenoDX has no profile for this pass". It meant **"we hashed that pipeline before
> RenoDX swapped it"**, which is a statement about load order and not about coverage.
>
> The rest of the paragraph stands, and the conclusion it feeds — that the `hdr` flag needs an
> encoding fact and not just a format — is unaffected and still correct. **§2q has the measured
> replacement, the disassembly, and what it changes.**

```cpp
const bool colour_is_fp16 = (color_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
const bool game_tonemap   = status::game_tonemap_present.load(std::memory_order_relaxed);
const bool hdr            = colour_is_fp16 && !game_tonemap;
```

**The game's own tonemap still being in the pipeline is positive evidence that the values are still
encoded**, whatever container they sit in — `0x0B34EFD7` is where the filmic curve, the `pow` by
`cb5[11].w` and the hard clamp to 1.0 live, and nothing else in this chain can linearise them. So
the second fact is free: it is already being watched for reason 1 above.

Two properties make this safe rather than clever. It **fails toward the game's own truth**, which is
SDR — `game_tonemap_present` defaults to `false` meaning *"not seen yet"* rather than *"replaced"*.
And the FP16 term means that **on an unmodified install the expression cannot change an outcome
either way**, so the change is inert without an HDR add-on present. `WL-008`'s always-on format
witness stays, and a second always-on line names the FP16-but-encoded case in the terms that matter
to whoever hit it.

⚠ **This does not repair that configuration and nothing here can** — the breakage is in the
presentation chain, before and after us. What it fixes is the part that was ours.

#### 3. Shader replacement versus our hash gate

Identification is CRC-32 over the DXBC blob at pipeline creation. If another add-on substitutes
bytecode for a pass we match, our hash misses and the mod quietly does nothing — the
fail-toward-vanilla contract working exactly as designed, presenting to the player as *"DLSS stopped
working when I installed the HDR mod"*. Unlikely to reach the TAA resolve, which such mods have no
reason to touch, but it is the shape that failure would take.

#### What is already safe by construction

- **Format-following throughout** (§2c), with the always-on delivery-format mismatch warning as the
  backstop if the chain ever becomes inconsistent.
- **RCAS has an HDR path** — `is_unorm()` selects paper white 2.5 for float formats.
- **Phase 4's key is format-agnostic where it matters** (§2m): it compares the blit's source format
  against the *TAA's own* format rather than a constant, so a consistent chain-wide upgrade keeps
  matching.
- **The swapchain going scRGB does nothing at all.** `status::hdr_backbuffer` is written and never
  read.
- **The fork keeps `RESHADE_ADDON=2`** precisely so other add-ons can coexist. One practical note
  for the mod page: install the HDR add-on as an `.addon64` *beside* our `dxgi.dll`, not as its own
  replacement `dxgi.dll`; if it does replace it, check our log's line 3 still reports add-on API 20.

**The ten-second field test, and it needs no log:** stand still, look at a road, pan the camera. If
the world smears while a walking NPC stays sharp, that is the alpha flag stuck at 1.

---

### 2g. Instruments added

| what | why |
|---|---|
| `TAA via draw / indexed / indirect` | Odyssey's TAA reaches an add-on *only* through `draw_or_dispatch_indirect`; Wildlands' *only* through `draw`. All three routes stay subscribed and count separately, so "TAA draws = 0.00" can never be ambiguous between a wrong hash and a missing route. Once the field data says so, dropping the other two subscriptions (~10 300 events a frame) becomes a change with a measurement behind it |
| one-shot TAA topology dump | prints every SRV, both RTVs, both cbuffers with their sizes, and the context type, from the actual bindings on the user's machine. The cheapest possible check on the whole of §1 |
| `[Debug] DumpCBuffers=N` | prints the whole 320-byte TemporalAA cbuffer as floats. Not how the jitter offset was found — the bytecode was — but how a patch that MOVES it gets diagnosed from a log instead of from an unattributable wobble |
| `[Debug] MotionClamp` | the game discards velocities longer than 5 % of the screen per frame; a zero motion vector asserts "history is directly underneath me", which for a fast mover is the one thing it is not. Live control rather than a decision, because no run has answered it |
| delivery format mismatch, always-on | the one failure that is otherwise completely silent (§2c) |
| `cb writes` broken out by route, plus `fprint-rejected` | §2i. Run 1's `map writes=0` could not distinguish "the write route is wrong" from "the fingerprint is wrong" from "nothing is running". These three fields make each of those a different line |
| `jitter value: last ±x / ±y \| largest this interval` | the value, not just the count. `own=N` with a flat `0.000` is a measurement that this game does not jitter - a completely different finding from run 1's `own=0`, and one nothing else in the log could state |
| `resolution: rendering WxH into a WxH swapchain` | says plainly, in every interval, that the game is scaling the frame up and this mod is not. Phase 4's precondition, visible without arithmetic |
| `[Debug] ScanScaling` + `scan:` | §2j. Names the pass Phase 4 has to take over, by CRC-32, and states its own null when it finds nothing |
| `jitter seq (last 16 frames, oldest first)` | sixteen CONSECUTIVE values. The report's own period is even, so a single sample per interval can only ever observe the even-indexed phases and cannot tell a 2-phase pattern from a 4-phase one — §2k. A diagnostic's sampling period is part of the diagnostic |
| `jitter prevBias … MATCH / NO MATCH` | whether the engine cancels jitter out of its own velocity buffer, or leaves an alternating half-pixel error in our dynamic-object motion vectors. The second suspect for a wobble seen only in motion, and the only thing that separates it from the first |
| `jitter transform: N (label)` | which sign convention produced each interval, flagged when it moved inside one. A sweep whose log does not say this cannot be read afterwards, and the confounded intervals are the ones that look best |
| `composite draws=N (of which upscale-blit M)` | attributes `known` / `larger` to a shader rather than to "one of the two that share the branch" |
| `upscale: mode= \| blit inspected= matched= redirected= \| evaluate ok= failed= \| no-entry=` | §2m. Four counters because the gaps between them are four different failures: the draw not reaching us (event route), reaching us and failing the seven-part key (the `upscale blit:` line names which condition), matching with no capture waiting (benign — the game's own resolve ran), and matching with a capture NGX would not evaluate |
| `upscale blit: t0 WxH fmt=N -> target WxH \| render= display= \| …` | one line per distinct topology, naming the condition that failed. "Not matched" on its own is four problems with four different fixes |
| `chain: tonemap 0x0B34EFD7 <found\|NOT FOUND> \| TAA colour fmt=N (<as measured\|UPGRADED>)` | §2o. Both halves are what an in-process HDR add-on changes, and both are otherwise silent: the tonemap is where the TAA colour's alpha comes from and `mv_compose` branches on it per pixel; the format is what the `hdr` flag handed to NGX is derived from. Printed every interval, both sides, so "found nothing" cannot be confused with "never ran" |
| `TAA via draw=N \| indexed and indirect NOT SUBSCRIBED` | §2n. From `WL-007` the other two routes are unsubscribed by default, and a structural zero in those columns would have read exactly like the measurement that justified dropping them |
| the always-on TAA-route warning | §2n. Replaces the two dropped subscriptions with one compare per present: hash matched at pipeline creation + zero draws in 1 800 frames names a moved pass, and nothing else does |
| `upscale-blit via draw / indexed / indirect` | Phase 5's safety catch. Dropping `draw_indexed` is the largest saving available (~8 900 draws a frame); doing it while Phase 4's consumer arrives on that route would make the upscaling pass invisible, silently, and only once Phase 4 was built |

---

### 2q. 🔴 RenoDX AnvilNext2 — read out of its binary, offline, before a single test run

**The add-on is `renodx-anvilnext2.addon64`, "RenoDX for Anvil Next 2 Engine", built 2025-06-15.**
It is the **engine**-level profile, covering **Wildlands, AC Unity and AC Syndicate** from one
binary — which is why it has a Wildlands profile at all, and why §2o's "no Wildlands profile in
it" was wrong. ⚠ It is **not** the add-on used on Origins or Odyssey; those have their own separate
RenoDX HDR mods, so nothing in §2q transfers to the sibling repos without re-deriving it from
*their* add-on's binary. Its source is not published: the fork the Nexus page points
at has no `anvilnext2` folder at that tag, on that branch, or anywhere in its tree. **None of what
follows needed it.** The binary is the ground truth, and this project already holds the game's own
bytecode by hash — so both sides of the comparison were available offline.

#### What it does to our two passes

| | |
|---|---|
| **hash function** | `compute_crc32` over the whole DXBC blob — **the same function over the same bytes as this mod**, so its hashes and ours are directly comparable. Confirmed from `src/utils/shader.hpp` at `nightly-20250615`: `compute_crc32(desc.code, desc.code_size)` |
| **targets** | 23 embedded replacement shaders keyed by 25 target hashes, found as `mov [rbp+disp], imm32` immediates emitted twice each by `CreateCustomShader(hash, …)`. Two of the 25 are ours |
| **`0x0B34EFD7` the tonemap** | → replaced by **`0x8EA4C7E2`** |
| **`0xB7909055` the TAA resolve** | → replaced by **`0x6970B92A`** — *the pass this mod matches on to capture the frame* |
| `0x4671BB12`, `0xC07F32E0` | not targeted |

Pairing was settled by **disassembly, not by size**. The TAA replacement declares an identical
resource set — `t0`/`t2`/`t5`, `s10`/`s12`, `CB1[161]`, `CB5` — and runs the same instruction
skeleton (the `gather4` on `t2`, the reciprocal of `r4.z`, the same `max` chain, the same `sample_l`
quad on `t0`), 161 lines against the game's 150, differing otherwise only in register allocation:
a decompile-and-recompile of the original. The tonemap replacement is the game's declarations
*exactly*, plus one addition — `dcl_constantbuffer CB13[6]`, RenoDX's own settings buffer at `b13`.

#### ✅ The hazard §2o ranked first does not fire, and that is measured rather than hoped

§2o.1 is about the alpha: `0x0B34EFD7` writes the TAA colour's alpha from an `R8_UNORM` mask at its
`t7`, `mv_compose.hlsl` **branches** on it, and a replacement writing `float4(colour, 1.0)` would
send the whole frame down the object-velocity path with every counter in this mod still perfect.
That is the failure mode. **This add-on does not commit it.**

```
game TAA      mad     r1.w, r7.w, l(0.250000), r0.y     ; mov o0.xyzw, r1.xyzw
renodx TAA    mad_sat r0.w, r7.w, l(0.250000), r5.y     ; mov o0.xyzw, r0.xyzw
```

The only difference is the **saturate**, and `mv_compose` tests `flag > 0.0` — clamping to `[0,1]`
cannot move a pixel across that boundary, because a negative alpha already failed the test and a
value above 1 already passed it. The tonemap pair is closer still: both sample `t7.yzwx` with `s10`
into `r1.w` at the same instruction, and both end `mov o0.xyzw, r1.xyzw`. RenoDX rewrites `r1.xyz`
and never `r1.w`.

> **Neither replacement touches the velocity flag.** The profile was written carefully. That
> retires the hazard this file has spent the most words on, and it moves the whole question onto
> §2o.2 (the `hdr` flag) and §2o.3 (the hash gate) — which are the same question asked twice,
> because which of them bites depends entirely on **load order**.

#### 🔴 The open question is load order, and it is not answerable from a binary

Both add-ons hook `create_pipeline`. Whichever ReShade calls first decides what the second one
hashes, and there are only two outcomes:

| order | what we hash | consequence |
|---|---|---|
| **we hash first** | the originals `0xB7909055` + `0x0B34EFD7` | we match, capture, and DLSS runs — **but `game_tonemap_present` is then `true`, so `capture.cpp` derives `hdr = false` over pixels RenoDX has already made linear scRGB.** We tell NGX "gamma-encoded, display-referred" about linear HDR. Geometry right, colour wrong |
| **RenoDX hashes first** | the replacements `0x6970B92A` + `0x8EA4C7E2` | our TAA gate misses, and the mod does nothing at all — §2o.3's fail-toward-vanilla, presenting as *"DLSS stopped working when I installed the HDR mod"* |

The user's report of the earlier attempt — *"game launched and gameplay rendered but it was all
wrong, various colors and shape"* — is the **first** row's signature, not the second's: the second
would look like the game plus RenoDX HDR and nothing else. And the log line that produced §2o's
wrong inference, `the tonemap 0x0B34EFD7, UNTOUCHED`, says the same thing — we saw the original,
so we were first.

⚠ **Both of those are user report and a log from a different add-on build. Neither is a
measurement of this one.** `WL-013` measures it: the two replacement hashes are watched at pipeline
creation exactly as the originals are, so an original seen means we were first, a replacement seen
means they were, and a `GetModuleHandleW` probe on the add-on's own module name makes "RenoDX
absent" impossible to confuse with "RenoDX present and we missed it". Three states, three
instruments, and the interval line names whichever one holds — including the fourth state nobody
predicted, both orders occurring for different pipelines, which would make every hash-derived
conclusion in this section unsafe.


---

## 3. Open, and what closes it

| # | question | how it closes |
|---|---|---|
| 1 | ~~Does the whole of §1 hold on the user's machine and driver?~~ | ✅ **closed by run 1: yes, exactly.** Every SRV slot, both RTVs, both cbuffer sizes, `context is IMMEDIATE`, and `TAA via draw=120 indexed=0 indirect=0`. One thing it added: the game's sampler at s10 is **point**-filtered and clamped, which no trace could have said |
| 2 | ~~Is the jitter live and resolving?~~ | ✅ **closed by run 2: YES.** `own=120 fallback=0 unresolved=0`, `cb writes=120 (map=0 update=120 updcmd=0)` — one `UpdateSubresource` a frame, every draw resolving to its own bound buffer. What it reads is a 2-phase diagonal, which opens question 8. Historical: **run 1 said NO, and it never had been.** `own=0 fallback=120 unresolved=120` with `map writes=0`, all session - the game writes that buffer with `UpdateSubresource`, not `Map`. §2i. **Reopened as (2b) until run 2 confirms the fix.** Note that `DumpCBuffers` could not have helped: it only fires on a *resolved* buffer, so it was unreachable behind the very bug it would have diagnosed |
| 2b | Does the `UpdateSubresource` shadow resolve, and is the value a real jitter? | **Run 2.** `cb writes=N (map= update= updcmd= fprint-rejected=)` names the route or names the fingerprint; `jitter value:` says whether the number is a sub-pixel offset or a flat zero |
| 3 | ~~Does `mv_compose` produce correct motion?~~ | ✅ **closed by run 1: yes.** `motion dispatched=120 decoded=120`, and the user reports no smearing on pan and no trailing while driving - the one question the log cannot answer, answered by eye |
| 4 | ~~Does `Supersampling` accept values below 1.0?~~ | ✅ **closed, 2026-08-19: yes.** The game exposes it as a Resolution Scale in its own video options, exactly as Origins and Odyssey do. Phase 4 is possible |
| 5 | ~~Which pass is the upscale consumer at reduced resolution?~~ | ✅ **closed by run 2: `0xC07F32E0`**, named by the scanner and read out of its own 440-byte disassembly — two samples at the destination's UV and a depth write, so the sampler does the scaling (§2l). Its **pairing key** is still open and is now question 7. Historical: **it is NOT `0x4671BB12`.** At 0.5 that shader ran 360 times an interval, 1720x720 -> 1720x720, `larger=0` throughout. A D3D11 copy cannot resize, so what remains is a draw or a dispatch. **Run 2** with `[Debug] ScanScaling=1` names it by CRC-32 (§2j). The key still cannot simply be relaxed - §2f |
| 6 | Reflex cost and benefit on this engine | a later run, exactly as Odyssey's §7b did it |
| 9 | ~~Is the HUD drawn AFTER `0xC07F32E0`?~~ | ✅ **closed by run 5: yes.** The user played at 50% and 80% and reported the picture good with no comment on the HUD, which is what a crisp untouched HUD looks like from the other side. That is user-report evidence, one rung below a trace — but it agrees with all three structural arguments and nothing contradicts it. Original reasoning: **run 5.** Three things say yes and none says no: the pass carries `SV_Depth`, and the only reason to upscale a depth buffer is something that still has to depth-test against the world; its source is `R10G10B10A2_UNORM`, the post chain's format, not the `R8G8B8A8` UI layer; and at 100% the trace draws the entire UI at display resolution *after* the post chain (`i=35829` onward). If it is wrong the symptom is unmissable — a soft or eaten HUD — and `Upscaling=0` is one tick box away |
| 7 | ~~Is `0xC07F32E0`'s `t0` a texture we watched the TAA write?~~ | ❌ **closed by run 3: NO — it is the post chain's output.** `known=0`, `larger=120/120`, `1.00` draws a frame. **And the answer turned out not to matter**: `WL-006` does not track that texture's identity at all, it upscales whatever the draw was about to sample and hands the same content back at display resolution, on a seven-part key that is stronger than the one it replaces (§2m). Historical: `WL-003` matches the shader so `known` / `unknown` / `larger` see it; the redirect stays inert in DLAA. `unknown` means Phase 4 must track the post chain's output the way TAA outputs already are — not that the key can be weakened (§2f) |
| 8 | ~~Which sign convention does NGX want, and is the 2-phase pattern usable at all?~~ | ✅ **closed by run 4: NGX wants `-cb5[12].xy`**, shipped in `WL-005`. The 2-phase pattern limits reconstruction but the sign still matters — wrong, it wobbles. Preset F measured worse than K. ⚠ **Run 3's answer to this question was wrong** and is corrected in §2k. Historical: §2k. If all four of 0–3 wobble and forced zero does not, the pattern itself is the problem and the next axis is the preset — F is a different network generation and consumes a different set of inputs |
| 10 | ~~Does this engine expose a scene cut in the TAA cbuffer at all, and if so in which float?~~ | ❌ **closed by run 5: NO, and there is no float to find.** `cb churn: f52=1 f57=1 f62=3 f63=3` — all four are elements of the previous view-projection matrix, and the TAA's disassembly accounts for every float in the buffer: sizes (44–47), jitter and history bias (48–51), the matrix (52–67), a prev-frame UV scale (68) and the game's blend weights (72–73). No per-scene constant exists here, so the AC siblings' `f[28..31]` has no analogue and no index range could have been filled in. **The profile refuted the plan it was collected for**, which is the only way that could have been established. `WL-017` keys on the matrix's DISCONTINUITY instead |
| 11 | With RenoDX AnvilNext2 loaded, which add-on's `create_pipeline` runs first? | **`WL-013`, arm B.** It decides everything: first means we match the originals and DLSS runs on linear scRGB while `hdr=false` calls it gamma-encoded; second means our TAA gate hashes `0x6970B92A`, misses, and the mod is inert. §2q has the four answers the `renodx:` line can print and what each one selects. **Not answerable from either binary** — it is a property of ReShade's handler order in this process, so it is measured or it is guessed |

**Known-unfixable, carried across as documented rather than chased:** transparent particles ghost
(no motion vectors exist for them, B10); screen-edge smear on pan is history starvation and needs a
guard band only the game can render; the NGX D3D11 evaluate's internal GPU sync is structural to the
no-DXVK constraint (B11) and is the price of not requiring DXVK, not a bug.

---

## 4. Provenance

| | |
|---|---|
| ported from | `AC Odyssey DLSS`, build `ODY-006`, 2026-08-19 |
| first Wildlands build | `WL-001` - run 1 passed, 2026-08-19 |
| current build | `WL-002` |
| recon trace | `recon\TraceDump_2026-08-18_03-38-04.jsonl` (moved out of the game folder 2026-08-21) |
| recon bytecode | `shadercontainer_engine_win64_f.dll`, via `tools/extract-shaders.py` |
| ReShade add-on SDK | v6.8.0, API version 20, BSD-3-Clause OR MIT, vendored in `external/reshade/` |
| ReShade fork patch | `reshade-fork/patches/0001-minimal-gui.patch`, UI removal only |
| DLSS SDK | `C:\Claude\dlss-sdk`, not redistributed |
| RCAS | implemented from AMD's published FidelityFX FSR1/FSR3 description, MIT |

The first commit in this repository is the **verbatim** Odyssey tree, so `git diff a706d2b..HEAD` is
an exact statement of everything the port touched.

---

## 5. Scene-cut history discard, and the motion-vector reprojection guard (2026-09-03)

Two changes landed together, both found on the **AC Origins FSR-FG sibling** and both present in
this project as well. Recorded here so a future session finds the code referenced rather than
stumbling on it. Full write-ups: `dlss-modding` **B34** and methodology **§25**.

### 1. `InReset` was never set — DLSS carried history across every scene cut

`dlss::EvaluateParams::reset` had been declared since this project was written, documented
*"history discard (resolution change, cut)"*, and wired through to NGX's `InReset` — **and nothing
ever assigned it.** Four sibling projects had the same bug simultaneously. The symptom is a
one-frame ghost after a loading screen or an area change, which reads as the upscaler being flaky.

**What was added**

| where | what |
|---|---|
| `interception.cpp` | `detect_scene_cut()` beside `resolve_jitter`, reading the TAA cbuffer shadow that is already kept for the jitter |
| `interception.cpp` | `resolve_jitter` gained an `out_scene_cut` parameter; the flag is threaded to `capture_taa_draw` |
| `capture.cpp/.h` | `Pending::scene_cut`, and `params.reset` is finally assigned at the evaluate |
| `config.cpp/.h` | `[Debug] DlssResetOnCut`, default 1 |
| the periodic report | `SCENE CUTS n \| cb churn: fN=...` |

**Why the detector reads the cbuffer shadow.** It is free and it lands on the **right frame** — no
readback, no latency, no new GPU work. A cut detector even one frame late has missed the only frame
it was for.

**Why it rides the `Pending` entry** rather than a global: the evaluate runs frames after the
capture, so the discard has to land on the evaluate for *that* frame.

⚠ **This is a per-evaluate flag on an existing feature. It creates and destroys nothing** — a
distinction that matters wherever the enable/disable path (which *is* feature create/destroy) is the
unstable one.

🔴 **Compare the RAW cbuffer constants, never a value derived from them.** On the sibling project the
far-depth threshold `(f28-f29)/(f30-f31)` read *identically* on both sides of a loading screen while
`f29` and `f31` both moved — the ratio landed back on the same number. Comparing the derived value
would have made that transition invisible. (methodology §25.2)

**The `cb churn` line is not decoration.** It tallies every cbuffer float that changed materially,
so one session names the right floats **on the next game**, where the indices will be different.
Measured on the sibling: two floats of thirty-two were the clean signal, two changed every single
frame, four were motion-correlated, two never moved.

### 2. The motion-vector reprojection divide was unguarded

The camera-reprojection path divided by a clip-space `w` with no guard. Measured on the sibling at
up to **122,139,932 px** of motion along a line where the vector flips sign — a pole — during a fast
camera pan. **DLSS consumes that buffer**, so it went straight into the network.

Two guards were added to the compute shader:

- **the `w` test**, using the predicate with physical meaning rather than an epsilon;
- **a magnitude backstop** — beyond 1.0 UV it is not a motion vector whatever produced it, and a
  history sample a full screen away is unusable to DLSS regardless.

🔴 **Do not "improve" the `w` test into an absolute epsilon.** That was tried on the sibling
(`abs(prev_w) < 1e-5`) and rejected **exactly 0.0000% of every window across three sessions** while
the defect was still producing 1.2e8-px vectors: `w` carries world units, and a scale-free constant
cannot bound a quantity that has a scale. (methodology §25.1)

On the sibling the backstop is the guard that actually fires, and it fires **at scene cuts** — where
the previous camera has no relationship to this one and no per-pixel test can know that.

### 🔴 On THIS game the cut detector is deliberately INERT — read this before "fixing" it

The plumbing is complete and correct; only the two indices are missing. Wildlands' TAA cbuffer is a
**different engine's layout** — 80 floats rather than the Assassin's Creed titles' 32, jitter at
`[48..49]` rather than `[12..13]`, and no field yet identified as a per-scene constant. Porting the
AC indices here would be exactly the mistake `dlss-modding` methodology §21 is about: inheriting a
constant instead of the method that produced it.

So `k_cut_count` in `detect_scene_cut` is **0**, the cut test is compiled out with `if constexpr`,
and `SCENE CUTS` will always report 0. **What ships is the measurement.**

**To finish it:** play one session and read the `cb churn: fN=...` line. Look for floats that change
**1–2 times at a transition and zero times otherwise** — cross a loading screen and an area boundary
so there is something to see. Then set `k_cut_first` / `k_cut_count` and the fix switches on. On the
AC sibling two floats out of thirty-two qualified; two changed every single frame and four were
motion-correlated, so an "any float changed" detector would have fired constantly.

**The reprojection guard, by contrast, IS live here** — and on this game it was a correction rather
than an addition. `mv_compose.hlsl` already had `if (abs(pw) < 1e-8)` under a comment reading *"a
zero or negative w is behind the previous camera"*. The comment describes the right predicate and
the code did not implement it: `abs()` let **every negative `pw` straight through**. It is now
`pw <= 0.0`, which is what the comment always said, plus the magnitude backstop on both paths.

## 6. The vignette is baked into DLSS's input — moved after DLSS (WL-020, 2026-11-13)

**Found in AC Origins** (`AC Origins DLSS (DXVK)` DECISIONS §59-§61), where a capture of DLSS's real inputs showed
a screen-fixed brightness gradient and Thrayant's run settled it: *"Smearing is completely gone now so it was the
vignette effect."* Ported here at his request, **re-derived from this game's own bytecode** (methodology §21).

- **The cause here:** the tonemap `0x0B34EFD7` (`recon/shader_0B34EFD7.asm`, `Wildlands DLSS`), which writes the TAA
  colour, darkens the scene before its tone curve:
  `d = (u - 0.5, min(v - 0.5, 0))`, `V = pow(max(1 - dot(d, d), 0), cb5[1].x)` — horizontal everywhere, vertical only
  in the **top** half — then `max(scene*V - 0.004, 0)`, the curve `s(3.2s+0.5)/(s(3.2s+0.5)+1.06)`,
  `pow(·, cb5[11].w)`, `+cb5[11].y`, contrast `cb5[11].z`, saturation `cb5[12].xy` (the `cb5[13].x == 0` branch;
  cb5 is 224 bytes, its own buffer). Screen-fixed, so every pixel changes brightness as it crosses the screen and
  no motion vector says so; DLSS's transformer presets (J/K) lag it.
- **The fix:** `src/vignette.*`, `src/shaders/vignette.hlsl`. The tonemap is now `Kind::tonemap` (it used to be
  watched at pipeline creation only). At its draw — immediate context, §1b — with the mod enabled, DLSS available
  and a successful evaluate in the last 0.5 s, and the pass writing a UNORM target: cb5 is copied twice (its D3D11.1
  window honoured), bytes 16-19 of one copy zeroed, the draw issued by us with that copy and the game's binding
  restored (the original is skipped). After the evaluate, before RCAS, one compute pass re-applies the vignette by
  **inverting the game's own grade** — there is no LUT here, and every step but the clamps has a closed-form inverse
  (saturation preserves Y, so it falls to a fixed point; the curve is a quadratic):
  `out' = out + grade(invert(out) * V) - grade(invert(out))`, with the parameters from the unmodified cb5 copy. The
  SRV over DLSS's output is created there, not borrowed from RCAS (the Origins DXVK build's S6-062 bug).
- **Verified offline** (`D:\Claude-data\dlss-edge\bin\wltest.exe`: the game's tonemap transcribed line for line
  from the asm as the oracle, the mod's own compiled shader as the subject, R10G10B10A2 like the game): at gamma
  1/2.2, contrast 1, saturation (2, 0.2) the re-applied edges are **0.06/255** mean (max 0.7) from the game's, vs
  27.8 without the vignette; top corners 0.05 vs 58.0. Over a grid of exponent 1-4, brightness ±0.03, contrast
  0.9-1.15, gamma 0.45-0.6 and four saturation settings the worst region mean is 1.03/255; **where contrast > 1 clips
  highlights in the un-vignetted image** the scene value is lost and those pixels come out up to ~45/255 darker than
  the game's at the edges (information, not maths). The poison arm (exponent 0 in the copy) reproduces "no
  vignette" exactly.
- **Left as shipped, on purpose:** RenoDX's tonemap replacement `0x8EA4C7E2` (not matched; §2q) and any FP16 chain
  (the format gate); an indirect draw of the tonemap (never seen; it is a plain `Draw(6)`).


## 7. The AC Origins particle fixes do not port: Wildlands' transparents are half resolution by design (2026-11-13)

Thrayant asked for AC Origins DLSS (DXVK)'s particle fixes (S6-066..S6-070: per-texel particle shaders run per sample;
the transparency pass given the TAA jitter) to be ported here. Recon, offline (no build changed):

- **Same first step, different second step.** Like Origins, Wildlands draws transparents into a half-resolution
  4x MSAA FP16 target (1720x720 at a 3440x1440 render, with a 1720x720 4x MSAA depth; trace
  `recon/TraceDump_2026-08-18_03-38-04.jsonl`, draws i=24703-24714, additive BLEND_FACTOR/ONE, cb slots 1 and 2).
  But Origins then **de-interleaves** it (each sample becomes one full-resolution pixel), so per-texel shading
  there meant visible 2x2 blocks and per-sample shading restored full resolution. Wildlands **resolves** it:
  `0xD1D463D1` (i=35619, viewport 1720x720) reads the MSAA colour and depth and writes a 1720x720 FP16 colour + a
  1720x720 R16G16; `0x31CAE1BE` (i=35623) filters that at 1720x720; `0x8E587008` (i=35627, viewport 3440x1440,
  dual-source blending, colour + SRC1 transmittance) composites it into the full-resolution scene; the TAA
  (`0xB7909055`) follows at i=35649. Four samples become one half-resolution pixel, so shading them per sample
  would be averaged away: fix 1 has nothing to act on.
- **The jitter (fix 2) is moot at half resolution:** Wildlands' 2-phase jitter moves the full-resolution grid by up
  to half a pixel = a quarter of a transparency texel, under a half-resolution filter and an upsample. In Origins
  the jitter was worth ~10% of the smoke error ON TOP of full-resolution shading (its harness); here it would buy
  nothing visible. Its PassParams layout also cannot be read offline: `shadercontainer_engine_win64_f.dll` ships
  its 1932 shaders WITHOUT reflection (no RDEF), and the transparency shaders above are not in it (loaded from the
  .forge archives at run time).
- **What would help, and what it would take:** full-resolution transparents means re-sizing the whole chain (the
  MSAA colour and depth targets, the draws' viewports, the resolve, the filter and the composite) - a new feature,
  not a port, and the game renders them at half resolution with its own TAA too: this is the game's look, not a
  DLSS fault. First step if Thrayant wants it: a build that dumps the chain's shaders (`0xD1D463D1`, `0x31CAE1BE`,
  `0x8E587008` and the draws') at init_pipeline during one session, to read what the resolve and composite need.

## 8. AC Origins S6-071/S6-072 (PQ -> linear for DLSS, 10-bit output) do not apply here (2026-11-17)

Thrayant asked for AC Origins DLSS (DXVK)'s latest fixes to be ported "if relevant": S6-071 (preset K ghosted behind
things on pans because the HDR scene was 8-bit PQ handed to DLSS as LDR; now decoded to linear, IsHDR +
AutoExposure) and S6-072 (the result re-encoded at 10 bits, since 8-bit PQ keeps 18 levels between 100 and 200 nits),
plus anything else since the vignette fix. Checked offline, nothing built:

- **The PQ fix has nothing to act on.** Wildlands has no HDR output mode (§1f): the tonemap
  `0x0B34EFD7` ends in a gamma encode, so DLSS's colour is display-referred SDR - exactly what NGX's LDR mode expects.
  Thrayant's install has no HDR add-on: the game-folder log reads `renodx: module=not loaded ... no HDR add-on loaded -
  we matched the game's own shaders`, `TAA colour fmt=24` (R10G10B10A2_UNORM), and the feature is created with flags
  0xA (MVLowRes | DepthInverted, no IsHDR). With RenoDX AnvilNext2 the TAA colour becomes FP16 linear scRGB and
  `hdr` follows it (§2o.2, §2q) - also linear, also no PQ.
- **10-bit is already the case.** The game's chain is R10G10B10A2_UNORM from the tonemap on, and the NGX output
  follows the delivery target's format (§2c), so DLSS's result is already 10-bit.
- **The rest since the vignette fix:** the particle fixes do not port (§7); ANR FG was removed in Origins;
  FG preset C is a frame-generation setting and this mod has no frame generation. Origins' measurements of the same
  sweep (DLSS 310.9.16 = bit-identical K weights; mip bias -2 right) hold here too: same DLL, same formula.
- **If K ghosts in Wildlands anyway:** that would be a different cause (K trusts history more than L - Forza Horizon 5
  shows it natively); the first check here is the velocity flag in the TAA colour's alpha (§2o.1's ten-second field
  test), then a capture. Nothing reported so far.

## 9. The smear behind the car at night: DLSS's LDR mode at night, fixed by an adaptive exposure (WL-021, 2026-12-06)

**The report (Thrayant, three night screenshots driving the armoured truck, DXVK build `WLD-004`, preset K, 80% scale):**
"ghosting (smear) behind the car" - the most distracting artifact. Brightened, the screenshots show the light the
truck carries over the road (its moon shadow, contact AO, the red tail-light pool, the headlight cone) dragged
backward; 40% of the lower half of screenshot 1 is exactly RGB 0 (the game's own black crush at night).

**The cause (VERIFIED offline, in-game HYPOTHESIS until his run):** that light moves with the truck; the road under it
is static, so its motion vectors (correct for the SURFACE) say "the history is here" and carry the old lighting
along. The game's own TAA cannot show it: `0xB7909055` is a 2-frame average (current + reprojected previous, 3x3
clamped) except on high-contrast or depth edges (§1c, the `r0.x` gate), so a lighting change lags half a frame.
DLSS accumulates long history and must REJECT the stale light, and preset K does that on brightness differences -
which at night, in the display-referred LDR values this game hands it (§1f; most of the frame in the bottom few
percent of the range), are too small. K is 14x its own no-history floor in the trail; F and L are not.

**Found by a ground-truth harness, `D:\Claude-data\wl-ghost`** (D3D11 + NGX 310.9.1, the game folder's DLL): a chase
camera drives a night road behind a box truck carrying a moon shadow, AO, headlights and tail-light pools; Wildlands'
inputs (R10G10B10A2 through the tonemap's own curve, reversed-Z depth, render-res MVs with MVLowRes, the 2-phase
+-0.25 jitter, 80% scale, mip bias log2(0.8)-1); a 4x4-supersampled unjittered truth; error in 8-bit display units over
the lower screen ("road") and over the TRAIL mask (ground whose car-carried light changed visibly in the last 6
frames). Arms, preset K at night unless named (road / trail):

| arm | road | trail | |
|---|---|---|---|
| LDR (shipped through WL-020) | 0.375 | 1.013 | the smear: brighter than truth behind the truck |
| InReset every frame (no history) | 0.112 | 0.072 | the spatial floor - the trail is all history |
| preset F / L / M, LDR | 0.157 / 0.095 / 0.097 | 0.247 / 0.077 / 0.071 | the preset's history trust (B36) |
| gamma decoded to linear + IsHDR + NGX AutoExposure | 0.183 | 0.165 | worse than LDR in the dark-weighted metric (sqrt space 1.57 vs 1.40) - rejected |
| display values + IsHDR, exposure 1 / 4 / 16 | 0.206 / 0.160 / 0.149 | 0.346 / 0.176 / 0.138 | the lever: the same values, scaled for the network |
| display values + IsHDR + NGX AutoExposure | 0.147 | 0.137 | right at night, but daylight 1.118 vs LDR 1.073 |
| **display values + IsHDR + ours: exposure = 1.0 / mean display luma, 1-32, eased 0.1** | **0.147** | **0.137** | **shipped** |

Ours across light levels (LDR -> ours, road / trail): dusk 0.677/1.450 -> 0.290/0.406; day 1.073/1.529 ->
0.856/1.159; noon 1.325/1.650 -> 1.346/1.754 (the one loss, +1.6%); a night->day ramp 3.118/2.368 -> 1.206/1.051
(K in LDR lags global brightness changes too); day->night 3.996/2.400 -> 1.499/0.606; a x8 step 0.740/1.494 ->
0.373/0.550 (eased and instant exposure equal); still camera 0.087 -> 0.091; a turning rig 0.374/0.962 ->
0.145/0.138; Halton-8 jitter the same as the 2-phase. Other presets: F 0.157/0.247 -> 0.143/0.103, J 0.321/0.817 ->
0.137/0.101, L 0.095/0.077 -> 0.105/0.083, M 0.097/0.071 -> 0.109/0.085 - so L and M keep the LDR path. Fixed exposures
showed the best value follows the scene (night 16-32, dusk 8, day 4, noon 1), which is why it is measured per frame.
The NGX output stays in the input's encoding (the R10G10B10A2 colour goes in as is: bit-identical to an FP16-converted
arm), so nothing downstream - the vignette re-application, RCAS, the delivery - changes.

**The build:** `dlss.cpp` creates the feature with IsHDR when the colour is display-referred (`hdr` false), the
`AdaptiveExposure` key (default 1; WL-021 had it in `[DLSS]` with a live overlay checkbox; since WL-022 it is in
`[Debug]` with no control, a recovery hatch, the old spelling still read) is on and the preset is
not L or M; RenoDX's linear FP16 chain is untouched. `shaders/exposure.hlsl`, one 16x16 group before every evaluate
(inside capture.cpp's compute StateGuard), reads 64x32 points of the colour snapshot, takes the mean luma, writes
clamp(1.0 / mean, 1, 32) eased in log space into a ring of four 1x1 R32F textures (NGX D3D11 may read an input after
the call returns, B19), and that texture is `pInExposureTexture`. A new feature or a scene cut starts from the frame's
own value. Failure to build any of it logs once and leaves exposure 1.0 on an IsHDR feature (still better than LDR:
0.206 vs 0.375). The mod's compiled shader, run inside the harness, reproduces the harness's own exposure (night
31.96 vs 32.0; road 0.147 both). Cost: one 256-thread group, 2048 loads.

**Correction to §8:** "display-referred SDR - exactly what NGX's LDR mode expects" was true of the ENCODING and is
still not wrong; what it missed is that at night those values are too dark for preset K's history rejection.

## 10. Two input bugs found by an in-game capture: the jitter DLSS is told, and mover vectors (WL-023, 2026-12-09)

Found on the DXVK stack (`Wildlands DLSS (DXVK)` DECISIONS D17/D18, its F8 input capture `WLD-007`); the game side is
this mod's code, so both apply here unchanged.

- **Below 100% the TAA cbuffer's jitter is not the projection's.** The per-view cbuffer (1008 B; projection at floats
  72..87, w = -z) displaces the frame by `-cb5*r` around `((1-r)/2, -(1-r)/2)` render px (x right, y down), r =
  render/display: +-0.25 DISPLAY px plus an alignment of render samples to display pixel centres. At 50% that is
  (+0.125,-0.375)/(+0.375,-0.125) where cb5 says +-0.25; the measured frame-to-frame shift of a still scene is 0.25 px,
  not 0.5. §2k's "+-0.25 px 2-phase diagonal" is right at 100% and for the TAA's own un-jitter; NGX now gets the
  projection's value (`[Debug] JitterScaleFix`, default 1). At 100% it is -cb5, as runs 1-4 settled. This also
  re-opens two §2k verdicts taken under the wrong value below 100%: "halve and double both rejected" and "preset F worse
  than K".
- **Mover vectors carried the current jitter.** §1d's mover branch `prevUV = uv + mv + cb5[12].zw` is the game's TAA;
  its velocity buffer is jitter-free, so for DLSS the bias made every mover (vehicles, characters, wind-blown
  vegetation) swing +-0.25 px a frame at every scale. Dropped (`[Debug] MoverMotionFix`, default 1). Harness, truck
  pixels: flicker 0.709 -> 0.076 at 100%, 1.315 -> 0.113 at 50%.
- Both are LogLevel=2 overlay checkboxes; interception.cpp logs the projection's measured jitter beside the formula
  (`jitter: projection centre ... MATCH|MISMATCH`). The F8 capture itself is DXVK-only so far.

## 11. The adaptive exposure gets a highlight cap: preset K streaks daylight skies above 1.0 (WL-024, 2026-12-09)

From `Wildlands DLSS (DXVK)` DECISIONS D19 (the capture replayed through NGX D3D11 and Vulkan, byte-identical): with
§9's exposure (1/mean display luma, 2.1-2.7 in daylight) the sky sits at 1.5-2.4 in DLSS's view, and preset K, after the
camera moves and stops, locks horizontal streak rows into its history (exposure 1.0/1.25 clean, 1.4+ streaks; J/F/L/M
clean). `shaders/exposure.hlsl` now also takes a 64-bin histogram of its 2048 samples and caps the exposure so the
brightest 2% reach 1.0 at most: `e = clamp(min(1/mean, 1/bright98), 1, 32)`, `[Debug] ExposureCap` (default 1, a LogLevel=2
checkbox). Night keeps its fix (harness trail 0.142 -> 0.145; exposure 32 -> 12.8); daylight exposure ~1.
