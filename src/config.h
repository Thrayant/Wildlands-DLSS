#pragma once

#include <atomic>

// Plain .ini next to the game exe, plus the live settings the overlay writes. See
// docs/ARCHITECTURE.md §7.
//
// Two rules that matter:
//  - NOTHING here may do file I/O on the present thread at frame rate. load() runs once off the
//    loader lock; save() runs only when the user lets go of a control. File I/O on the wrong
//    thread has deadlocked a game in this family of mod.
//  - The live values are atomics because the overlay writes them from the present thread while
//    the render thread reads them. A torn read of the sharpness float is a real bug, not a
//    theoretical one.
namespace dlssdx11::config
{
	// ---- live settings: written by the overlay, read by the renderer -----------------------

	extern std::atomic<bool>  enabled;    // master on/off

	// PHASE 4. Take over the pass that stretches a reduced-resolution frame (0xC07F32E0) and give
	// it a DLSS reconstruction at display resolution instead of a bilinear blow-up.
	//
	// 🔴 `[Debug] Upscaling`, AND IT IS NOT A PLAYER-FACING SETTING ANY MORE.
	//
	// It had an overlay checkbox until 2026-08-21 and should not have: upscaling is not a mode
	// anybody picks, it is what the game's own Resolution Scale already means. Below 100% the game
	// renders small and stretches; this replaces that stretch. At 100% there is nothing to stretch
	// and the same path is DLAA. Both Assassin's Creed mods work this way and neither ever had a
	// switch. Unticking it could only put the game's blurry bilinear stretch back, and a control
	// whose only setting is "worse" is a support burden.
	//
	// It stays as a DEBUG key, read-only from the ini and never written back by save(), because
	// the argument for having a switch at all was never about choice - it is that this is the one
	// setting whose failure mode is NOT a vanilla frame. In upscale mode the game's own TAA resolve
	// is skipped and its targets carry our raw jittered colour, so a redirect that does not happen
	// shows an UNRESOLVED image rather than the game's. There is an automatic disengage for the
	// repeated-failure case (capture.cpp), but a player who hits something else needs a recovery
	// that is not a rebuild, and a test run needs to A/B the phase live.
	//
	// It does nothing at Resolution Scale 1.0: at 1:1 there is no scaling pass to take over, the
	// latch never engages, and the capture stays on the DLAA path runs 1-4 proved.
	extern std::atomic<bool>  upscaling;
	extern std::atomic<int>   preset;     // NGX render-preset value, see presets() below
	extern std::atomic<float> sharpness;  // 0..1. 0 = sharpening pass skipped entirely.
	// WL-021 (ARCHITECTURE §9): DLSS gets the display-referred frame as IsHDR with an exposure measured from
	// the frame, so dark scenes stop smearing the light a vehicle carries. Presets K/J/F/E/Default only - L and
	// M measured slightly worse with it and keep the old LDR path. Always on since WL-022: no overlay control,
	// [Debug] AdaptiveExposure=0 is the recovery hatch. A change recreates the feature.
	extern std::atomic<bool>  adaptive_exposure;
	bool adaptive_exposure_applies(int preset);

	// Texture mip LOD bias.
	//   `mip_bias_auto` true  - the value is computed from the render/display ratio by NVIDIA's
	//                           formula every frame, and `mip_bias` is ignored.
	//   `mip_bias_auto` false - `mip_bias` is used verbatim, in mip levels, and stays put when the
	//                           Resolution Modifier moves.
	//
	// Auto is the default and should stay it: the correct value is a function of the ratio, so a
	// fixed number is wrong at every scale but one.
	extern std::atomic<bool>  mip_bias_auto;
	extern std::atomic<float> mip_bias;

	// NVIDIA Reflex. 0 = off, 1 = on, 2 = on + boost (max GPU clocks even when mostly idle).
	// Off by default: run 17 measured this game CPU-bound where it matters, which is where Reflex
	// has least to give, so it ships as something to measure rather than something assumed.
	int  reflex_mode();
	void set_reflex_mode(int mode);

	// WHERE the once-per-frame NvAPI_D3D_Sleep goes. 0 = nowhere, and the driver does the waiting
	// inside Present itself; 1 = before Present, inside ReShade's D3D11 lock; 2 = after Present,
	// holding nothing. See reflex.h - this exists because Reflex was costing 27-29% of the frame
	// rate against NVIDIA's own 4% budget, and the placement is the suspect.
	int  reflex_sleep_placement();
	void set_reflex_sleep_placement(int placement);

	// ---- `DlaaDelivery` IS DELIBERATELY ABSENT ON THIS GAME ---------------------------------
	//
	// The three Assassin's Creed mods carry a `DlaaDelivery` key (0 or 2, never 1) for bug B24:
	// their engine issues no temporal-AA resolve at all on 15-25% of cutscene frames, and what
	// flickers is which half of its ROTATING PAIR of output textures the later composite happens
	// to read - only one of them holds our last result. Route 2 fixes it by taking that pair out
	// of the delivery path.
	//
	// Neither half of that mechanism exists here, and the key would be worse than useless:
	//
	//   1. There is no rotating pair to get wrong. Wildlands records its TAA on the IMMEDIATE
	//      context, so we evaluate inline and deliver into the two render targets that draw had
	//      bound, in the same command stream, the same frame. Nothing is displaced, so nothing can
	//      be mispaired - a frame the engine skips simply re-presents our own last result.
	//   2. Route 2's redirect would be ACTIVELY DANGEROUS. It rebinds a full-screen copy's source
	//      texture, and on this game the shader it would match (0x4671BB12) is a one-instruction
	//      copy the engine reuses for several unrelated jobs - including the final blit of the
	//      finished, UI-composited image into the swapchain. Redirecting that one would replace the
	//      entire picture, HUD and all, with the bare DLSS output.
	//
	// So the key, its overlay control and its capture-side branch are all removed rather than
	// carried across as a dead option. The 0/2 numbering rule ("never renumber") applies to the AC
	// family, where the key means something.

	// ---- the preset table ------------------------------------------------------------------
	//
	// One table, shared by the overlay and (from Phase 3) the NGX code, so the label the user
	// picked and the value NGX receives can never drift apart. `ngx_value` is written to the ini
	// verbatim, so reordering this table does not silently change anyone's setting.
	//
	// Values and their comments come from the DLSS SDK's own nvsdk_ngx_defs.h, not from folklore.
	struct Preset
	{
		int         ngx_value;
		const char *label;
	};

	const Preset *presets();
	int           preset_count();
	int           preset_index_of(int ngx_value); // -1 if unknown
	const char   *preset_label_of(int ngx_value);

	// ---- diagnostics: ini-only, not exposed in the overlay ----------------------------------

	int log_level();
	int log_interval_frames();

	// Write each matched shader's DXBC blob next to the game exe, once per hash, then read it with
	// `fxc /dumpbin /Fc`. OFF by default - it is recon plumbing, not a feature. See the comment
	// above dump_shader_blob() in interception.cpp for why the port needs it at least once.
	bool dump_shaders();

	// Print the whole TemporalAA constant buffer, as floats, on the first N TAA draws that resolve
	// one. 0 = off, which is what ships.
	//
	// The jitter's offset inside that buffer (floats [48][49]) came out of the game's own
	// disassembly, so this is not how it was found - it is how a future patch that MOVES it gets
	// diagnosed from a log instead of from a wobble nobody can attribute. Consecutive dumps make
	// the jitter pair identifiable by eye: it is the only sub-pixel field that changes every frame.
	int  dump_cbuffers();

	// Keep the game's own guard in the motion-vector composition pass: it discards any velocity
	// longer than 5% of the screen in one frame. 1 = keep it (a verbatim transcription of the TAA,
	// and the default); 0 = pass the real vector through.
	//
	// Switchable rather than settled because the two differ only for objects crossing the screen
	// very fast, and a ZERO motion vector is not a neutral value - it asserts "the history for this
	// pixel is directly underneath me", which is the one thing it certainly is not. Whether DLSS
	// prefers the game's lie or the truth there is an empirical question no run has answered yet.
	bool motion_clamp();

	// PHASE 5. Subscribe to `draw_indexed` and `draw_or_dispatch_indirect` as well as `draw`.
	// 0 = only `draw`, which is what ships; 1 = all three, the pre-WL-007 behaviour.
	//
	// Subscribing to an event is what makes ReShade intercept it for the WHOLE PROCESS, and this
	// game issues ~5 900-8 400 draws a frame, essentially all of them indexed. Every one of those
	// built and dispatched an event that our handler then discarded, to serve a question three runs
	// have now answered the same way:
	//
	//   run 1   TAA via draw=120 indexed=0 indirect=0
	//   run 3   TAA via draw=120 indexed=0 indirect=0   + upscale-blit via draw=120 indexed=0 indirect=0
	//   run 5   the same, with Phase 4 built and actually running through the blit
	//
	// Both matched draws are plain non-indexed `Draw` calls, which the disassembly said before any
	// of those runs. This key exists because a game patch could move either pass onto another
	// route, and because the saving deserves a measurement rather than an assumption - it is the
	// A/B, and it needs a restart because ReShade subscriptions are taken once at load.
	bool subscribe_all_draw_routes();

	// [Debug] JitterTransform - WHICH SIGN CONVENTION NGX IS FED, and the only control that can
	// separate the two explanations run 2 left standing.
	//
	// Run 2 measured the game's jitter for the first time and it is a fixed 2-PHASE DIAGONAL
	// pattern: exactly (+0.25,+0.25) and (-0.25,-0.25), alternating every frame, identical at
	// 1720x720 and 3440x1440. That is the D3D 2x MSAA sample pair - a "2x TAA" - and it has an
	// awkward property: negating BOTH components maps the set onto ITSELF and merely swaps which
	// frame is which, while negating ONE rotates it onto the other diagonal. So all four sign
	// conventions are legal-looking, exactly one is right, and the three wrong ones each
	// misregister every frame by half a pixel in a different direction - which is a wobble that
	// only shows up in motion. The disassembly settles what the GAME means by cb5[12].xy
	// (`pixel = uv * size - jitter`); it cannot settle what NVIDIA's DLL means by
	// InJitterOffsetX/Y, because that is not a property of any shader. Same class of fact as the
	// UpdateSubresource one that cost run 1.
	//
	// 🔴 SETTLED BY RUN 4: NGX gets -cb5[12].xy, and dlss.cpp now applies that unconditionally.
	// The four arguments are in the comment above `float jitter_x` in dlss.cpp - the game's own
	// disassembly, NVIDIA's requirement that jitter share the motion-vector direction system
	// (guide §3.7.3.4), NVIDIA's own prescription for engines that flip it (§8.4.1.6.c), and the
	// run. These positions are modifiers applied ON TOP of that:
	//
	//   0 = shipping       the derived convention. Leave it here
	//   1 = negate X
	//   2 = negate Y
	//   3 = negate both    returns the RAW cb5[12] value - the pre-WL-005 behaviour
	//   4 = force (0,0)    no jitter at all: sharper-looking, but that is less antialiasing rather
	//                      than more detail, which is what run 4 established by asking for exactly
	//                      that distinction ("sharper, can't really tell if it has more detail")
	//   5 = halve          NVIDIA's own debug config 1
	//   6 = double         NVIDIA's own debug config 5
	//
	// 5 and 6 exist because run 3 found all four SIGN conventions visually indistinguishable, which
	// is itself the finding: if NGX were extracting real sub-pixel information from this pattern,
	// the three wrong ones would look clearly worse. They do not. Magnitude is the one axis the
	// sweep did not cover, and NVIDIA spend 8 of their own 20 debug configs on it
	// (utils/DLSS_Debug_Jitter_Configs.txt) - so it is cheap to rule out rather than argue about.
	// The disassembly does argue against it: the game un-jitters its own sample position by exactly
	// cb5[12].xy in pixels, and +-0.25 is precisely the D3D standard 2x MSAA sample pair.
	//
	// LIVE and history-resetting, because a sweep held inside one session is worth four builds,
	// and because the first frames after a change mix two conventions and would be judged as the
	// result. NVIDIA ship the same idea themselves (utils/DLSS_Debug_Jitter_Configs.txt, cycled
	// with CTRL+ALT+F9) but only in the development DLL, which is not what a player has.
	extern std::atomic<int> jitter_transform;
	constexpr int k_jitter_transform_count = 7;

	// WL-023 (ARCHITECTURE §10; the DXVK mod's WLD-008, its DECISIONS D18), both measured from the 12-09 input
	// captures, both default ON, both [Debug] ini keys and live controls in the overlay's LogLevel=2 section:
	//   jitter_scale_fix  `[Debug] JitterScaleFix`  NGX gets the jitter the game's PROJECTION applied: below 100%
	//                     it is +-0.25 DISPLAY px around a (1-r)/2 alignment offset, so at 50% the TAA cbuffer's
	//                     +-0.25 told DLSS twice the real spacing. At 100% the two agree.
	//   mover_mv_fix      `[Debug] MoverMotionFix`  mover motion vectors drop the current jitter the game's TAA
	//                     adds; the velocity buffer is already jitter-free, so movers swung +-0.25 px a frame.
	extern std::atomic<bool> jitter_scale_fix;
	extern std::atomic<bool> mover_mv_fix;

	// WL-024 (ARCHITECTURE §11): `[Debug] ExposureCap`, default 1 - the adaptive exposure may not lift the frame's brightest 2%
	// above 1.0 (daylight sky streaks with preset K otherwise). A LogLevel=2 overlay checkbox like the two above.
	extern std::atomic<bool> exposure_cap;
	const char *jitter_transform_label(int transform);

	// PHASE 4 RECON. Find the pass that stretches the game's reduced-resolution frame up to the
	// display, by looking for a draw or a dispatch whose target is strictly larger than what it
	// samples. 0 = off, which is what ships.
	//
	// Run 1 proved that our matched full-screen copy (0x4671BB12) is NOT that pass: at Resolution
	// Scale 0.5 it ran 360 times per interval, sampling 1720x720 and writing 1720x720, and the
	// `larger` counter - which is measured from the sampled texture's own size and does NOT depend
	// on the source being one of ours - stayed at 0 for the entire session. So the consumer Phase 4
	// has to take over is a shader this mod does not yet name.
	//
	// A D3D11 copy CANNOT resize, so the search space is closed: it is a draw or a dispatch, and
	// nothing else. This scans both.
	//
	// It costs nothing when there is nothing to find: the scan is gated on the TAA's render width
	// being SMALLER than the swapchain's, so at Resolution Scale 1.0 it never looks at a draw at
	// all. Recon plumbing, not a feature - it names a shader and changes no behaviour.
	bool scan_scaling();

	// Phase 3 wires DLSS's inputs one per test run, each behind its own ini key, so a suspect
	// input can be taken back out without a rebuild. 1 = compose the game's two motion sources
	// into a DLSS motion-vector texture; 0 = feed DLSS zeroes (stable but ghosty, which is the
	// correct-looking result for that stage rather than a bug).
	bool use_motion_vectors();

	// `[Debug] DlssResetOnCut`, default 1. Discards DLSS's history on the frame a scene change is
	// detected, by setting NGX's InReset - which nothing ever set before 2026-09-03 (dlss-modding
	// B34). ~ ON THIS GAME THE DETECTOR IS STILL INERT: the plumbing is complete but Wildlands'
	// per-scene cbuffer floats have not been identified yet, so no cut is ever reported. See
	// docs/ARCHITECTURE.md and detect_scene_cut in interception.cpp.
	bool dlss_reset_on_cut();

	// ---- lifecycle ---------------------------------------------------------------------------

	// Reads the ini. Call from a render-thread callback, never from DllMain. Missing file or
	// missing keys are not an error: the defaults apply and the log says so.
	void load();

	// Writes the live values back to the ini. Call ONLY on discrete user interaction (a control
	// released), never per frame.
	void save();

	// Writes every effective value to the log, so the log records what the build actually ran
	// with rather than what the ini on disk says today.
	void log_effective_values();
}
