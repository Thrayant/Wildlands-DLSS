// Ghost Recon Wildlands: build DLSS's motion vectors out of the game's two motion sources.
//
// ⚠ THE GAME'S VELOCITY BUFFER IS NOT A MOTION-VECTOR BUFFER. It carries DYNAMIC OBJECTS ONLY.
// Static geometry and the sky have no entry in it at all; the engine reprojects those from depth
// with a matrix, per pixel, inside the TAA resolve. Handing DLSS the raw R16G16_FLOAT texture
// would therefore give it ZERO motion everywhere the camera is the only thing moving - which is
// most of the screen, most of the time - and produce exactly the smearing bug catalogue entry B3
// describes, on the majority of the frame.
//
// This shader is a transcription of the branch the game's own TemporalAA pixel shader takes, in the
// order it takes it. Source: `recon/shader_B7909055.asm`, obtained by extracting the DXBC blob
// whose CRC-32 is 0xB7909055 out of `shadercontainer_engine_win64_f.dll` (tools/extract-shaders.py)
// and disassembling it with `fxc /dumpbin /Fc`. Nothing here was derived by experiment, and nothing
// was carried over from the Assassin's Creed siblings - their engine packs motion into RGBA8 and
// uses the OPPOSITE sign, so a carried-across constant would have been silently wrong.
//
// The game, verbatim:
//
//   mad  r0.yz, cb5[11].zzwz, v1.xxyx, -cb5[12].xxyx      // pixel  = uv * size - jitter
//   mul  r0.x,  r0.y, cb1[160].x                          // x scaled by the global U scale
//   mul  r1.xy, r0.xzxx, cb5[11].xyxx                     // uvJ    = pixel * invSize
//   sample r4.z, r1.xy, t2                                // depth at uvJ
//   lt   r0.y, r4.z, l(0.005)                             // reversed-Z: this is "far"
//   movc r0.y, r0.y, l(0), r3.w                           // far -> 0, else the colour's alpha
//   lt   r0.z, l(0), r0.y                                 // "has a velocity of its own"
//   if_nz r0.z
//     sample r1.zw, r1.xy, t5.zwxy                        // motion.xy
//     mul  r1.zw, r1.zzzw, l(_,_,0.5,0.5)                 // NDC delta -> UV delta
//     max  r0.w, |r1.w|, |r1.z|
//     lt   r0.w, l(0.05), r0.w
//     movc r1.zw, r0.wwww, l(0,0,0,0), r1.zzzw            // discard absurd velocities
//     add  r1.zw, r1.zzzw, v1.xxxy                        // prevUV = uv + mvUV
//     add  r2.zw, r1.zzzw, cb5[12].zzzw                   //        + a UV bias
//   else
//     mad  r4.xy, v1.xyxx, l(2,-2,_,_), l(-1,1,_,_)       // uv -> NDC
//     mov  r4.w, l(1.0)                                   // r4.z still holds the depth sample
//     dp4  r7.x, r4, cb5[13]
//     dp4  r7.y, r4, cb5[14]
//     dp4  r0.w, r4, cb5[16]
//     div  r4.xy, r7.xy, r0.w                             // perspective divide
//     mad  r2.zw, r4.xxxy, l(_,_,0.5,-0.5), l(_,_,0.5,0.5)// NDC -> UV
//   endif
//
// THE SIGN. `prevUV = uv + mv * 0.5` means the game's stored vector points from the CURRENT
// position to the PREVIOUS one, i.e. it is already (previous - current) - which is precisely the
// convention DLSS wants (Programming Guide §3.6: NGX adds the vector to the current position to
// reach the previous one). So this shader emits `prevUV - uv` and dlss.cpp scales it by
// +renderWidth / +renderHeight, WITHOUT the negation both Assassin's Creed mods need. Their TAA
// samples history at `uv - mv`; this one samples at `uv + mv`. Same engine family, opposite sign,
// and there is no symptom that distinguishes a sign error from a scale error at a glance - it just
// smears the wrong way.
//
// Output: R16G16_FLOAT, UV-space, (previous - current).

Texture2D<float4> g_colour : register(t0);   // the game's t0 - we want its ALPHA
Texture2D<float>  g_depth  : register(t1);   // the game's t2
Texture2D<float2> g_motion : register(t2);   // the game's t5

RWTexture2D<float2> g_out : register(u0);

// The depth DLSS is actually given, and the reason this pass is not optional.
//
// The game binds its real depth-STENCIL buffer at t2: resource format R32G8X24_TYPELESS
// (D32_FLOAT_S8X24_UINT), viewed as R32_FLOAT_X8X24_TYPELESS. A typeless resource has no format of
// its own, so nothing can create a shader-resource view of it with a null description - and
// creating views for the resources it is handed is exactly what NGX has to do. Rather than find out
// at runtime whether NGX's D3D11 layer maps this particular typeless family correctly, the pass
// writes a plain R32_FLOAT alongside the motion vectors.
//
// Loaded rather than sampled, and at the pixel's OWN coordinate rather than the un-jittered one:
// DLSS wants the depth belonging to the colour sample at this pixel, and the game rendered both
// through the same jittered projection. The un-jittered fetch above is for the motion maths, where
// it is what the game's own TAA does.
RWTexture2D<float> g_depth_out : register(u1);

SamplerState g_linear : register(s0);

// The game's b5 (CB5[19], 320 bytes bound). Indices are float4s, so cb5[11] is floats [44..47].
cbuffer TemporalAA_cbuffer : register(b0)
{
	float4 taa_consts[19];
};

// The game's b1 (CB1[161], 3008 bytes bound). One field is used: cb1[160].x, a horizontal UV scale
// the TAA applies to every sample it takes of the CURRENT frame's buffers. It is 1.0 in every
// capture taken so far; it is read rather than assumed because reading it costs one dot product and
// assuming it cost the Odyssey port its only real bug (docs/ARCHITECTURE.md §1 of that project).
cbuffer Global_cbuffer : register(b1)
{
	float4 global_consts[161];
};

// Our own parameters, so `[Debug] MotionClamp` can be answered without a rebuild.
//
// .x != 0 keeps the game's own guard, which discards any velocity longer than 5% of the screen in
// one frame. That is the verbatim transcription and the default. Kept switchable because the two
// behaviours differ only for objects crossing the screen very fast, and a ZERO motion vector is not
// a neutral value - it asserts "the history for this pixel is directly underneath me", which is the
// one thing it certainly is not (dlss-modding methodology §16). Which of the two DLSS prefers is an
// empirical question no run has answered yet, and a live control is how it gets answered in one.
cbuffer Compose_params : register(b2)
{
	float4 g_params;    // .x = clamp like the game; .y = add the TAA's current-jitter bias to mover vectors (pre-WL-023)
};

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	const float2 inv_size = taa_consts[11].xy;
	const float2 size     = taa_consts[11].zw;
	const float2 jitter   = taa_consts[12].xy;
	const float2 prev_bias = taa_consts[12].zw;
	const float  u_scale  = global_consts[160].x;

	uint width, height;
	g_out.GetDimensions(width, height);
	if (id.x >= width || id.y >= height)
		return;

	// The depth NGX gets. Written before any early-out below, so every pixel has one.
	g_depth_out[id.xy] = g_depth.Load(int3(id.xy, 0));

	// v1.xy in the game: the pixel centre's UV in the CURRENT frame's buffer.
	const float2 uv = (float2(id.xy) + 0.5) * inv_size;

	// r1.xy: the same point with the jitter taken back out, which is where the pass samples every
	// current-frame texture. Note the U scale applies AFTER the jitter subtraction and only to X -
	// that asymmetry is the game's, not a transcription slip.
	const float2 uv_unjittered = float2((uv.x * size.x - jitter.x) * u_scale * inv_size.x,
	                                    (uv.y * size.y - jitter.y) * inv_size.y);

	const float depth = g_depth.SampleLevel(g_linear, uv_unjittered, 0.0);
	const float alpha = g_colour.SampleLevel(g_linear, uv_unjittered, 0.0).w;

	// Reversed-Z: small is far. Far pixels never have a velocity of their own.
	const float flag = (depth < 0.005) ? 0.0 : alpha;

	float2 prev_uv;
	if (flag > 0.0)
	{
		float2 mv = g_motion.SampleLevel(g_linear, uv_unjittered, 0.0) * 0.5;
		if (g_params.x != 0.0 && max(abs(mv.x), abs(mv.y)) > 0.05)
			mv = float2(0.0, 0.0);
		// WL-023 (ARCHITECTURE §10): the game adds its CURRENT jitter here (`add r2.zw, r1.zzzw, cb5[12].zzzw`),
		// but its velocity buffer is already jitter-free - the 12-09 captures show idle movers swinging
		// +-0.25 px with the jitter's sign and steady once it is taken out. DLSS wants jitter-free vectors
		// (the static branch below already is), so the bias is dropped unless .y asks for the old behaviour.
		prev_uv = uv + mv + (g_params.y != 0.0 ? prev_bias : float2(0.0, 0.0));
	}
	else
	{
		// Camera-only reprojection. The matrix consumes DEVICE depth directly - which is what makes
		// it a clip-to-clip reprojection and is the second independent reason this buffer is
		// reversed-Z device depth rather than the linear view-space depth the Assassin's Creed
		// titles feed their TAA.
		const float4 ndc = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), depth, 1.0);

		const float px = dot(ndc, taa_consts[13]);
		const float py = dot(ndc, taa_consts[14]);
		const float pw = dot(ndc, taa_consts[16]);

		// CORRECTED 2026-09-03. This test used to read `abs(pw) < 1e-8`, which did NOT do what the
		// comment beneath it claimed: abs() lets every NEGATIVE pw straight through, so a point
		// genuinely behind the previous camera was reprojected rather than rejected.
		//
		// The absolute epsilon was wrong on its own terms as well. pw carries world units, and on
		// the sibling Assassin's Creed project the same shape of guard - abs(prev_w) < 1e-5 -
		// rejected EXACTLY 0.0000% of every window across three sessions while the defect it was
		// written for was producing motion vectors of 122,139,932 px. A scale-free constant cannot
		// bound a quantity that has a scale. (dlss-modding methodology §25.1, bug-catalog B34.)
		//
		// `pw <= 0` is the predicate the original comment describes, it is exact, and it needs no
		// constant at all.
		if (pw <= 0.0)
		{
			g_out[id.xy] = float2(0.0, 0.0);
			return;   // the depth output above is already written
		}

		const float2 p = float2(px, py) / pw;
		prev_uv = p * float2(0.5, -0.5) + float2(0.5, 0.5);
	}

	// BACKSTOP, added 2026-09-03, and deliberately on BOTH paths rather than only the reprojection.
	// One full screen of motion in a frame is 1.0 UV; past that it is not a motion vector whatever
	// produced it, and a history sample a screen away is unusable to DLSS regardless. On the sibling
	// project this is the guard that actually fires, and it fires exactly at SCENE CUTS - where the
	// previous camera has no relationship to this one and no per-pixel test can know that.
	float2 mv_out = prev_uv - uv;
	if (any(abs(mv_out) > 1.0))
		mv_out = float2(0.0, 0.0);

	g_out[id.xy] = mv_out;
}
