#pragma once

#include <cstdint>

// Phase 1 + Phase 2's confirmation run. Identifies the TAA draw by shader hash, reports the
// pipeline facts we need before Phase 3 can be designed, and CHANGES NOTHING about the image.
//
// The handler shape is dictated by docs/ARCHITECTURE.md §10 rules 2 and 3, and it is the whole
// reason this project can afford per-draw events on a CPU-bound game:
//
//   - We do NOT subscribe to push_descriptors or bind_render_targets_and_depth_stencil. Those are
//     the two highest-frequency events ReShade emits. We pull the state we need with two COM
//     calls, on the ~1 draw per frame that matters.
//   - Identification is pipeline-HANDLE identity, not a per-draw hash-map lookup. `draw` opens
//     with a load and a compare against a tiny array, and returns.
//
// The question this build exists to answer is in `docs/ROADMAP.md` Phase 1: is the TAA draw
// recorded on the IMMEDIATE context or a DEFERRED one? It decides Phase 3's entire data flow.
namespace dlssdx11::interception
{
	void register_events();
	void unregister_events();

	// WL-023: the projection check's last line (measured jitter centre/amplitude vs the formula), for the
	// overlay's LogLevel=2 debug section.
	const char *projection_check_text();

	// Subscribes the events that only the Phase 4 recon needs, and only when `[Debug] ScanScaling`
	// asks for them. Separate from register_events() because that runs in DllMain, under the loader
	// lock, BEFORE the ini has been read - so the flag is not known yet and cannot be.
	//
	// Worth the extra entry point rather than subscribing unconditionally: subscribing to an event
	// is what makes ReShade intercept it for the whole process, so an always-on `dispatch` handler
	// would tax every compute shader in the game forever to serve a switch that ships off.
	void register_scan_events();

	// Subscribes `draw_indexed` and `draw_or_dispatch_indirect`, and ONLY when
	// `[Debug] SubscribeAllDrawRoutes` asks for them. Off by default from WL-007: three runs have
	// measured both matched passes arriving on the plain `draw` route and nothing on the other two,
	// and subscribing to an event is what makes ReShade intercept it for every draw in the process.
	//
	// Late, from the first init_device, for the same reason register_scan_events() is: the ini has
	// not been read when register_events() runs inside DllMain.
	void register_optional_draw_routes();

	// Emitted from `present` on the ini's slow cadence. Never called per draw.

	// Called from `present` every frame. Costs one relaxed increment once the opening
	// frame-topology trace has finished.
	void note_present();
}
