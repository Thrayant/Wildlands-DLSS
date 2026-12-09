#pragma once

#include <cstdint>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Resource;
struct ID3D11ShaderResourceView;

namespace reshade::api { struct command_list; }

// Phase 3: capture the TAA draw's inputs on the deferred context that records it, then run the NGX
// evaluate later on the immediate context, at the one moment where the TAA work has been submitted
// and the pass that consumes its output has not.
//
// The shape is forced by two measured facts (docs/ROADMAP.md "Current state"):
//   1. the TAA draw is RECORDED on a deferred context, and
//   2. its command list and the composite's are SEPARATE ExecuteCommandList calls, TAA first.
//
// NGX's D3D11 evaluate cannot be recorded into a deferred list, so the evaluate is displaced in
// time from the capture. That is precisely the case where §10 rule 4 requires private snapshots -
// the game reuses its render targets, and reading them live at evaluate time yields whatever the
// next frame happened to put there (B1/B19).
namespace dlssdx11::capture
{
	void on_init_device(ID3D11Device *device);
	void on_destroy_device();

	// Called from the TAA draw handler while recording on a deferred context. Records the input
	// copies onto that same context and queues a pending evaluate. Returns true if the capture
	// succeeded - the caller may then skip the game's own draw, though Phase 3 deliberately does
	// not (see capture.cpp).
	bool capture_taa_draw(reshade::api::command_list *cmd_list, ID3D11DeviceContext *deferred,
		float jitter_x, float jitter_y, bool jitter_valid, bool scene_cut);

	// Identity chain. `execute_secondary_command_list` fires after FinishCommandList (content moves
	// from the recording context into a new command list) and before ExecuteCommandList (that list
	// runs on the immediate context). Which one it is, is decided by whether the primary IS the
	// immediate context.
	void on_secondary_execute(reshade::api::command_list *primary, reshade::api::command_list *secondary);

	// Is this native handle the device's immediate context?
	//
	// A PLAIN POINTER COMPARE against the cached immediate context, and it must stay that way. The
	// obvious-looking alternative - reinterpret_cast the handle to ID3D11DeviceContext and ask
	// GetType() - crashed build P3-008 on its first frame. `execute_secondary_command_list` also
	// fires after FinishCommandList, where the primary is an ID3D11CommandList, whose vtable has 8
	// entries; ID3D11DeviceContext::GetType sits far past that, so the call jumped through whatever
	// followed the vtable in memory. Never cast a command_list handle to a context to find out what
	// it is - ask this instead.
	bool is_immediate_context(void *native);

	// Called at the execute that carries the composite pass, on the immediate context. Runs the
	// oldest ready evaluate and delivers its result into the game's TAA output texture.
	void flush_ready(ID3D11DeviceContext *immediate);

	// ---- Phase 4 recon: the upscale consumer -------------------------------------------------
	//
	// Called once per composite draw, while it records, with the scene texture it samples at t86 and
	// the dimensions of the target it draws into. Pure identification: it counts and logs, and
	// changes nothing.
	//
	// This exists before the redirect that will depend on it because the redirect's whole pairing
	// key is "the composite samples a TAA output we know". The reference implementation shipped that
	// key, then had to add a counter for the misses - the pending queue erases its entries, so a
	// composite recorded at the wrong moment relative to its frame's capture missed the match about
	// once a second in gameplay and constantly on loading screens, showing a raw low-res frame each
	// time. Proving the key resolves on THIS stack, at a known rate, is worth the run it costs.
	// Returns the SRV the composite draw should be rebound to at t86, or null to leave its own
	// binding alone. Non-null only in upscale mode, once the consumer is confirmed.
	ID3D11ShaderResourceView *note_composite_draw(ID3D11Resource *scene, uint32_t rt_width, uint32_t rt_height);

	// ---- Phase 4: the upscale blit (0xC07F32E0) ----------------------------------------------
	//
	// Called at the draw that stretches the frame, on the immediate context, immediately before it
	// records. This is the ONE site on this game where the finished low-res frame exists and the
	// pass that would blow it up has not yet run, so it is where the evaluate has to happen:
	//
	//   TAA draw        capture jitter/depth/motion, write our jittered colour into the TAA
	//                   targets, skip the game's resolve, and DO NOT evaluate - the game still has
	//                   its whole post chain to run at render resolution
	//   ... post chain ...
	//   THIS DRAW       snapshot what it was about to sample, evaluate render -> display, copy the
	//                   result into the delivery texture, and hand back its SRV so t0 is rebound
	//
	// `scene` is the resource bound at t0 and `rt_*` the target it draws into. Returns the SRV to
	// rebind t0 to, or null to leave the draw completely alone - which is every failure path, and
	// therefore also the fail-toward-vanilla path.
	//
	// Identification is SIX positive conditions, not one (see the implementation). The redirect on
	// this game cannot use the Assassin's Creed key - "the source is a texture we watched the TAA
	// write" - because run 3 measured `known=0`: the post chain runs in between and what this draw
	// samples is its output, not ours. The replacement is stronger rather than weaker.
	ID3D11ShaderResourceView *upscale_at_blit(ID3D11DeviceContext *immediate, ID3D11Resource *scene,
		uint32_t rt_width, uint32_t rt_height);

	// True once a display-res consumer of a low-res scene has actually been observed. Until then
	// captures stay in DLAA-at-render-res mode, so a wrong guess degrades to Phase 3's behaviour
	// instead of to a broken image.
	bool upscale_engaged();

	// Ages out entries that never became flushable, so a stall cannot leak them.
	void on_present();

	// Counters for the periodic log line.
	struct Stats
	{
		uint32_t captured;
		uint32_t evaluated;
		uint32_t delivered;
		uint32_t dropped_aged;
		uint32_t dropped_full;
		uint32_t jitter_fallback;
		uint32_t motion_dispatched; // decode dispatches RECORDED, at the TAA draw
		uint32_t motion_decoded;    // evaluates that got REAL motion; the rest fell back to zeroes
		uint32_t pending_now;

		// Phase 4 recon. `comp_scene_known` is the pairing key resolving; `comp_scene_unknown` is
		// the miss that would show a raw low-res frame once the redirect exists. `comp_rt_larger`
		// counts composites drawing into a target bigger than the scene they sample - the positive
		// identification of a display-res consumer of a low-res frame, i.e. upscaling is happening.
		uint32_t comp_scene_known;
		uint32_t comp_scene_unknown;
		uint32_t comp_rt_larger;
		uint32_t upscale_delivered;   // display-res results copied into the delivery texture

		// Phase 4 proper. `blit_seen` counts every 0xC07F32E0 draw that reached us; `blit_matched`
		// the ones that passed all six identification conditions; `blit_redirected` the ones whose
		// t0 was actually rebound. Three counters rather than one, because the three gaps between
		// them are three different failures: not reaching us at all (event route), reaching us and
		// being rejected (the key), and matching but having nothing to hand back (the evaluate).
		uint32_t blit_seen;
		uint32_t blit_matched;
		uint32_t blit_redirected;
		uint32_t upscale_eval_ok;
		uint32_t upscale_eval_failed;
		uint32_t upscale_no_entry;     // the blit arrived and no capture was waiting for it
	};
	Stats stats_snapshot_and_reset();
}
