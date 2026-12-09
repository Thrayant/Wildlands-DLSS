#pragma once

#include <cstdint>

// The Ghost Recon Wildlands shaders we care about, identified by CRC-32 over the raw DXBC blob.
//
// UNUSUALLY FOR THIS FAMILY OF MOD, THESE ARE NOT A HYPOTHESIS. Every number in this file was read
// out of the game's own disassembly, not inferred from a trace:
//
//   1. A Luma Graphics Analyzer trace of a real Wildlands frame
//      (`TraceDump_2026-08-18_03-38-04.jsonl`, 3440x1440, Supersampling 1.0, AntiAliasingMode 2,
//      SDR) named the passes and their bound resources.
//   2. `tools/extract-shaders.py` then found each of those shaders INSIDE
//      `shadercontainer_engine_win64_f.dll` - the game ships its entire shader set as plain,
//      uncompressed DXBC blobs in that DLL - and `fxc /dumpbin /Fc` turned them into the
//      disassembly in `recon/`.
//
// The two tools agree on the identity because they hash the same way: plain CRC-32 over the whole
// DXBC blob (ReShade's `utils/crc32_hash.hpp`, polynomial 0xEDB88320, i.e. zlib's crc32). That is
// what made a static extraction possible at all, and it is why the register numbers, the jitter
// offset, the motion-vector convention and the depth ordering below are transcriptions rather than
// guesses. See docs/ARCHITECTURE.md §1.
//
// They remain a POSITIVE GATE: a game patch that changes a pass changes its hash, and the correct
// response to a miss is "the mod does nothing", never a crash.
namespace dlssdx11::shaders
{
	enum class Kind : uint8_t
	{
		none = 0,

		// The TemporalAA resolve. This is the draw DLSS replaces.
		taa,

		// A single-`sample` full-screen copy the engine reuses everywhere. Run 1 proved it is NOT
		// the pass that scales the frame; it is kept matched because `capture::note_composite_draw`
		// measures what it samples and what it writes, and that measurement is what killed the
		// assumption.
		composite_sdr,

		// The pass that DOES scale the frame. Named by the run-2 scanner, then read out of its own
		// disassembly. See k_hash_upscale_blit.
		upscale_blit,

		// The tonemap, k_hash_tonemap. Tracked since the vignette fix (src/vignette.h): its draw is issued
		// with the vignette's exponent zeroed while DLSS runs, and the vignette re-applied after DLSS.
		tonemap,
	};

	// ---- the TAA resolve -----------------------------------------------------------------------
	//
	//   0xB7909055   ps_5_0, VS 0x6FDEE99B, a plain non-indexed Draw(6) TRIANGLELIST full-screen
	//                quad on the IMMEDIATE context, viewport = full render resolution, depth and
	//                stencil disabled. One draw per frame; there is no tile-list variant set the
	//                way Assassin's Creed Odyssey had.
	//
	//   t0  R10G10B10A2_UNORM  current colour, POST-TONEMAP and GAMMA-ENCODED.
	//                          Its ALPHA is the "this pixel has a velocity" flag, written by the
	//                          tonemap (0x0B34EFD7) from a full-res R8_UNORM mask at its t7.
	//   t1  R10G10B10A2_UNORM  previous frame's colour - game TAA internals, unused by us
	//   t2  R32_FLOAT_X8X24    THE DEPTH BUFFER, reversed-Z: near = 1, far = 0. See k_depth_far.
	//   t3  R10G10B10A2_UNORM  previous frame's resolved output (history) - unused by us
	//   t4  R10G10B10A2_UNORM  previous frame's pre-TAA colour - unused by us
	//   t5  R16G16_FLOAT       motion vectors, DYNAMIC OBJECTS ONLY. See mv_compose.hlsl.
	//   b1  CB1[161]           the engine's global cbuffer (3008 bytes bound)
	//   b5  CB5[19]            the TemporalAA cbuffer (320 bytes bound) - sizes, jitter, matrices
	//   RTV0, RTV1             R10G10B10A2_UNORM, and the shader ends
	//                            mov o0.xyzw, r1.xyzw
	//                            mov o1.xyzw, r1.xyzw
	//                          so THE TWO TARGETS RECEIVE IDENTICAL CONTENT. RTV0 feeds the
	//                          history copy, RTV1 feeds the post chain and the screen. We deliver
	//                          into both, because that is what the pass we replace does.
	constexpr uint32_t k_hash_taa = 0xB7909055u;

	// ---- the full-screen copy ------------------------------------------------------------------
	//
	//   0x4671BB12   ps_5_0, ONE instruction: `sample o0.xyzw, v1.xy, t0.xyzw, s0`.
	//
	// The engine issues it at least three times a frame - post-chain output into the UI layer, the
	// UI layer into the swapchain, and a 256x256 render-to-texture on a deferred list. A single
	// bilinear sample of the scene IS the game's upscaler when the render resolution is reduced,
	// which is the same shape Assassin's Creed Origins and Odyssey had at their UI composite, so
	// this is where Phase 4 takes over. Identification is by what it samples and what it draws
	// into, never by the hash alone - see capture::note_composite_draw.
	constexpr uint32_t k_hash_composite_sdr = 0x4671BB12u;

	// ---- the pass that actually stretches the frame --------------------------------------------
	//
	// 🔴 THIS IS PHASE 4's CONSUMER, AND IT IS NOT THE COPY ABOVE. The design assumed 0x4671BB12
	// because that is the shape both Assassin's Creed mods took over. Run 1 measured 360 of those
	// draws in one interval at Resolution Scale 0.5, every one of them 1720x720 -> 1720x720, and
	// `larger` flat at 0 for the whole session. A D3D11 copy cannot resize, so the remaining space
	// was closed to a draw or a dispatch, and `[Debug] ScanScaling` in WL-002 found it in the first
	// two seconds of run 2:
	//
	//   SCALING DRAW: shader 0xC07F32E0 reads slot 0 1720x720 fmt=24 -> writes 3440x1440 fmt=28
	//   SCALING DRAW: shader 0xC07F32E0 reads slot 1 1720x720 fmt=41 -> writes 3440x1440 fmt=28
	//
	// `tools/extract-shaders.py 0xC07F32E0` + `fxc /dumpbin /Fc` is the whole of it - 440 bytes,
	// three instructions:
	//
	//   sample o0.xyzw, v1.xy, t0.xyzw, s12      // colour, at the DESTINATION's uv
	//   sample r0.x,    v1.xy, t1.xyzw, s10      // depth
	//   mov    oDepth,  r0.x
	//
	// It samples colour AND depth at the target's own UV and writes both, so when the target is
	// larger than the source the SAMPLER does the upscaling - a plain bilinear stretch. That is
	// the "the game is scaling the frame up and this mod is not" line in the report, in three
	// instructions.
	//
	// Phase 4 is therefore: run DLSS render -> DISPLAY resolution, and rebind t0 to the result.
	// The stretch becomes a 1:1 sample and the depth write is left exactly alone, because it feeds
	// depth-testing for whatever the engine draws afterwards and has nothing to do with the image.
	//
	// It is matched here in WL-003 as PURE MEASUREMENT: `note_composite_draw` gates its redirect on
	// an upscale delivery existing, and in DLAA there is never one. What the run buys is whether
	// this draw's t0 is a texture we watched the TAA write (`known`) or the post chain's own output
	// (`unknown`) - which decides where Phase 4 can insert, and is the one thing the disassembly
	// cannot say.
	constexpr uint32_t k_hash_upscale_blit = 0xC07F32E0u;

	// ---- the tonemap: WATCHED, never tracked, never touched ------------------------------------
	//
	// 0x0B34EFD7 is the pass that writes the TAA colour's ALPHA, and that alpha is not decoration.
	// It is the per-pixel "this pixel has a velocity of its own" flag, written from a full-res
	// R8_UNORM mask at the tonemap's t7 - and it is the BRANCH SELECTOR in mv_compose.hlsl:
	//
	//     const float flag = (depth < 0.005) ? 0.0 : alpha;
	//     if (flag > 0.0)  read the object's own velocity from the game's t5
	//     else             reproject from depth and the camera matrix
	//
	// 🔴 WHY A HASH WE NEVER MATCH IS WORTH WATCHING ANYWAY. An HDR mod - RenoDX and anything
	// built like it - replaces tonemappers by hash and upgrades render-target formats. A
	// replacement that writes `float4(colour, 1.0)`, which is the most natural thing to write,
	// sets that flag EVERYWHERE. Every non-sky pixel then reads t5, which covers moving objects
	// only and is zero for static geometry, so the whole world gets zero motion while the camera
	// moves and the frame smears on pan. Alpha dropped to 0 is the milder mirror image: static
	// geometry stays right and vehicles and people ghost.
	//
	// Neither has a counter. The compose dispatch runs, motion decodes, delivery succeeds, every
	// number in the report is perfect, and the only symptom is in the picture - where it looks
	// exactly like a motion-vector sign error, which is a diagnosis this family has already paid
	// for once (docs/ARCHITECTURE.md §2k).
	//
	// So it is watched at PIPELINE CREATION. It was deliberately not a Kind until the vignette fix
	// (src/vignette.h) needed its DRAW: it now enters the tracked-handle array as Kind::tonemap, and
	// the per-draw cost is the one compare every tracked draw already pays.
	constexpr uint32_t k_hash_tonemap = 0x0B34EFD7u;

	// ---- RenoDX's replacements for the two passes above, by hash ---------------------------------
	//
	// 🔴 READ THIS BEFORE TRUSTING ANY HDR REASONING IN THIS FILE OR IN ARCHITECTURE 2o.
	//
	// The HDR add-on people actually install on this game is `renodx-anvilnext2.addon64` - "RenoDX
	// for Anvil Next 2 Engine", the ENGINE-level profile, not a per-game one. ARCHITECTURE 2o used
	// to say it "cannot apply its hash-keyed tonemapper replacement, there being no Wildlands
	// profile in it". THAT IS FALSE for this add-on, and the correction was read straight out of
	// its binary rather than argued:
	//
	//   * RenoDX hashes shaders with compute_crc32 over the whole DXBC blob - the SAME function
	//     over the SAME bytes as this mod. Its hashes and ours are directly comparable.
	//   * Its 23 embedded replacement shaders are keyed by 25 target hashes, and TWO of them are
	//     ours: 0x0B34EFD7 (the tonemap) and 0xB7909055 (the TAA resolve we capture).
	//   * Pairing was confirmed by disassembly, not by size: the TAA replacement carries an
	//     identical dcl_ set (t0/t2/t5, s10/s12, CB1[161], CB5) and the same instruction skeleton,
	//     161 lines against the game's 150. The tonemap replacement is the game's declarations
	//     plus one addition - `dcl_constantbuffer CB13[6]`, which is RenoDX's own settings buffer.
	//
	// ✅ AND THE HAZARD 2o RANKED FIRST DOES NOT FIRE. Both replacements preserve the alpha:
	//
	//     game TAA      mad     r1.w, r7.w, l(0.250000), r0.y   ; then mov o0.xyzw, r1.xyzw
	//     renodx TAA    mad_sat r0.w, r7.w, l(0.250000), r5.y   ; then mov o0.xyzw, r0.xyzw
	//
	// The only difference is the saturate, and mv_compose tests `flag > 0.0` - clamping to [0,1]
	// moves no pixel across that boundary. The tonemap pair is even closer: both sample t7.yzwx
	// with s10 into r1.w at the same instruction and both end `mov o0.xyzw, r1.xyzw`, RenoDX
	// rewriting only r1.xyz. Neither replacement touches the velocity flag.
	//
	// So these two constants are NOT a gate and NOT a Kind. They are witnesses, and what they
	// witness is LOAD ORDER, which nothing else in this process can see. Both add-ons hook
	// create_pipeline; whichever runs first decides what the other one hashes:
	//
	//   we hash first    -> we see 0xB7909055 + 0x0B34EFD7, match, capture, and DLSS runs. But
	//                       `game_tonemap_present` is then true, so capture.cpp derives hdr=false
	//                       over pixels RenoDX has already made linear scRGB. Wrong colours.
	//   RenoDX first     -> we see 0x6970B92A + 0x8EA4C7E2, our TAA gate MISSES, and the mod does
	//                       nothing at all (fail-toward-vanilla, ARCHITECTURE 2o.3).
	//
	// Seeing an original tells us we were first; seeing a replacement tells us they were. Watching
	// both means neither answer can be inferred from a silence.
	constexpr uint32_t k_hash_taa_renodx     = 0x6970B92Au;
	constexpr uint32_t k_hash_tonemap_renodx = 0x8EA4C7E2u;

	// The add-on's own module name, for a presence check that does not depend on hashing anything.
	// Two independent instruments for one fact: if the module is loaded and neither hash above has
	// been seen, that is a THIRD state - a RenoDX build whose profile is not this one - and it must
	// not be reported as "no HDR add-on present".
	constexpr const wchar_t *k_renodx_module = L"renodx-anvilnext2.addon64";

	// The format the TAA colour chain is expected to be in. A witness, not a gate - nothing is
	// refused for failing it. An HDR mod upgrading the chain to R16G16B16A16_FLOAT is precisely
	// what flips capture.cpp's `hdr` flag, and that flag is derived from the FORMAT rather than
	// from the encoding: it tells NGX "this colour is linear" on the evidence of a container.
	// Worth a log line at the moment it changes, because everything downstream follows it.
	constexpr uint32_t k_taa_colour_format_expected = 24;  // DXGI_FORMAT_R10G10B10A2_UNORM

	// There is no separate HDR variant, because there is no HDR path: Ghost Recon Wildlands has no
	// HDR output mode. The colour chain is R10G10B10A2_UNORM from the tonemap to the swapchain
	// blit, which is itself R8G8B8A8_UNORM. `capture.cpp` still derives its `hdr` flag from the
	// actual colour format at the draw, so if a future patch or a wrapper ever produced FP16 here
	// the flag would follow the texture rather than a compile-time assumption.
	constexpr Kind kind_for_hash(uint32_t hash)
	{
		switch (hash)
		{
		case k_hash_taa:            return Kind::taa;
		case k_hash_composite_sdr:  return Kind::composite_sdr;
		case k_hash_upscale_blit:   return Kind::upscale_blit;
		case k_hash_tonemap:        return Kind::tonemap;
		default:                    return Kind::none;
		}
	}

	constexpr const char *kind_name(Kind kind)
	{
		switch (kind)
		{
		case Kind::taa:           return "TAA";
		case Kind::composite_sdr: return "fullscreen-copy";
		case Kind::upscale_blit:  return "upscale-blit";
		case Kind::tonemap:       return "tonemap";
		default:                  return "none";
		}
	}

	// ---- where the TAA draw keeps things -------------------------------------------------------
	//
	// Wildlands binds the TAA's inputs at t0..t5, not in the eighties the way the AnvilNext
	// Assassin's Creed titles did. Nothing is shared with those numbers; do not carry a slot across
	// from either sibling project.
	//
	//                  Origins   Odyssey   Wildlands
	//   colour           t86       t85       t0
	//   motion           t87       t86       t5
	//   depth            t88       t87       t2
	//   camera CB        b1        b2        b1   (the engine global; cb1[160].x only)
	//   TemporalAA CB    b5        b6        b5
	constexpr uint32_t k_taa_srv_colour   = 0;
	constexpr uint32_t k_taa_srv_prev     = 1;
	constexpr uint32_t k_taa_srv_depth    = 2;
	constexpr uint32_t k_taa_srv_history  = 3;
	constexpr uint32_t k_taa_srv_prevcol  = 4;
	constexpr uint32_t k_taa_srv_motion   = 5;
	constexpr uint32_t k_taa_srv_count    = 6;   // t0..t5 in one PSGetShaderResources

	constexpr uint32_t k_taa_cb_global    = 1;   // CB1[161]; we read cb1[160].x
	constexpr uint32_t k_taa_cb_temporal  = 5;   // CB5[19]; sizes, jitter, the reprojection matrix

	// The sampler slot the TAA takes every CURRENT-frame tap through - colour, depth and motion all
	// go through `s10` in the disassembly. (`s12` is its second one, used for the history fetch at
	// an arbitrary reprojected UV and for one offset gather.)
	//
	// The motion-compose pass borrows this sampler rather than creating its own, because a trace
	// records which sampler slot a draw used and never the sampler's STATE - so whether these taps
	// are point-filtered or bilinear is not something this project can know. Borrowing makes the
	// question moot instead of answered; capture.cpp has the argument and logs the filter it got.
	constexpr uint32_t k_taa_sampler      = 10;

	// The slot the full-screen copy samples from, and therefore the slot Phase 4 rebinds.
	constexpr uint32_t k_composite_srv_scene = 0;

	// ---- the TemporalAA cbuffer, by float index ------------------------------------------------
	//
	// 320 bytes bound, CB5[19] declared. These indices are float offsets into that buffer, i.e.
	// `float4 cb5[n]` lives at floats [4n .. 4n+3]. Every one is used verbatim by the game's own
	// TAA and is transcribed into src/shaders/mv_compose.hlsl.
	//
	//   cb5[11].xy = 1/renderWidth, 1/renderHeight    floats [44][45]
	//   cb5[11].zw = renderWidth,  renderHeight       floats [46][47]
	//   cb5[12].xy = SUB-PIXEL JITTER, IN PIXELS      floats [48][49]
	//   cb5[12].zw = a UV bias added to the reprojected history UV   floats [50][51]
	//   cb5[13]    = row producing previous clip X    floats [52..55]
	//   cb5[14]    = row producing previous clip Y    floats [56..59]
	//   cb5[16]    = row producing previous clip W    floats [64..67]
	//   cb5[17].x  = horizontal UV scale for the PREVIOUS frame's buffers   float [68]
	//   cb5[18].xy = the game's own final blend weights - not ours
	//
	// The jitter is in PIXELS and is SUBTRACTED from the pixel coordinate by the game:
	//
	//   mad r0.yz, cb5[11].zzwz, v1.xxyx, -cb5[12].xxyx     // pixel = uv * size - jitter
	//
	// which is the same sign convention DLSS's InJitterOffsetX/Y uses, so the value is passed
	// through unchanged. DO NOT apply a UV->pixel conversion to it; that was a real shipped bug on
	// the Origins project and the shape of this expression is what rules it out here.
	constexpr uint32_t k_taa_cb_floats     = 80;  // 320 bytes / 4
	constexpr uint32_t k_jitter_float_x    = 48;
	constexpr uint32_t k_jitter_float_y    = 49;
	constexpr uint32_t k_render_inv_float  = 44;  // .x, .y
	constexpr uint32_t k_render_size_float = 46;  // .x, .y

	// The reversed-Z threshold the game itself uses to mean "this is far away, it has no velocity
	// of its own, reproject it from depth instead":
	//
	//   lt   r0.y, r4.z, l(0.005000)
	//   movc r0.y, r0.y, l(0), r3.w         // far => flag 0, else the colour's alpha
	//
	// A threshold of 0.005 only makes sense on a reversed-Z buffer, where it selects everything
	// past roughly 200x the near plane - i.e. distant geometry and sky. On a conventional 0 = near
	// buffer it would select the first half-percent of the frustum and be dead code. That, plus the
	// `div 1.0 / depth` the pass uses to normalise its neighbourhood depth ratios, is why the NGX
	// feature is created with DepthInverted.
	constexpr float k_depth_far_threshold = 0.005f;
}
