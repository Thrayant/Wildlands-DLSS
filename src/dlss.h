#pragma once

#include <cstdint>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Resource;
struct ID3D11Texture2D;

// The NGX D3D11 layer: initialise, create the DLSS feature, evaluate, tear down.
//
// Everything here runs on the IMMEDIATE context. NGX's D3D11 evaluate synchronises internally and
// cannot be recorded into a deferred command list, which is the whole reason Phase 3 needs the
// snapshot ring and the pending queue (docs/ARCHITECTURE.md §10 rule 4).
//
// Failure is always silent and total: if anything here fails, `evaluate` returns false, the caller
// leaves the game's own TAA result in place, and the frame is vanilla. Nothing in this file may
// throw, and nothing may leave the device in a modified state.
namespace dlssdx11::dlss
{
	struct EvaluateParams
	{
		ID3D11Resource *color      = nullptr; // pre-TAA, jittered, this frame
		ID3D11Resource *depth      = nullptr;
		ID3D11Resource *motion     = nullptr; // R16G16_FLOAT UV-space; may be the zero texture
		ID3D11Resource *exposure   = nullptr; // 1x1 R32_FLOAT holding 1.0

		uint32_t render_width  = 0;
		uint32_t render_height = 0;

		float jitter_x = 0.0f;                // in PIXELS, as the game stores it
		float jitter_y = 0.0f;

		bool  reset = false;                  // history discard (resolution change, cut)
	};

	// True once NGX reports DLSS is available on this adapter.
	bool available();

	// One-shot per device. Safe to call repeatedly; only the first call on a real (swapchain-owning)
	// device does anything. Never call this for a probe device.
	bool initialise(ID3D11Device *device);
	void shutdown();

	// Creates or reuses the feature. Recreated only when the resolution, the preset or the delivery
	// format changes.
	//
	// `delivery_format` is the DXGI_FORMAT the caller is going to CopyResource the result INTO -
	// the game's own TAA render target, R10G10B10A2_UNORM on this game. It is a parameter rather
	// than a constant because CopyResource between mismatched formats is a silent no-op, so
	// guessing it wrong produces a mod that logs perfect success and shows nothing. 0 = unknown,
	// which falls back to RGBA8 / FP16.
	bool ensure_feature(ID3D11DeviceContext *immediate, uint32_t render_width, uint32_t render_height,
		uint32_t out_width, uint32_t out_height, bool hdr, uint32_t delivery_format);

	// The display-resolution result, for the upscale delivery copy. Null until a feature exists.
	ID3D11Resource *output_texture();
	uint32_t        output_width();
	uint32_t        output_height();

	// Runs DLSS. `out_color` receives the result; it is owned by this module and lives until the
	// feature is released. Returns false on any failure, having changed nothing observable.
	bool evaluate(ID3D11DeviceContext *immediate, const EvaluateParams &params, ID3D11Resource **out_color);

	// A short human-readable description of the current feature, for the overlay and the log.
	const char *status_text();

	// ---- evaluate timing ----------------------------------------------------------------------
	//
	// Wall-clock CPU time spent INSIDE NGX_D3D11_EVALUATE_DLSS_EXT, and nothing else. One QPC pair
	// per frame, so the instrument cannot meaningfully perturb what it measures.
	//
	// What it is for: NGX's D3D11 evaluate is documented to rendezvous with the GPU internally, and
	// the signature of that is a cost that SCALES WITH SCENE WEIGHT (light ~1 ms, heavy ~6 ms on the
	// reference project) rather than sitting flat like a fixed submission cost. A flat number here
	// would falsify that outright, which is why the worst is reported next to the mean - an average
	// alone cannot tell a steady cost from a spiky one.
	struct EvalTiming
	{
		uint32_t calls   = 0;
		double   mean_ms = 0.0;
		double   worst_ms = 0.0;
	};

	EvalTiming timing_snapshot_and_reset();
}
