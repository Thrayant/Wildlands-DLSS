#pragma once
// WL-020 (docs/ARCHITECTURE.md §6): Wildlands' vignette, moved out of DLSS's input.
//
// The same fault as AC Origins, found there by capture and settled by Thrayant's run on the DXVK build ("Smearing
// is completely gone now so it was the vignette effect"): the pass that writes the TAA input - here the tonemap
// 0x0B34EFD7 - darkens the scene toward the screen edges BEFORE its tone curve,
//     V = pow(max(1 - ((u - 0.5)^2 + min(v - 0.5, 0)^2), 0), cb5[1].x)
// That darkening is anchored to the screen, so while the camera turns every pixel changes brightness as it
// crosses the screen and no motion vector says so; DLSS's transformer presets trust their history and lag it.
//
// The fix: with DLSS running, that one draw is issued by us with a copy of cb5 whose [1].x is 0 (V = 1), and the
// same vignette is put back after DLSS, at display resolution, by inverting the game's own tone curve
// (shaders/vignette.hlsl). DLSS never sees the vignette; the picture keeps it.
//
// Only where verified: the pass must be the game's own (by hash) writing a UNORM target - RenoDX's replacement
// and any FP16 HDR chain are left exactly as shipped.

#include <cstddef>
#include <cstdint>

#include <d3d11.h>

namespace dlssdx11::vignette
{
	struct DrawArgs
	{
		bool     indexed        = false;
		uint32_t count          = 0;   // vertices, or indices when `indexed`
		uint32_t instances      = 0;
		uint32_t start          = 0;   // first vertex, or first index when `indexed`
		int32_t  base_vertex    = 0;   // indexed only
		uint32_t first_instance = 0;
	};

	// The tonemap draw (immediate context), before it is issued. Returns true when it issued the draw itself
	// (exponent zeroed for that one draw, binding restored) - the caller then skips the original.
	bool on_draw(ID3D11DeviceContext *ctx, const DrawArgs &args);

	// After DLSS, before RCAS, immediate context, display resolution. Returns the re-vignetted target and its
	// SRV, or null to leave `src` standing (the tonemap has not been patched lately, or a failure). Called after
	// every successful evaluate - which is also what lets on_draw know DLSS is really running.
	ID3D11Resource *apply(ID3D11Device *device, ID3D11DeviceContext *immediate, ID3D11Resource *like,
		ID3D11ShaderResourceView *src, ID3D11ShaderResourceView **out_srv);

	void release();   // device teardown
}
