# Roadmap

> **2026-12-09: PUBLISHED - https://github.com/Thrayant/Wildlands-DLSS** (public; `main` = `8be8479` source by
> Thrayant + `6c3431e` README by Claude, built from master `e7e94cb` minus `bugs/`; Release v1.2.0 carries
> Wildlands-DLSS-1.2.0.zip, downloaded back and hash-checked e910ace6...8283; contributors: Thrayant, claude). Sent from
> Claude Code after Thrayant removed the push block. How it was prepared:
>
> **2026-12-09: GitHub publication prepared** (Thrayant's request; he goes by "Thrayant" only - no other name or
> address in anything published). Branch `github-main` = two commits built with git plumbing from `master`, never
> checked out: the 1.2.0 source authored by Thrayant (GitHub no-reply address) with Claude as co-author, then the README
> refresh authored by Claude with Thrayant as co-author. Both trees = `master` minus `bugs/` (other players' reports).
> The private history stays local (its older commits carry a personal address; this repo's git identity is now the
> no-reply one). Remote `origin` = github.com/Thrayant/Wildlands-DLSS, plus a GitHub Release carrying the same
> `Wildlands-DLSS-1.2.0.zip` as Nexus (notes: `dist/RELEASE-NOTES-1.2.0.md`). The standing hook refuses creating the
> repo and release from Claude Code as well as sending commits, so Thrayant runs those. A later release goes out the
> same way: a new commit on `github-main` with `master`'s tree minus `bugs/`, and a new Release.

## ⏱ 2026-12-09: **1.2.0 packaged (`WL-025`) - `dist/Wildlands-DLSS-1.2.0.zip`, sha256 e910ace6...8283. NOT uploaded, NOT run in the game.**

Thrayant: release the DXVK work in the vanilla mod and prepare the Nexus update; the panel keeps only what a player can
judge. `WL-025` = `WL-024` (every fix since 1.1.1: vignette after DLSS WL-020, adaptive exposure WL-021, jitter scale and
mover motion WL-023, exposure cap WL-024) plus:
- the LogLevel=2 debug switches are gone from the panel; Enabled, Preset, Sharpness, Optimal LOD bias + slider and Reflex
  remain (Enabled and Reflex kept: a before/after switch and this mod's own feature);
- the LOD bias is remembered (`[DLSS] OptimalLodBias`, `LodBiasHundredths`): since 2026-09-06 the panel's choice was
  forced back to automatic / -1.00 at every launch;
- `[Debug] ReflexSleepPlacement` is read again - the README told players to set it while it was a constant;
- the ini rewritten for players ([DLSS] = the panel, [Debug] = recovery switches; every key cross-checked as read);
  `Upscaling` documented correctly (0 = the game's own stretch back, not "DLAA"); WL-024's file in docs/ini-history/.
- `tools/package.py zip <version>` builds and reads back the archive; `stage` now copies every dist/ master (it copied only
  the ini - the first 1.2.0 zip carried the 1.1.1 README; caught by reading the zip, fixed, negative-controlled).
- dist/README.txt and dist/NEXUS-PAGE.txt updated: 1.2.0 notes and changelog worded to what was verified (the jitter and
  motion corrections as corrections - Thrayant saw no visible change from them), RenoDX advice reconciled with 1.1, the K
  vehicle ghost and measured preset costs, a 1.2.0 upload checklist.

**Before upload (NEXUS-PAGE.txt):** one native session (no vanilla build since 1.1.1 has run in the game - every change was
tested on the DXVK twin, which uses NGX Vulkan), and Thrayant's confirmation of the WLD-009 sky fix on the DXVK build.

## ⏱ 2026-12-09, last: `WL-024` — the adaptive exposure capped at the highlights (ARCHITECTURE §11; the DXVK mod's WLD-009, its D19). Staged in `dist/release` (ALL CHECKS PASS), NOT in the game folder.

## ⏱ 2026-12-09, later: `WL-023` — the jitter DLSS is told (below 100%) and mover vectors fixed (ARCHITECTURE §10). Staged in `dist/release` (ALL CHECKS PASS), NOT in the game folder (the DXVK stack's `WLD-008` is the same change; his run there decides).

> **2026-12-09:** Thrayant's two reports on the DXVK build apply to this game, not the backend: the "sizzle" worst at 50%
> is the 2-phase jitter (§2k, now measured: at 50% only two of every four output pixels are ever sampled; Halton-32
> cuts the harness error 18%), and the truck-step copies are not reproduced offline with correct inputs. Investigated
> on the DXVK stack with an F8 input capture (`Wildlands DLSS (DXVK)` `WLD-007`, DECISIONS D17); no build here changed.

## ⏱ 2026-12-06, later: `WL-022` — adaptive exposure always on, the overlay checkbox removed. Staged in `dist/release` (ALL CHECKS PASS), NOT in the game folder (the DXVK stack's `WLD-006` is the same change).

Thrayant's call, without the A/B run: adaptive exposure is the default with no overlay control. `WL-022` = `WL-021` minus
the checkbox; the key moved to `[Debug] AdaptiveExposure` (1; 0 = recovery hatch, restart to apply), read-only like
`Upscaling`, the WL-021 `[DLSS]` spelling still honoured. Reason for a key rather than a constant, and the decision
table: `Wildlands DLSS (DXVK)` DECISIONS D16 and ROADMAP. To run it natively: the steps below.

## 2026-12-06: `WL-021` — the smear behind the car at night is fixed offline (adaptive exposure, ARCHITECTURE §9). Staged in `dist/release`, NOT in the game folder (it runs the DXVK stack, whose `WLD-005` carries the same change and is the one Thrayant runs).

Thrayant's report from the DXVK build: "ghosting (smear) behind the car" at night. Cause: preset K keeps history the
road's motion vectors point to, and the light the truck carries over the road (shadow, tail-light and headlight
pools) moves with it; at night the brightness differences in the LDR input are too small for K to reject. Fix: the
feature takes the same display values as IsHDR with an exposure measured from each frame (target mean 1.0, range
1-32), so the dark range is opened up for the network. Harness `D:\Claude-data\wl-ghost`, K at night: trail error
1.013 -> 0.137, whole road 0.375 -> 0.147; better at dusk/day and through brightness changes, noon +1.6%. Overlay:
"Adaptive exposure" (ini `[DLSS] AdaptiveExposure`, default 1); presets L and M keep the old path.

To run it natively: take the DXVK stack out first (`Wildlands DLSS (DXVK)`: `py -3 tools\stack.py restore` - its add-on
must not load beside this one), then `py -3 tools\package.py deploy` here. Same decision table as `Wildlands DLSS (DXVK)` ROADMAP.

> **2026-11-17:** AC Origins' S6-071/S6-072 (PQ -> linear for DLSS, 10-bit output) checked for a port and do not
> apply - SDR gamma input, already 10-bit (ARCHITECTURE §8). Docs only; no build changed; `WL-020` stays staged.

---


## 📌 2026-11-13: `WL-020` — the vignette moved out of DLSS's input (ARCHITECTURE §6). Built, verified offline, not run.

Ported from the Origins fix that removed the K/J pan smear ("completely gone"). The tonemap `0x0B34EFD7` darkens the
edges and the top before its curve; DLSS now gets the frame without it and the vignette goes back on after DLSS.

| Thrayant, preset K, panning (grass, rock, sky near the top) | means | next |
|---|---|---|
| no edge smear / bands; edges and the top as dark as before | the fix holds | keep |
| smear gone, edges brighter than before | the tonemap is patched but the re-application does not run | the log's `vignette:` lines |
| smear unchanged; no `vignette: first tonemap drawn` line | not matched or refused (`vignette: the tonemap writes format`) | read the line |
| bright highlights near the edges look darker than before | the clipped-highlight limit (§6) | expected; small |
| picture wrong | the patched draw breaks the pass | `Enabled=0`, then the log |

## ⏱ Current state — 2026-09-09: **`WL-019` — the ~hourly crash is found and fixed; release 1.1.1 is packaged and the game folder runs `WL-019` at `LogLevel=2`.**

Three user reports arrived (`bugs/`): `ACCESS_VIOLATION READ` inside `Wildlands-DLSS.addon64`,
about an hour into play, DLSS engaged or not, one of them preceded by stuttering. Same module
offset every time within a build (`+0x3C981` on `WL-010`, `+0x3C091` on 1.1), fault address ending
in `000` every time. **It was ours, and it was one line:** for a constant buffer already in the
watch table, the jitter shadow copied the buffer's ByteWidth (320) from the game's pointer instead
of the write's own length, and the engine writes that object with boxes of 160–304 bytes. Once an
hour the game's staging block was the last thing in its memory region and the over-read fell off
the edge. Full chain of evidence in `ARCHITECTURE.md` §2i-bis; the second reporter's register-level
analysis (`bugs/user 2.txt`) was correct in every particular and the PDB confirmed it.

### What `WL-019` is

| | |
|---|---|
| **the fix** | `absorb_update` bounds the copy by ReShade's `size` (the box extent; `UINT64_MAX` = whole buffer = ByteWidth). The copy runs under an SEH guard: a source shorter than its own write, or a dead pointer, is counted and skipped, and the driver gets to crash instead — fail toward vanilla |
| **counters** | the jitter line gains `short=` (writes into a tracked buffer under the 208 bytes the fingerprint reads — never copied), `partial=` (TAA writes that passed and were shorter than their buffer) and `faults=` (guarded copies that hit unreadable memory). The first write of each distinct length into a tracked buffer prints once |
| **perf** | `size-rejected` is striped by thread — it ran 5–12 thousand times a frame on one contended atomic, which is the path the first reporter asked about when they saw 3–7 million of them beside a frame-time spike. The breadcrumb is `thread_local` for the same reason |
| **crash report** | registers, the 16 bytes at `rip`, a module+offset stack walk, and the breadcrumb of the thread that faulted rather than the busiest one — the report said `draw` for a fault in `update_buffer_region` |
| **packaging** | `dist/Wildlands-DLSS-1.1.1.zip`; the manifest verifies all three copies; `verify` accepts a first deploy with no `.rollback` |

### Decision table for the next run

| the jitter line reads | it means |
|---|---|
| `partial=600` per 600 frames | the game's own TAA write is a box shorter than 320 — the overrun happened on **every frame of every session shipped**, and the one-shot `jitter: the TAA constants arrive as a N-byte box` line names N |
| `partial=0`, `short>0`, `fprint-rejected>0` | the TAA write is whole-buffer; only the unrelated writes over-read, which is the once-a-frame case the log always showed |
| `faults>0` | a source shorter than its own write, or a dead pointer. Not ours; the game's copy of the same bytes follows and crashes in the driver, as it would without the mod |
| the `first N-byte write` lines | the size profile: expect 160/224/288/304/320, i.e. the reporter's five spans |

### Still outstanding

1. **A user's run on 1.1.1.** The mechanism is gone; "your crash is gone" is the reporter's to say.
   The second reporter's own VirtualQuery-bounded build already ran crash-free, which is the same
   copy bounded a different way, so the expectation is strong.
2. **The third reporter's stutter before the crash** has no log. It may be the game's streaming, or
   the contended counters now striped; a `LogLevel=2` log from that machine decides it.
3. The 1.1 items: **screenshots for the Nexus page**, and **a quiet run at `LogLevel=0`**.

---

## 2026-09-07: **`WL-018` — release 1.1 is packaged. `dist/Wildlands-DLSS-1.1.zip`, 33.7 MB, manifest-verified.**

Accepted by the user without a run on `WL-017`: *"I'll take it as fixed and functional."* Packaged
on that basis, with one thing said plainly rather than buried:

> ⚠ **The scene-cut detector is the only change in 1.1 that has never executed in the game.**
> Everything from the RenoDX work was validated against a run; this was not. Its worst case is a
> one-frame history reset during a very fast camera flick — benign, and at the moment you can least
> see detail — so shipping it is defensible. But it is the item to look at first if a report comes
> back about momentary softening.

`WL-018` exists because of that: **`DlssResetOnCut` is a real ini key again.** The 09-06 rework
hardcoded it on the correct rule — a key sitting at its compiled default becomes a constant — but
that rule assumes the setting is *settled*, and this one was not. The detector behind it was inert
at the time, so the key could not have been anything but its default. It is armed now, it is
untested, and a setting whose failure mode is a visible quality drop needs an off switch that does
not require a new binary. Same argument that kept `Upscaling` and `ReflexSleepPlacement` in
`[Debug]`.

### The 1.1 payload

| | |
|---|---|
| `dist/Wildlands-DLSS-1.1.zip` | 33.7 MB, the eight expected files, nothing extra |
| `dist/PACKAGE-MANIFEST.txt` | regenerated from the payload, build read out of the binary it hashes |
| `dist/NEXUS-PAGE.txt` | version 1.1, changelog written for players rather than for this repo |
| `README.txt` | the HDR paragraph rewritten — it said *"do not install RenoDX, it breaks the game"*, which 1.1 makes false |

**The changelog carries the RenoDX blowout as a known issue that is not ours**, in those words, so
it arrives as information rather than as a bug report. It also marks 1.0.1's scene-change bullet
**superseded**, because that text told users the detection half was shipped switched *off*.

### Still outstanding, and both are yours

1. **Screenshots for the Nexus page** — deferred since `WL-010`.
2. **A quiet run at `LogLevel=0`** to confirm the shipping ini writes no log file. The code path was
   read and is correct (`log::open()` returns before `CreateFileW`), but it has not been observed
   since the ini rework, and the deploy script forces level 2 for testing — so the shipping
   configuration is the one configuration nobody has run.

### Nothing is blocking the upload

`dist/Wildlands-DLSS-1.1.zip` is ready. The deployed game folder is `WL-018` at `LogLevel=2` with
`ReflexMode=2` preserved — that is a *testing* configuration, not the shipping one; the archive
ships `LogLevel=0` and `ReflexMode=0`.

If a run does happen before upload, the two things worth watching are the ones no run has covered:
`dlss: SCENE CUT` firing **only** at transitions, and `SCENE CUTS n fired, 0 suppressed`.
---

## 2026-08-21: **`WL-010` — shippable. The payload is built, packaged and checked against the three bugs that reached real users on the siblings.**

**`WL-010` removed the Upscaling checkbox from the overlay.** Upscaling is not a mode anybody picks - it is what the game's own Resolution Scale already means, and both AC mods have always
worked that way. The key survives as a read-only `[Debug]` recovery hatch, because this is the one
setting whose failure mode is not a vanilla frame (§2f, and `config.h`).

### ✅ Checked against the three defects that reached users on Origins and Odyssey

| their bug | here |
|---|---|
| **Reflex costing 21% of the frame rate** (`reflex-injection` R1 - the sleep landed at the END of a frame) | **fixed by construction.** `ReflexSleepPlacement` defaults to **2** in code and in both inis, and run 6 measured it: `placement=2`, `sleep calls 1.00/frame`, `events during it 0/frame`. Ships **off** besides |
| **Cutscene flicker at DLAA only** (B24 - the engine skips its resolve on 15-25% of cutscene frames and the composite reads the stale half of a rotating output pair) | **the mechanism cannot occur.** Two independent reasons: the evaluate is inline into the targets the draw had bound, so there is no rotating pair in the delivery path (§2f); and delivery `CopyResource`s our result into **both** render targets every frame (`capture.cpp:1969-1971`), so neither half can be stale. `DlaaDelivery` is deliberately **absent**, not defaulted off - on this game route 2 would rebind `0x4671BB12`, which is also the final blit of the UI-composited image, and replace the whole picture including the HUD |
| **The startup crash** (B25 - `samplers.cpp` had one file-static device pointer assigned from whatever device last created a sampler, and `on_destroy_device` never told it) | **fixed, and the half that was missing on Origins is wired here.** Entries record their owner, clones are built on the command list's device, unknown owner falls back to the game's own sampler - and `samplers::on_destroy_device(device)` is actually CALLED, from `addon.cpp:148`. Run 6: `failures=0 devices=1` |



**Run 6 closed Phase 5 on 2026-08-21** — 18 620 TAA and blit draws, every one on the plain
`draw` route, so dropping the other two subscriptions cannot lose a pass; and the frame-time
cost of those subscriptions is below measurement on a GPU-bound scene. Full result below.
**Nothing is waiting on the user except screenshots.**

**Run 5 confirmed Phase 4 at three resolutions and found nothing wrong.** 45 consecutive intervals
of `blit inspected=120 matched=120 redirected=120 | evaluate ok=120 failed=0 | no-entry=0`, with
`captured == evaluated == delivered == 120` beside them and no warning anywhere in 1592 lines.
The user's verdict at both 100% and 50%: *"game looks good to me"*.

### What run 5 measured

| mode | intervals | frame time | fps | NGX evaluate | draws/frame |
|---|---|---|---|---|---|
| DLAA 3440×1440 | 16 | 16.64 ms | 60.1 | 3.68 ms | 5 882 |
| **upscaling 1720×720 → 3440×1440** | 41 | **12.59 ms** | **79.4** | 3.70 ms | 8 420 |
| upscaling 2752×1152 → 3440×1440 | 4 | 15.18 ms | 65.9 | 3.63 ms | 5 394 |

⚠ **Different scenes, so read the fps column with the draw count next to it.** The 50% rows were
recorded in a *busier* place than the DLAA rows — 8 420 draws a frame against 5 882 — and still ran
32% faster, which makes that comparison conservative rather than flattering. The 80% row has fewer
draws than the DLAA row and is the one not worth quoting.

> ### 🔴 The NGX evaluate costs the same in all three modes — 3.63–3.70 ms
>
> DLSS's cost here tracks the resolution it OUTPUTS, not the one it is fed. Dropping the render
> scale buys back the game's own rasterisation and gives DLSS nothing to do differently. That is
> what makes upscaling a real win on this game rather than a wash — and it is also why DLAA is
> expensive: it pays the same 3.7 ms while asking the game to render four times the pixels.
>
> Keep the standing caveat attached: that figure is mostly the D3D11 rendezvous (B11), so it
> measures how much GPU work was queued in front of the evaluate as much as the evaluate itself.
> It is a comparison between modes in one session, not an absolute cost.

### The one thing run 5 found, and it is the design working

Three intervals read `matched=120 redirected=0 no-entry=120`, and the lines beside them say exactly
why: `TAA draws=0.00/frame`, `captured=0`, `composite draws=4.00/frame`. **The game issues no
temporal resolve at all in its video-options menu.** No capture exists, so the blit is handed
nothing and declines to redirect, and the game's own frame stands.

That is the benign path, taken and named. It is also the same *shape* as the Assassin's Creed
family's B24 — an engine that skips its own resolve on some frames — and it is harmless here only
because the redirect requires a capture from **this** frame rather than reaching for whatever was
delivered last. The three-way `inspected / matched / no-entry` split is what turned it from a
mystery into a sentence.

### `WL-007` — two changes, and neither is visible

**Phase 5.** Subscribing to a ReShade event is what makes it intercept that event process-wide. This
add-on subscribed to `draw`, `draw_indexed` and `draw_or_dispatch_indirect` so that
`TAA draws = 0.00/frame` could never be ambiguous between a wrong hash and a missing route. The
disassembly answered that before any code existed — both matched passes are plain non-indexed
`Draw` calls — and runs 1, 3 and 5 measured it. **Only `draw` is subscribed now**, which stops
~5 900–8 400 events a frame being built and dispatched for a handler that did a load, a compare and
a return.

Two things ship with it, because the saving is not defensible without them:

| | |
|---|---|
| **the route columns stop printing numbers nobody is watching** | an unsubscribed counter is structurally zero, and a structural zero there reads exactly like the measurement that justified dropping it — the evidence would appear to renew itself forever. They now say `NOT SUBSCRIBED`, in those words |
| **a safety net replaces what the subscription bought** | the TAA shader is matched at *pipeline creation*, which happens whatever route its draws later arrive on. So "hash matched, and not one draw in 1 800 frames" is the signature of a patch moving the resolve to a route we stopped watching, and nothing else. It warns once, always-on, and names the ini key that would prove it. One compare per present replaces ~6 000 dispatched events per frame |

**And the overlay's "Jitter convention" combo is gone**, its question answered by runs 4 and 5.
`[Debug] JitterTransform` stays in the ini as an escape hatch, for the same reason
`ReflexSleepPlacement` does.

### `WL-008` — the colour chain gets a witness, for a hazard nothing else could see

Asked whether a third-party HDR add-on would cause trouble. Windows Auto HDR cannot — it runs after
Present and neither side can see the other. **An in-process one can, and not where you would look.**

The tonemap `0x0B34EFD7` writes the TAA colour's **alpha**, and that alpha is the per-pixel *"this
pixel has a velocity of its own"* flag that `mv_compose.hlsl` branches on. A replacement tonemapper
writing `float4(colour, 1.0)` — the most natural thing to write — sends the **whole frame** down the
object-velocity path, where static geometry has no vector at all, and the world smears when the
camera moves. Every counter in the mod stays perfect while it happens.

So `WL-008` watches the tonemap hash at pipeline creation (never on the per-draw path — that
question is answered completely at creation), warns if the TAA was found and it was not, witnesses
the TAA colour's format when it stops being the `24` the recon measured, and prints a `chain:` line
every interval stating both sides. Nothing is gated, matched or refused on any of it.
ARCHITECTURE §2o has the full analysis, including what is already safe by construction.

### `WL-009` — the `hdr` flag needs two facts, and a format is only one of them

`WL-008`'s witness fired on its first run, and it named a hazard I had ranked **second**. With
RenoDX installed and Windows HDR on, the game is broken — and the log says why:

```
  swapchain    R16G16B16A16_FLOAT, colour space scRGB (linear)
  TAA colour   upgraded to FP16
  the tonemap  0x0B34EFD7, UNTOUCHED
```

The add-on's *generic format upgrade* applies to this game; its *hash-keyed tonemapper replacement*
does not, because there is no Wildlands profile in it. So gamma-encoded, display-referred values go
into a linear presentation chain, before and after us. **Nothing in this mod can fix that** — but
`WL-008` derived NGX's `IsHDR` from the format alone, so we were also telling DLSS "linear" over
encoded data. That part was ours.

```cpp
hdr = colour_is_fp16 && !game_tonemap_present
```

The second fact closes it: **the game's own tonemap still being in the pipeline is positive evidence
that the values are still encoded**, whatever container they sit in — that shader is where the
filmic curve and the gamma encode live, and nothing else in this chain can linearise them. It fails
toward the game's own truth, which is SDR, and the FP16 term means that **on an unmodified install
the whole expression cannot change an outcome either way**. It also says so once, always-on, in the
terms that matter to whoever hit it: the add-on has not made the game HDR, it has put
display-referred values into a linear presentation chain.

The alpha hazard `WL-008` was built to watch — a replacement tonemapper writing `float4(colour, 1)`
into the motion-vector branch flag — remains real and remains unfired. It needs an add-on that
actually knows this game's tonemap hash, and that add-on does not exist yet.

### ✅ Run 6 — Phase 5 is safe, and it is not a frame-rate feature

**Ran 2026-08-21 on `WL-009`, two launches, one behavioural variable.** Arm B (`=1`) first at
02:43, arm A (`=0`) at 02:46. Logs kept as `Wildlands-DLSS.run6-0.log` and `.run6-1.log` in the
game folder — each names its own arm on its `config:` line, which is what makes them comparable at
all. **Zero warnings in either.** 1720x720 → 3440x1440, preset K, Reflex on+boost.

#### 1. The safety question, and it is answered outright

| | `draw` | `indexed` | `indirect` |
|---|---|---|---|
| **TAA `0xB7909055`** | **8 539** | **0** | **0** |
| **upscale blit `0xC07F32E0`** | **10 081** | **0** | **0** |

Arm B subscribed to all three routes for a whole session — menu, loading, gameplay, 84 intervals —
and **every one of 18 620 draws arrived on the plain `draw` route.** Not one landed anywhere the
shipping build has stopped listening. That is the third independent confirmation (run 3, the
disassembly, now this) and the only one taken with the routes actually subscribed while the
consumer existed. **Phase 5 cannot lose a pass.**

#### 2. The cost question — and the naive reading is BACKWARDS

Steady state, stood still, 56 plateau intervals in A and 66 in B:

| arm | events/frame | frame time |
|---|---|---|
| A `=0` | **215** | **9.654 ms** |
| B `=1` | **4 638** | **9.433 ms** |

**Arm A received 4 424 FEWER events per frame and was 0.220 ms SLOWER.** Taken at face value that
says the optimisation costs 2.3%, which is not a thing an unsubscription can do. So decompose it —
the frame carries two terms the subscription cannot touch:

| | frame | − reflex sleep | − ngx evaluate | = **rest** |
|---|---|---|---|---|
| A `=0` | 9.654 | 1.970 | 2.844 | **4.839** |
| B `=1` | 9.433 | 1.834 | 2.782 | **4.817** |
| **A−B** | +0.220 | +0.136 | +0.062 | **+0.022** |

**The rest term is where 4 424 ReShade event dispatches a frame would have to land, and it moves by
0.022 ms** — under a third of arm B's own interval-to-interval spread on that term (sd 0.071). An
upper bound of **5 ns per event**. The whole 0.220 ms sits in the sleep and the evaluate: the sleep
is the driver *idling on purpose* and the D3D11 NGX evaluate is a GPU rendezvous, so both grow with
GPU load, and **arm A ran second on a warmer card.**

⚠ **The reason nothing was there to save is in the sleep line: Reflex idles ~1.9 ms every frame in
both arms.** The scene is GPU-bound with the CPU 20% idle, so 4 424 extra events per frame —
~470 000 a second — fit inside the slack and never reach the frame time. **Run 6 priced the change
on a scene that could not show it.** The sleep shrinking by 0.136 ms in the busier arm is the only
hint of a cost (~31 ns/event, 1.3 sd — suggestive, not a measurement).

#### 3. What this decides

- **Phase 5 ships as it is**, `SubscribeAllDrawRoutes=0`. It is proven safe and measured free.
- 🔴 **The mod page claims NO frame-rate benefit from it.** The run that was supposed to price it
  found nothing above noise, and a claim this run cannot support does not go on a page.
- The `[Debug] SubscribeAllDrawRoutes=1` escape hatch stays — it is now also the only way anyone
  reproduces this measurement.
- **Not measured, and say so: a CPU-bound machine.** A weaker CPU, or the 5 900–8 400-draw scenes
  the recon found, is where ~470 000 event dispatches a second would show; this run stood still in a
  4 638-draw scene with the CPU idle. The change can only help there; how much is unknown.

#### 4. Everything else the run confirms, free

```
  captured=120 evaluated=120 delivered=120 | dropped aged=0 full=0 | pending=0
  upscale: mode=ENGAGED | blit inspected=120 matched=120 redirected=120 | evaluate ok=120 failed=0
  jitter own=120 fallback=0 unresolved=0
  chain: tonemap 0x0B34EFD7 found - alpha is the game's own | TAA colour fmt=24 (as the recon measured)
  sleep calls 1.00/frame | events during it 0/frame
```

Phase 4 redirected **every frame of both sessions**, jitter resolved from its own cbuffer every
frame with no fallback, and the `WL-009` chain witness reports the clean baseline — RenoDX gone,
`fmt=24`, the game's own tonemap in place. Reflex sleeps exactly once a frame at placement 2 and
blocks nothing (`reflex-injection` R5 and R4 both hold on this game).

⭐ **And the jitter fingerprint is visibly working for its living.** Both arms show
`fprint-rejected=120` — once per frame the engine reuses that same 320-byte cbuffer for something
else, and the one-shot dump says what: `size=(0,0) inv=(0,0) jitter=(0,0)`. Without the fingerprint
that all-zero write would have been accepted as this frame's jitter. **That is the exact silent
`(0,0)` failure this port already paid for once**, arriving from a different direction, caught.

### Rollback

`Wildlands-DLSS.addon64.rollback` is `WL-006`. `SubscribeAllDrawRoutes=1` restores the old
interception behaviour without a rollback. To turn off Phase 4 alone: untick **Upscaling** in the
Home panel. To go back to vanilla: delete `Wildlands-DLSS.addon64`, or set `Enabled=0`.

### The eight things this port got wrong for free, and did not

Wildlands is a different engine generation from the two Assassin's Creed titles. Each of these would
have been inherited silently, and **seven of the eight produce no error of any kind**. Six were
caught offline from the bytecode before a line of Wildlands-specific code existed. The last two could
not be, and both cost a run: no shader records which **CPU API** filled a buffer, and none records
**NVIDIA's own sign convention**.

| what a naive port carries across | what actually happens |
|---|---|
| `taa_captured` as a `bool` | released only by deferred-context events. This TAA is on the **immediate** context, so it would latch on frame one — picture frozen, HUD still moving |
| NGX output = `R8G8B8A8_UNORM` | the target is `R10G10B10A2_UNORM`. `CopyResource` across that is a **silent no-op**: perfect counters, nothing on screen |
| `InMVScaleX = -width` | this TAA fetches history at `uv + mv`, not `uv - mv`. Every vector points backwards |
| `t5` is the motion-vector buffer | it covers **moving objects only**. Static geometry and sky are reprojected from depth inside the TAA. DLSS would get zero motion across most of the frame |
| no `DepthInverted` | this game feeds the real depth-stencil buffer and it is reversed-Z |
| snapshot the depth with `CopyResource` | that buffer is **typeless** (`R32G8X24_TYPELESS`). Nothing can make a view of it with a null description, `CopyResource` cannot change format, and NGX has to make a view. The compose pass writes a plain `R32_FLOAT` instead |
| **the TAA cbuffer is written with `Map`/`Unmap`** | **it is written with `UpdateSubresource`. The shadow never fires, the jitter silently stays at (0,0), and the image looks good** ← *found by run 1, not by the bytecode* |
| **the jitter passes through to NGX unchanged** | **its sign is inverted.** The port caught this engine's flipped screen-space convention for motion vectors (`InMVScaleX` is `+width`, not `-width`) and missed its partner, because the only thing linking them is one sentence in NVIDIA's guide (§3.7.3.4) ← *found by run 4, and it took minutes of dwell time per setting to see* |

⚠ **And a ninth, found while building Phase 4 and never run:** *the upscale passthrough writes RTV0*.
It writes the wrong one here — the post chain reads RTV1 — and the symptom would have been a whole
frame of the previous frame's content, on the reduced-resolution path only, with no counter able to
name it. It is not in the table above because it never reached a build, and it is recorded here
because the reason it did not is the only interesting part: **the trace was read before the code was
written**, which is the same move that closed six of the eight.

---

## Phases

| phase | state |
|---|---|
| **0 — recon** | ✅ **complete, closed statically.** Hashes, registers, jitter offset, MV convention and sign, depth ordering, both render targets. ARCHITECTURE §1. One thing it could not close — see the `UpdateSubresource` row in the eight-things table — because no shader records which CPU API filled its constant buffer |
| **1 — replace the TAA draw** | ✅ **confirmed by run 1.** `TAA via draw=120 indexed=0 indirect=0`, `skipped == captured`, immediate context, inline evaluate |
| **2 — wire inputs** | ✅ **complete and confirmed.** Colour, depth and motion by run 1; jitter resolution by run 2; the jitter's **sign** by run 4 — NGX gets `-cb5[12].xy`, derived from the game's disassembly plus NVIDIA's requirement that jitter and motion vectors share a direction system, and confirmed by A/B. `cb5[12].zw` proved to be the same jitter in UV, which confirms `mv_compose.hlsl` too |
| **3 — delivery** | ✅ **confirmed by runs 1 and 2.** `captured == evaluated == delivered` at every interval, into both RTVs |
| **4 — true upscaling** | ✅ **BUILT and CONFIRMED by run 5.** 45 intervals of `matched=120 redirected=120 evaluate ok=120 failed=0`, at 50% and 80%, no warnings. 12.59 ms against DLAA's 16.64 in a busier scene. Historically: `0xC07F32E0`'s `t0` is rebound to a display-resolution DLSS result; the evaluate moved to that draw because the frame it has to reconstruct does not exist any earlier. Seven-part key, both render targets in the passthrough, and a disengage path for the one failure that is not a vanilla frame. ARCHITECTURE §2m |
| **5 — performance** | **✅ CLOSED by run 6, 2026-08-21.** Only the `draw` route is subscribed. Safety is settled outright: with all three routes subscribed for a whole session, **8 539 TAA and 10 081 blit draws arrived on `draw` and zero on `indexed` or `indirect`** — a third independent confirmation, and the first taken with the consumer built. Cost is settled too, and negatively: 4 424 extra events a frame moved the frame time by **0.022 ms** once the Reflex sleep and the NGX rendezvous are taken out, i.e. nothing. The scene was GPU-bound with ~1.9 ms of Reflex slack, so the events had somewhere free to go. **Keep the change, claim nothing for it** |
| **6 — HDR** | **not applicable to the GAME** - no HDR output mode, the chain is `R10G10B10A2_UNORM` end to end (ARCHITECTURE §1f). A player ADDING one is a separate question and now an answered one: Windows Auto HDR cannot interact with us at all, an in-process add-on can, and the hazard is the tonemap ALPHA rather than the colour. Witnessed from `WL-008` and the `hdr` flag corrected in `WL-009`; ARCHITECTURE §2o |
| **7 — ship** | **the only phase still open, and no run is waiting on it.** Runs 1–5 justify the DLAA and upscaling claims; run 6 closed Phase 5 and explicitly does **not** justify a frame-rate claim for it. Left: rewrite `dist/NEXUS-PAGE.txt` off its `WL-001` draft (banner off, upscaling section in, the measured HDR add-on warning), the one upscaling line in `dist/README.txt`, repackage `dist/release/` from `WL-009` (its ini predates `Upscaling`, so as it stands it would ship Phase 4 unconfigurable), then byte size + sha256 into the checklist. **User owes screenshots; everything else is mine** |

### Phase 4 — built. What follows is how it was found; §2m is how it works

> ✅ **`WL-006` ships the takeover.** The section below is the recon that led to it, kept because the
> way the wrong pass was eliminated is the reusable part. What the build actually does — the moved
> evaluate, both render targets, the seven-part key, the disengage path — is `ARCHITECTURE.md` §2m
> and the current-state block at the top of this file.

#### The consumer is named, and it is three instructions long

The game has a **Resolution Scale in its own video options**, and runs 1 and 2 measured what it
does: at 0.5 the game renders **1720×720 into a 3440×1440 swapchain**. So the game renders below
display resolution natively, something scales the result up, and taking that pass over is the whole
of Phase 4.

**It was never `0x4671BB12`.** The original design named the one-instruction full-screen copy on the
strength of it being the shape both AC mods took over. Run 1 killed that: 360 draws in one interval,
every one 1720×720 → 1720×720, `larger=0` for the whole session — and `larger` is measured from the
sampled texture's *own* size rather than from it being one of ours, so it was a real negative rather
than a counter that could never fire.

**`[Debug] ScanScaling` named the real one in run 2's first two seconds:**

```
SCALING DRAW: shader 0xC07F32E0 reads slot 0 1720x720 fmt=24 -> writes 3440x1440 fmt=28
SCALING DRAW: shader 0xC07F32E0 reads slot 1 1720x720 fmt=41 -> writes 3440x1440 fmt=28
```

fmt 24 is `R10G10B10A2_UNORM` — the TAA's own colour format — and 41 is `R32_FLOAT`. Its whole body,
straight out of `recon/shader_C07F32E0.asm`:

```
sample o0.xyzw, v1.xy, t0.xyzw, s12      // colour, at the DESTINATION's uv
sample r0.x,    v1.xy, t1.xyzw, s10      // depth
mov    oDepth,  r0.x
```

Two samples at the target's own UV and a depth write. **When the target is larger than the source
the sampler does the upscaling** — a bilinear stretch, nothing more. That is the entire mechanism
behind "the game is scaling the frame up and this mod is not".

**Phase 4 is therefore:** create the NGX feature render → **display** resolution, and rebind this
draw's `t0` to the result. The stretch becomes a 1:1 sample. The depth write is left completely
alone — it feeds depth-testing for whatever the engine draws afterwards and has nothing to do with
the image.

**Run 3 answered the pairing question, and the answer was the awkward one.** `known=0` with
`larger=120` out of 120 frames: this draw scales on every single frame, and what it samples is **not**
one of our TAA outputs — the post chain runs in between, exactly as `note_composite_draw`'s comment
predicted.

**What that ruled out was the weaker key, not the phase.** `WL-006` does not track the post chain's
output's identity at all. It does not need to: it upscales *whatever that draw was about to sample*
and hands the same content back at display resolution, gated on seven positive conditions —
the hash, a render size a TAA draw published, a source of exactly that size, a strictly larger
target, a target of exactly the display size, a source in the TAA's own format, and the immediate
context. That is stronger than "the source is a texture we recognise", which is the requirement
that mattered: it is what stops a redirect reaching the engine's final blit of the finished,
UI-composited image into the swapchain. ARCHITECTURE §2m.

Historical, and how it was measured: `note_composite_draw` counts exactly that (`known` /
`unknown` / `larger`), and `0x4671BB12` is matched in `WL-003` purely so those counters see it. In
`WL-006` that function stops redirecting anything and keeps every counter — they are how the
pipeline's shape gets re-checked after a game patch.

### Phase 5 — the two cheap wins run 1 identified

Neither is worth doing before the jitter is confirmed, and each needs its own measurement.

1. **Drop the `draw_indexed` and `draw_or_dispatch_indirect` subscriptions.** Run 1 settled the
   question they existed to answer: `TAA via draw=120 indexed=0 indirect=0`, every interval, all
   session. Subscribing to an event is what makes ReShade intercept it process-wide, and this game
   issues **~9 600 draws a frame** at 1720×720, essentially all of them indexed. That is the single
   largest per-frame cost this add-on imposes.

   ✅ **Cleared by run 3.** The catch was that Phase 4's consumer is a *different* draw and
   nothing had measured which route it arrives on — dropping `draw_indexed` while `0xC07F32E0`
   came through it would have made the upscaling pass invisible, silently, and only once
   Phase 4 was built. Run 3 measured `upscale-blit via draw=120 indexed=0 indirect=0`
   alongside the TAA's `via draw=120 indexed=0 indirect=0`. Both matched draws avoid the
   route, so the subscription can go — with the frame-time delta measured across the change,
   which is the point of doing it.

2. **The NGX D3D11 evaluate.** 9.91 ms mean at DLAA 3440×1440 on preset K is half the 19.89 ms
   frame. This is the structural D3D11 tax (B11 — the evaluate rendezvouses with the GPU inside
   NVIDIA's DLL) *plus* the preset-K transformer model at full display resolution on a card with no
   FP8 path (methodology §15: three multipliers at maximum, and nobody chose it). The 1720×720
   figures — 3.96–4.77 ms — are the same tax at a quarter of the pixels. **Price preset F against
   K before recommending either**, and note that the shipping default is currently K.

---

## Log

### 2026-09-07 — `WL-018` — release 1.1 packaged, and a constant that was never settled goes back to being a key

Accepted without a run on `WL-017`. Packaged, with the unverified item named in this file rather
than left implicit: the scene-cut detector has never executed in the game.

`DlssResetOnCut` returns to the ini. The 09-06 rework applied the right rule — a key sitting at its
compiled default becomes a constant — to a key that only *looked* settled: the detector behind it
was inert, so its value could not have been anything but the default. **"Has not varied" and "cannot
usefully vary" are not the same property, and only the second one justifies hardcoding.** The
feature is live and untested now, so the switch has to be reachable without a new binary.

`README.txt`'s HDR paragraph was rewritten. It said *"Do not install RenoDX or another HDR add-on
alongside this - tested, and it breaks the game"*, and gave as the reason that no such add-on has a
Wildlands profile — which §2q disproved from the add-on's own binary. Shipping 1.1 with that text
would have told users not to use the thing this release exists to support.

### 2026-09-07 — `WL-017` — the detector is armed, by the route the profile ruled IN

`WL-011` plumbed `EvaluateParams::reset` and shipped it inert pending one session of the churn
profile. The profile ran, and it refuted the plan it was built for: run 5's four churning floats
(`f52 f57 f62 f63`) are all elements of the previous view-projection matrix, and the TAA's
disassembly shows this cbuffer holds nothing but sizes, jitter, that matrix, a UV scale and the
game's blend weights. **There is no per-scene constant to key on.** Question 10 closes NO.

So the detector asks a different question: not *which float changed* but *how far the reprojection
moved*. The predicate is the one `mv_compose` already applies per pixel — one full screen of motion
in a frame is not motion — evaluated CPU-side at the screen centre through the same matrix rows and
the same dot products the shader uses. A `pw <= 0` sign flip is a cut too.

> The §21 rule is *port the method, not the constant.* Here the **method** did not port either, and
> the profile is what established that rather than argued it. Building an instrument whose answer
> may be "your plan is impossible" is worth it precisely because that answer is unreachable any
> other way.

Rate-limited to one reset per 30 frames, with fired *and* suppressed both reported: a detector that
is trying to fire every frame while the limiter hides it would otherwise read as a working one.

Also here: `tools/package.py` archives run logs to `docs/runs/` instead of deleting them. Run 6's
log was destroyed by the next deploy before its gameplay churn had been read.

### 2026-09-07 — run 6 — **RenoDX compatibility CONFIRMED; the residual is not ours**

At 0.5 Resolution Scale with RenoDX and Windows HDR: *"Upscaling's working fine now"*. `WL-016`'s
format set does what `WL-015` intended. And the blowout **reproduces with DLSS disabled** — the
overlay's `Enabled` control used as a live A/B, which is what turned a four-build guessing game into
one observation. The defect is in RenoDX's presentation of this game and there is nothing on this
side of the boundary to fix.

Worth recording plainly: of the four builds spent on this, three fixed things **no one could see** —
a hazard that turned out absent (`WL-013`), a wrong `IsHDR` and an unchecked delivery copy
(`WL-014`) — and the visible symptom moved only on the last one. Every one of those was found by
reading counters, and for three runs there were no counters to read because the deploy script had
pinned `LogLevel` below the threshold that prints them.

Also from this run: the Reflex-not-remembered report was `tools/package.py` overwriting the
installed ini on every deploy, not `config::save()`. Fixed in `80840ca`.

### 2026-09-07 — `WL-016` — the right idea filled from the wrong render target

`WL-015` replaced the upscale-blit key's single-format equality with set membership, and then built
the set from `output_desc` — RTV0 — alone. Run 5 printed the consequence as one line beside its own
cause:

```
capture: the TAA has now resolved into 1 distinct colour format(s); newest is 24
taa:   RTV0 = 1720x720 fmt=24     RTV1 = 1720x720 fmt=10
upscale blit: t0 1720x720 fmt=10 | not matched: [source format is not one the TAA resolves into]
```

RTV1 is the correct source and not by luck: §1 established RTV1 feeds the post chain, and question 7
established the blit's `t0` *is* the post chain's output — so the blit's format is RTV1's by
construction. The set now takes RTV0, RTV1 and the TAA's colour input, the last because a chain that
upgraded the input but not the output is exactly the mixed state the set exists to represent.

> **A fix aimed at the right mechanism can still be wired to the wrong end of it.** `WL-015` was
> tested against a model of the chain, not against the chain: run 4's log had shown `RTV0=24,
> RTV1=10` explicitly, and the set was still filled from the one that could not match.

Also fixed here: the `renodx:` verdict's arms were ordered so that an absence outranked a presence,
so it reported "neither replacement hash seen" while the matched originals sat twenty lines above.
And `tools/package.py` refused to publish this build twice — once for a stale incremental link, once
for a log string containing a literal build number. Both were the check working; build numbers now
stay out of runtime strings.

### 2026-09-07 — `WL-015` — the key had one slot for a chain that carries two formats

The user bisected it: **Resolution Scale**. 100% fine in SDR and HDR; 50% blown out with upscaling
silently degraded to DLAA. That is the upscale blit and nothing else, because 100% never uses it.

`src_is_colour` tested `scene_fmt == s_taa_output_format` — the *last* TAA output's format. In
vanilla the game resolves TAA into `R10G10B10A2_UNORM` and the post chain carries the same format,
so "equal to the TAA's" and "is a colour texture" were indistinguishable tests and the cheaper one
was written. RenoDX upgrades resources as they are created and this game creates TAA targets at
different moments, so two live targets in different formats is a state the term cannot represent:
the comparison then depended on which target happened to be recorded last.

Now the term is set membership over the formats the TAA has actually resolved into — the same
question, asked of a chain with two answers. Empty until a TAA draw is seen, so still unsatisfiable
rather than accidentally true. Four slots, and `s_taa_formats_dropped` counts anything beyond them
so a stranger chain is visible rather than silently truncated.

> **A constant that was never wrong is not the same as a constant that was right.** This one
> encoded "the chain has one colour format" as an equality test, and nothing in the recon could
> have distinguished the two readings, because every configuration it ever saw satisfied both.

Also here: `hdr` flips are now logged always-on, because the flag reads *this capture's* format and
the chain holds two, so consecutive captures can disagree while the presentation chain has not
changed — and each disagreement rebuilds the NGX feature and discards its history. Witness only; no
rule changed.

### 2026-09-07 — `WL-014` — the encoding fact and the unchecked copy

Run 2's log, thirty lines in, contained both defects. Neither moved a counter.

**1. `hdr` was derived from a fact that cannot exist at pipeline creation.** `WL-009` chose
`game_tonemap_present` as the encoding half of the flag on the argument that the game's own tonemap
still being in the pipeline is positive evidence the values are still encoded. The argument is
sound; the measurement is not available. Hashing at `create_pipeline` records **what the game asked
for**, and RenoDX substitutes the bytecode afterwards. Run 2 caught us in the act — `matched TAA
hash=0xB7909055` and `the tonemap 0x0B34EFD7 is the one the recon knows`, in a process where both
had already been replaced. Now the encoding comes from the swapchain's colour space, which is a
declaration about gamma rather than about storage, and `game_tonemap_present` is a witness only.

**2. The delivery format check covered one of the two copies it guarded.** The recon measured both
TAA render targets as `R10G10B10A2_UNORM`, so which one the delivery format came from never
mattered. RenoDX upgrades RTV1 to FP16 and leaves RTV0 alone, and run 2 printed them side by side:
`RTV0 = fmt=24`, `RTV1 = fmt=10`. Delivery took RTV0's format, checked RTV0, and then copied into
**both** — so the copy into RTV1, the target that reaches the screen, was unchecked and was a
no-op. DLSS ran every frame, delivered every frame, logged `captured == evaluated == delivered`,
and put nothing on screen.

> The check was written for exactly this failure, was correct, and sat one line above the copy it
> did not cover. **Write the health check against the failure mode, then apply it to every
> instrument in the build — not only the one whose failure you imagined.**

Each target is now checked independently and written only if it matches, with an always-on line
naming any skipped; delivery fails only when neither matched. When the formats disagree the NGX
output is created in RTV1's format, because §1 established RTV1 feeds the post chain and the screen.
RenoDX cannot have moved that: it replaces no compute shaders at all, and `0x93F69600` is one.

### 2026-09-07 — `WL-013` — the RenoDX witnesses (instrumentation only; arms A and B above)

**No behavioural change.** Nothing is matched, tracked, gated or refused on anything added here, so
this build subsumes the confirmation run `WL-012` owed rather than costing a second one.

The whole of the analysis behind it was done **offline from two binaries** — the add-on's own
`renodx-anvilnext2.addon64` and this game's `shadercontainer_engine_win64_f.dll` — before a line of
code was written and without a test run, which is the same move that closed Phase 0. RenoDX hashes
shaders with `compute_crc32` over the DXBC blob, the identical function over the identical bytes as
this mod, so the two hash spaces are directly comparable. Its 23 embedded replacement shaders are
keyed by 25 target hashes and two of them are ours. Derivation, disassembly and the alpha
comparison are in ARCHITECTURE **§2q**; the correction it forces on §2o is marked in place there.

Added:

- `shaders::k_hash_taa_renodx` (`0x6970B92A`) and `k_hash_tonemap_renodx` (`0x8EA4C7E2`), watched at
  pipeline creation beside the originals. **An original seen means we hashed first; a replacement
  seen means RenoDX did.** Watching both is what stops either answer being inferred from a silence.
- `shaders::k_renodx_module`, probed with `GetModuleHandleW` — a second, independent instrument for
  one fact, so "no HDR add-on present" cannot be confused with "present, and we missed it". It also
  exposes a third state neither hash can: a RenoDX build whose profile is not the AnvilNext2 one.
- A `renodx:` line every interval, printed whether or not anything was found, naming which of the
  four states holds in those words — including `BOTH ORDERS SEEN`, the state nobody predicted,
  which would make every hash-derived conclusion in §2q unsafe.

**What it retires.** §2o has spent more words on the alpha hazard than on anything else: the
tonemap writes the TAA colour's alpha, `mv_compose` branches on it, and a replacement writing
`float4(colour, 1.0)` would smear the world on pan with every counter in this mod still perfect.
This add-on does not commit it. Both replacements preserve `r1.w` exactly — the TAA differing from
the game's only by a `saturate`, which cannot move a pixel across `flag > 0.0`. That hazard is
measured dead rather than argued dead, and the question moves to load order.

### 2026-09-07 — `WL-012` (built and deployed; the run it asks for is still owed)

No behavioural change. This build exists because `WL-011` had been committed twice from other
sessions and built into two different binaries under one marker — see the current-state block at
the top of this file for the three-way drift and what it cost.

- `src/build_info.h` → `WL-012`; rebuilt from a clean `master` at `8eb936c`.
- `dist/release/` restaged from `bin/Release/`, and the stray `Wildlands-DLSS.ini.pre-rework-20260906`
  removed from both `dist/` and `dist/release/`. The archive copy at
  `docs/ini-history/Wildlands-DLSS.20260906.pre-rework.ini` is the one that was always meant to
  survive; two more had been left in the shipping path.
- `dist/PACKAGE-MANIFEST.txt` regenerated **from the payload**, and it now reads its build marker
  out of the binary it hashes rather than from a header — a manifest that names a build it did not
  hash is the failure this file exists to catch.
- Deployed to the game folder with `LogLevel=1` and one `.rollback` (`WL-010`).
- Verified: exactly one marker string in the binary (`WL-012`, where `dist/release/`'s previous
  addon64 had carried both `WL-007` and `WL-011`); deployed addon64 byte-identical to shipped;
  deployed ini identical to shipped but for the single `LogLevel` line.

### 2026-09-06 — `8eb936c` — settled settings became constants (never built here)

Committed from the **AC Origins FSR-FG** session as part of the same sweep across the family. Twelve
keys whose ini value already equalled the compiled default became constants in the source and left
the ini, which fell 15 924 → 2 252 bytes: `UseMotionVectors`, `MipBiasAuto`, `MipBiasHundredths`,
`ReflexSleepPlacement`, `LogIntervalFrames`, `DumpShaders`, `DumpCBuffers`, `MotionClamp`,
`ScanScaling`, `SubscribeAllDrawRoutes`, `JitterTransform`, `DlssResetOnCut`. Accessor names and
call sites are unchanged — only the bodies became `return <constant>` — and the matching
`write_int()` calls left `config::save()`, which would otherwise have re-added retired keys to the
file every time an overlay control moved.

**Removing a key from the ini alone would have left it in the code, still able to be got wrong.**
That is the argument for doing both halves, and it is the reason this is a source change rather
than an edit to a text file.

The five keys that remain are the ones worth changing: `Enabled`, `Upscaling`, `Preset`,
`SharpnessPercent`, `ReflexMode`, plus `[Debug] LogLevel`.

### 2026-09-03 — `93a8d20` / `WL-011` — the reprojection guard, and a detector that ships inert (never built here)

Both defects were found on the **AC Origins FSR-FG sibling**; full write-ups live in `dlss-modding`
**B34** and methodology **§25**, and the code is described in ARCHITECTURE §5.

**The guard was a correction, not an addition.** `mv_compose.hlsl` already carried
`if (abs(pw) < 1e-8)` under a comment reading *"a zero or negative w is behind the previous
camera"* — and `abs()` let every negative `pw` straight through, so a point genuinely behind the
previous camera was reprojected instead of rejected. The predicate is now `pw <= 0.0`, which is
what the comment always said, is exact, and needs no constant. A magnitude backstop at 1.0 UV was
added on **both** paths, because the mover path can produce an absurd vector at a cut just as the
reprojection path can.

*The absolute epsilon was wrong on its own terms too:* `pw` carries world units, and the same shape
of guard on the sibling — `abs(prev_w) < 1e-5` — rejected exactly 0.0000% of every window across
three sessions, while the defect it was written for produced motion vectors of 122 139 932 px.

**The scene-cut reset is plumbed and deliberately inert here, and that is not an oversight.**
`EvaluateParams::reset` was never assigned in any of the four sibling projects, so DLSS accumulated
history across every transition. The AC siblings key their detector on `f[28..31]`
(`MaxViewDepthParams`), confirmed from each game's own disassembly. Wildlands is a different engine
— 80 cbuffer floats rather than 32 — so the same indices would be a ported *constant* rather than a
ported *method*. `k_cut_count` is 0, the cut test compiles out, and only the always-on churn
profiler runs. **One run with a fast-travel transition is what fills it in**; the decision table is
in the current-state block at the top of this file.

### 2026-08-20 — run 5 (`WL-006`) — **Phase 4 CONFIRMED, at three resolutions**

User report: *"game looks good to me at both 100% and 50% resolution scale."* 1592 lines, 89
intervals, no warning or error anywhere. The user also exercised 80%, which was not asked for and
is worth having.

| what | result |
|---|---|
| the seven-part key | **45 intervals of `inspected=120 matched=120`**, and it engaged within one interval of each resolution change |
| the redirect | `redirected=120`, `evaluate ok=120 failed=0`, `upscale delivered=120` |
| the capture chain | `captured=120 evaluated=120 delivered=120`, `dropped aged=0 full=0 pending=0` |
| the disengage path | never fired — `failed=0` for the whole session |
| the one-frame engage cost | visible and exactly as designed: `MATCHED` → latch → *"no capture is waiting for this frame"* → delivering from the next frame on |
| the transient at a resolution change | `not matched: [source is not the render size]` for one draw, then clean. The key declines rather than mispairing, which is the whole point of it |
| mip bias | `-1.999` at 50%, `-0.999` at 100% — NVIDIA's formula, tracking the ratio |
| 80% (2752×1152) | engaged and delivered, unprompted |

**The `no-entry` intervals are the design working.** Three intervals read
`matched=120 redirected=0 no-entry=120` with `TAA draws=0.00/frame` and `captured=0` beside them:
the game runs no temporal resolve in its video-options menu. The blit is handed nothing, declines,
and the game's own frame stands. Same shape as the AC family's B24, harmless here only because the
redirect requires a capture from *this* frame rather than reaching for the last one delivered.

**And one thing the run caught about the log rather than the mod:** the `resolution:` line still
read *"the game is scaling the frame up and this mod is not"* — true until `WL-006` shipped, printed
45 times in intervals whose own header said `UPSCALING 1720x720 -> 3440x1440`. Fixed in its own
commit. *A diagnostic that outlives the state it described is worse than no diagnostic; it is a
confident false statement in the place a reader goes to be told the truth.*

### 2026-08-20 — `WL-007` (built; measured by run 6, above)

Two commits, deliberately separate, and a third that is neither.

- **Phase 5.** Only the `draw` route is subscribed. `[Debug] SubscribeAllDrawRoutes=1` restores all
  three. Registered late from `init_device`, because `register_events()` runs in `DllMain` under the
  loader lock before the ini exists.
- **The report stops printing route columns nobody is watching** — `NOT SUBSCRIBED`, in those words.
  A structural zero there would have read exactly like the measurement that justified dropping the
  subscription, and would have renewed its own evidence forever.
- **An always-on warning replaces what the subscription bought**: TAA shader matched at pipeline
  creation + zero draws in 1 800 frames names the one failure this trade can introduce, for one
  compare per present.
- **The overlay's "Jitter convention" combo is removed** (separate commit, no behavioural change) —
  a test instrument whose test is over. The ini key stays.

### 2026-08-20 — `WL-006` (built; run 5 above)

**Phase 4.** `0xC07F32E0`'s `t0` is rebound to a display-resolution DLSS result. One behavioural
variable, and everything about DLAA is untouched.

- **The evaluate moved to the blit.** It cannot stay at the TAA draw: the frame it has to
  reconstruct does not exist there. The 2026-08-18 trace shows a compute post pass off RTV1 (which
  also does the film grain — the hash-noise sequence is in its own bytecode), a half-resolution
  chain, and a composite, all between the resolve and the stretch.
- **The passthrough writes BOTH render targets.** RTV0 becomes the history copy; **RTV1** is what
  the post chain reads. The reference implementation writes RTV0 only, which is right on its
  engines and would have been a silent whole-frame ghost here.
- **Seven positive conditions** replace the AC pairing key, which run 3 had already killed
  (`known=0`). Each failure logs which condition missed.
- **`note_composite_draw` stops redirecting** and keeps every counter. Its redirect could only have
  fired on a coincidence, and that coincidence — `0x4671BB12` doing the final UI blit — is the
  dangerous one.
- **Ten consecutive failed upscale evaluates disengage upscaling**, because in upscale mode a
  failure is not a vanilla frame: the TAA draw was skipped and its targets hold raw jittered colour.
- **`StateGuard` gained a full-graphics mode**, used at that one site, because the evaluate now
  stands between the game's bindings and the draw that consumes them. Whether NGX disturbs the
  graphics stages is behind a DLL we cannot read — the same class of fact as `UpdateSubresource`
  and the jitter sign, both of which cost a run.
- New: `[DLSS] Upscaling` (default 1), a Home-panel tick box that reports which of the two is
  actually scaling, and a per-interval `upscale:` line whose four gaps are four distinct failures.

**And a ninth silent inheritance, caught before it reached a build:** the passthrough's single
`CopyResource`. It is recorded in the eight-things block above rather than in the table, because
what makes it interesting is only that the trace was read before the code was written — the same
move that closed six of the original eight.

### 2026-08-20 — run 4 (`WL-004`) → **`WL-005`: the jitter sign was inverted**

User report: *"4 seems to be sharper, can't really tell if it has more detail or not. 3 (negate
both) also looks fine, softer but seems more stable? 0 just looks wrong in certain cases, has
wobbling artifacts. Halve and double change how picture is displayed but I prefer neither. Preset F
overall looks worse than K no matter the jitter option."*

Dwell time, from the log: **4 → 180.5 s, 3 → 171.7 s, 0 → 91.4 s**, against 2.3 s and 2.4 s for the
single-axis negations. 49 changes, mostly at 3440×1440. Reflex was on (mode 2) this run.

| finding | status |
|---|---|
| NGX wants `-cb5[12].xy` | ✅ **shipped in `WL-005`**, on four independent lines: the game's disassembly, guide §3.7.3.4 (jitter must share the motion-vector direction system, and this game's MV scale is `+width` where the AC games' is `-width`), guide §8.4.1.6.c (negating is the prescribed remedy for engines that flip it), and the A/B |
| "no jitter looks sharper" | ✅ explained: *sharper with no more detail* is less antialiasing, not more reconstruction — the user's own wording is the diagnosis. RCAS is the supported answer |
| jitter magnitude | ✅ ruled out. Halve and double both rejected; ±0.25 is the D3D 2× MSAA pair and the game un-jitters by exactly it |
| preset F | ✅ **worse than K on this game**, across seven live switches. K stays the default |
| run 3's "the sign does not matter" | ❌ **wrong, and corrected.** A dwell-time artifact: seconds per setting against a DLSS history cleared on every change |

**The lesson worth keeping.** A sweep needs dwell time proportional to what it measures. A control
that resets a temporal accumulator cannot be judged in the seconds after it moves, and a flat result
from a fast sweep measures the transient rather than the settings. Run 3 produced a confident
conclusion from exactly that, and it reached three documents before run 4 removed it.

### 2026-08-20 — `WL-004` (built; run 4 above)

- **`JitterTransform` gains 5 (halve) and 6 (double)** — NVIDIA's own debug configs 1 and 5. The
  sign axis came back flat in run 3; magnitude is the only one left, and it is two dropdown entries.
- **`jitter prevBias` retargeted** at the relationship run 3 established, so it reports normal
  operation as normal and a cbuffer layout change as a change.
- Default behaviour unchanged. The deployed ini carries `JitterTransform=4`.

### 2026-08-20 — run 3 (`WL-003`) — **jitter wired and correct; DLSS gets almost nothing from it**

User report: *"All of them look about the same to me, no artifacts wobbling or anything, 'as-is' has
some disocclusion but not much. Forced zero (run-1) looks the sharpest and with most detail"* — with
RCAS **and** the game's own `SharpenLevel` both at 0, across LOD bias values. 40 transform changes
swept across ~3 minutes, mostly at 3440×1440.

**No wobble at any setting.** Run 2's wobble was the 50% Resolution Scale doubling every sub-pixel
error on screen — the confounder this run was designed to remove, removed.

| question | answer |
|---|---|
| the jitter pattern | **2-phase diagonal, settled.** 16 consecutive frames, strictly alternating ±(0.25, 0.25), both resolutions. Not a 4-phase rotated grid |
| `cb5[12].zw` | **the current jitter in UV.** `prevBias × renderSize` = ±0.250 px at 1720×720 *and* 3440×1440 — the raw value halves as the width doubles. `cb5[12]` holds the jitter twice, `(x_px, y_px, x_uv, y_uv)` |
| our motion vectors | **clean.** `mv_compose.hlsl` transcribes the game's own `uv + mv + jitter_uv` composition verbatim. The alternating-half-pixel-error hypothesis is dead |
| Phase 4's pass | `0xC07F32E0`, **1.00 draws/frame**, `larger=120/120` — the scaling pass on every frame. `known=0`: its `t0` is the post chain's output, not a TAA target |
| its event route | `via draw=120 indexed=0 indirect=0` — **Phase 5 is cleared** to drop `draw_indexed` |
| the four sign conventions | **visually indistinguishable** |

**The flatness is the finding.** If NGX were extracting real sub-pixel information from two positions
on one diagonal, the three wrong conventions would look clearly worse. They do not — so there is
almost no sub-pixel signal to get right, and what remains is the resampling cost of telling DLSS a
jitter at all. Zero avoids it. DLSS ends up a temporal antialiaser on this game rather than a
reconstructor, and that is a property of the engine's 2× TAA, not of the integration.

**Also: the `prevBias` probe's verdict string was wrong and its numbers were right.** It printed
`NO MATCH` 184 times against a relationship nobody had established, and the values printed beside it
are what settled the real one. *Print the number next to the verdict; the verdict is a hypothesis
and the number is the measurement.*

### 2026-08-20 — `WL-003` (built; run 3 above)

One behavioural variable, and it is a live control rather than a build: `[Debug] JitterTransform`,
five positions, history-resetting, exposed in the Home panel only at `LogLevel=2`.

- **Why a sweep rather than a decision.** The game's jitter is a symmetric 2-phase diagonal, and
  for that pattern all four sign conventions are legal-looking while exactly one is right. The
  disassembly settles what the game means by `cb5[12].xy`; nothing in any shader settles what
  NVIDIA's DLL means by `InJitterOffsetX/Y`. Five positions in a dropdown answer in one session
  what four builds would otherwise cost — and position 4 (forced zero) reproduces run 1 exactly, so
  the run can also kill "the jitter is not the cause at all".
- **`jitter seq`** — sixteen consecutive frames, because the report's own period is even and could
  not tell a 2-phase pattern from a 4-phase one.
- **`jitter prevBias`** — `cb5[12].zw` in pixels against the frame-to-frame jitter delta, testing
  whether the engine cancels jitter out of its velocity buffer or leaves it for us to inherit.
- **`0xC07F32E0` matched** as `Kind::upscale_blit` — measurement only; the redirect is gated on an
  upscale delivery and DLAA never has one.
- **Scanner bounded by ratio** (4× per axis), after run 2 spent 8 of 10 finding slots on stale LUT
  bindings.

### 2026-08-20 — run 2 (`WL-002`) — **both fixes landed; the jitter is a 2-phase diagonal and it wobbles**

User report: *"There seems to be some wobble when moving, hard to notice when standing still."* Two
Resolution Scale changes during the session (0.5 → 1.0 at 16:34:25, back to 0.5 at 16:35:09).

**Defect 1 is fixed, and the diagnosis was exactly right.**

| | |
|---|---|
| `jitter: the game writes the TAA cbuffer via` | **`UpdateSubresource`** — the WL-002 hypothesis, confirmed by name |
| `jitter own / fallback / unresolved` | `120 / 0 / 0` every gameplay interval |
| `cb writes` | `120 (map=0 update=120 updcmd=0)` — one write per frame, all on the new route |
| `fprint-rejected` | non-zero (356–942) — the fingerprint rejecting other 320-byte buffers adopted by size, i.e. doing its job. One rejection printed its values in full: an all-zero write |
| `captured / evaluated / delivered` | `120 / 120 / 120`, `TAA via draw=120 indexed=0 indirect=0` |
| warnings, errors, format mismatches | **none**, in 2111 lines |

**Finding 1 — the jitter is a fixed 2-phase diagonal.** `±(0.2500, 0.2500)`, alternating, `largest
0.2500 px`, identical at 1720×720 and 3440×1440. The D3D 2× MSAA sample pair used as a two-frame
TAA. DLSS wants 8+ well-distributed phases; two positions on one diagonal is the degenerate case.

⚠ **And the report could not actually prove that.** It samples once per `LogIntervalFrames`, which
is even, so it can only ever see the even-indexed phases — a 4-phase rotated grid would produce the
identical output. 37 samples all on one diagonal read as proof and were nothing of the kind.
`WL-003` prints sixteen consecutive frames. *A diagnostic's sampling period is part of the
diagnostic.*

**Finding 2 — Phase 4's consumer is `0xC07F32E0`**, found by the scanner in the run's first two
seconds and then read out of its own 440-byte disassembly: two samples at the destination's UV
(colour and depth) plus a depth write. The sampler does the stretching. Phase 4 = DLSS at display
resolution, rebound to its `t0`.

**Finding 3 — the scanner is noisy.** It reported a 4×4 LUT and a 64×64 noise texture as scaling
sources, because a draw's SRV slots keep whatever the previous draw left bound. 8 of 10 finding
slots gone in two seconds, and it then stopped looking. Bounded by ratio in `WL-003`.

**Confounder for the wobble, named before designing round it:** run 1 ran at 3440×1440, run 2 almost
entirely at 1720×720 stretched 2× by the game's own blit. A half-pixel instability at half
resolution is a whole pixel on screen. Run 3 starts at 100%.

**Also measured:** NGX evaluate 4.32 ms mean at 3440×1440 here against 9.91 ms in run 1 at the same
resolution and preset. That number is mostly the D3D11 rendezvous (B11) — it measures how much GPU
work was queued in front of it, not NGX's own cost — so it is not comparable across sessions and
should not be quoted as one. Phase 5 needs its own measurement, not this one.

### 2026-08-19 — `WL-002` (built; run 2 below)

One behavioural change and a pile of instruments, both driven by run 1's log rather than by a guess.

- **Jitter: watch `update_buffer_region` and `update_buffer_region_command`.** Wildlands' TAA
  constant buffer is `DEFAULT`-usage and written with `UpdateSubresource`; the inherited shadow only
  watched `Map`/`Unmap`, so it never fired and NGX received `(0,0)` all run. The absorb path is now
  factored so every route shares one fingerprint and one shadow.
- **`fprint-rejected` counter**, so `update=0` cannot mean both "the route never fires" and "the
  route fires and the fingerprint is wrong". The first rejection is logged in full, with the values.
- **`jitter value:` line** — the magnitude, not just the count. `own=N` with a flat `0.000` is a
  measurement that the game does not jitter, and that is a finding rather than a null.
- **`[Debug] ScanScaling`** — the Phase 4 scanner. Draws and dispatches, gated on the game actually
  rendering below display resolution, bounded per frame and in total, and it states its own null.
- **`status::render_width/height`**, published from the TAA draw's own output texture.
- The `dispatch` subscription is registered from `init_device` and only when the key is on, so the
  shipping build pays nothing for a recon feature.

### 2026-08-19 — run 1 (`WL-001`) — **PASS, with two silent defects in the log**

User report: DLAA at 3440×1440, no artifacts. RCAS sharpening, texture LOD bias and Reflex all
confirmed working. Resolution Scale 0.5 confirmed to render at 1720×720 internally.

**What the counters confirmed** (steady state, 120-frame intervals):

| | |
|---|---|
| `captured / evaluated / delivered` | `120 / 120 / 120` — every interval, `dropped aged=0 full=0 pending=0` |
| `TAA via draw / indexed / indirect` | `120 / 0 / 0` — the disassembly was right, and the other two routes can now be dropped |
| `TAA draws` | `1.00/frame`, `skipped=120` — one resolve a frame, all of them replaced |
| `motion dispatched / decoded` | `120 / 120` |
| topology | every slot, both RTVs, both cbuffer sizes and `context is IMMEDIATE` matched §1c exactly |
| the game's sampler at s10 | `filter=0x00 address=3/3` — **point** filtering, clamped. Borrowing it rather than creating a linear one (code-review fix 5) was correct, and a trace could never have said so |
| delivery-format mismatch warning | absent |
| NGX evaluate | 9.91 ms mean at 3440×1440 preset K; 3.96–4.77 ms at 1720×720 |
| `reflex latency` | `unavailable - the driver filled none of its 64 frame reports` — the known open issue, reflex-injection R10 |

**Defect 1 — jitter never read.** `jitter own=0 fallback=120 unresolved=120 | map writes=0
rejected=11621`, all session. The buffer was identified and never seen written: the game uses
`UpdateSubresource`, not `Map`. NGX got `(0,0)` for every frame of the run. The `unresolved` liveness
field is the only reason this was diagnosable rather than ambiguous. Fixed in `WL-002`.

**Defect 2 — the upscaling pass is not `0x4671BB12`.** At Resolution Scale 0.5 that shader ran 360
times an interval, 1720×720 → 1720×720, `larger=0` throughout. Phase 4's first design is dead; the
scanner in `WL-002` replaces the assumption with a measurement.

**Also learned:** the `DumpCBuffers` dump only fires on a *resolved* buffer, so `DumpCBuffers=8`
printed nothing at all — a diagnostic that was structurally unreachable behind the very bug it
would have diagnosed. Left as-is; it becomes reachable the moment the jitter resolves, which is
exactly when it is wanted.

### 2026-08-19 — `WL-001`

Ported from `AC Odyssey DLSS` `ODY-006`. The first commit in this repository is the verbatim Odyssey
tree; `git diff a706d2b..HEAD` is an exact statement of everything the port touched.

- Phase 0 closed offline from `shadercontainer_engine_win64_f.dll` + `fxc /dumpbin`.
- Immediate-context inline evaluate; deferred path kept as a fallback.
- `mv_compose.hlsl` replaces `mv_decode.hlsl`.
- `DlaaDelivery` removed (ARCHITECTURE §2f).
- New instruments: per-route TAA counters, one-shot topology dump, `DumpCBuffers`, `MotionClamp`,
  an always-on delivery-format mismatch warning.
