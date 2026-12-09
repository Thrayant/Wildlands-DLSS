#include "capture.h"

#include "config.h"
#include "crashguard.h"
#include "dlss.h"
#include "log.h"
#include "shaders.h"
#include "status.h"
#include "samplers.h"

#include <reshade.hpp>

#include <atomic>
#include <cstdio>
#include <deque>
#include <mutex>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

#include "shaders/mv_compose_cs.h"

namespace dlssdx11::capture
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		// Depth 3 for both, adopted rather than re-derived (docs/ARCHITECTURE.md §9b): the engine
		// records the NEXT frame's lists while the current frame is still in flight, so up to three
		// captures are alive at once. A single slot gets clobbered by the following frame's capture
		// before it flushes, and that presents as image and HUD flicker rather than as an obvious
		// fault - which is what makes it expensive to diagnose.
		constexpr size_t k_ring_depth   = 3;
		constexpr size_t k_max_pending  = 3;
		constexpr int    k_max_presents = 2; // entries that never became flushable are dropped

		// One frame's private copies. Each pending entry needs its own set, because the next frame's
		// TAA list is proven to execute before the current frame's evaluate runs.
		struct SnapshotSet
		{
			ComPtr<ID3D11Texture2D> color;

			// R32_FLOAT, and WRITTEN BY THE COMPOSE DISPATCH, not copied. The game's depth buffer is
			// typeless (R32G8X24_TYPELESS) and NGX has to create a view of whatever we hand it; a
			// typeless resource cannot have one made with a null desc. See ensure_slot.
			ComPtr<ID3D11Texture2D>           depth;
			ComPtr<ID3D11UnorderedAccessView> depth_uav;

			// The decoded R16G16_FLOAT motion we hand NGX. The decode DISPATCH is recorded at the
			// TAA draw's own position in the deferred list, so this texture is the snapshot - there
			// is no separate copy of the packed source. Per ring slot because the next frame's list
			// executes before this frame's evaluate runs (B6/B19).
			ComPtr<ID3D11Texture2D>           motion_decoded;
			ComPtr<ID3D11UnorderedAccessView> motion_decoded_uav;

			uint32_t width  = 0;
			uint32_t height = 0;
			DXGI_FORMAT color_format  = DXGI_FORMAT_UNKNOWN;
			DXGI_FORMAT depth_format  = DXGI_FORMAT_UNKNOWN;
			DXGI_FORMAT motion_format = DXGI_FORMAT_UNKNOWN;
		};

		struct Pending
		{
			ComPtr<ID3D11Resource>  color;   // our snapshot, never the game's live texture
			ComPtr<ID3D11Resource>  depth;
			ComPtr<ID3D11Texture2D> output;  // the game's TAA render target - the delivery target

			// RTV1. The game's TAA writes both its targets with the same value (`mov o0, r1` /
			// `mov o1, r1`), RTV0 feeding the history copy and RTV1 feeding the post chain and the
			// screen, so replacing that draw means writing both. Null if the game ever binds only
			// one, which it does not today.
			ComPtr<ID3D11Texture2D> output2;

			// Already decoded, at the draw. Null when motion vectors are off, or when the dispatch
			// could not be recorded - in which case the evaluate uses the zero-motion texture.
			ComPtr<ID3D11Texture2D> motion_decoded;

			float    jitter_x = 0.0f;
			float    jitter_y = 0.0f;
			uint32_t width    = 0;
			uint32_t height   = 0;
			bool     hdr      = false;
			bool     ready    = false;

			// Upscale mode. `color` is left null in this mode: the evaluate's colour is the finished
			// low-res frame, which does not exist yet at capture time - the game still has post-TAA
			// work to draw into `output`. It is snapshotted at evaluate time instead.
			bool     upscale  = false;

			// Set when this draw's TAA constants show a scene change. Rides the ENTRY rather than a
			// global because the evaluate runs frames after the capture. INERT on this game until
			// the churn profile names its per-scene floats - see detect_scene_cut, interception.cpp.
			bool     scene_cut = false;

			// WHERE that snapshot comes from, and on this game it is NOT `output`.
			//
			// The Assassin's Creed shape reads the finished frame back out of the TAA target,
			// because on those engines the post chain writes into the same texture the composite
			// then samples. The Wildlands trace says otherwise: the TAA's RTV1 is consumed by a
			// compute post pass that writes somewhere else entirely, a half-resolution chain runs,
			// and the result is composited into a third texture. Run 3 measured the consequence -
			// `known=0`, the scaling draw samples none of our TAA outputs.
			//
			// So the colour source is whatever that draw was ABOUT TO SAMPLE, handed in by
			// upscale_at_blit. Null until then, and an entry that reaches the evaluate without one
			// fails rather than guessing.
			ComPtr<ID3D11Resource> upscale_src;

			// Identity only, never dereferenced. Starts as the recording deferred context, becomes
			// the finished ID3D11CommandList at FinishCommandList, and marks ready when that list
			// is executed on the immediate context.
			void *identity = nullptr;
			int   presents_survived = 0;

			// Which frame this capture belongs to, as `status::frames + 1` - the same stamp the
			// draw handlers use. The Phase 4 blit requires an entry from ITS OWN frame and drops
			// anything else, which is what makes "the capture and the blit are the same frame" a
			// checked fact rather than an assumption about queue order.
			uint32_t frame_stamp = 0;
		};

		std::mutex          s_mutex;
		std::deque<Pending> s_pending;
		SnapshotSet         s_ring[k_ring_depth];
		size_t              s_ring_next = 0;

		ComPtr<ID3D11Device>        s_device;
		ComPtr<ID3D11DeviceContext> s_immediate;
		ComPtr<ID3D11Texture2D>     s_motion_zero;   // R16G16_FLOAT of zeroes - the fallback
		ComPtr<ID3D11Texture2D>     s_exposure_one;  // 1x1 R32_FLOAT holding exactly 1.0
		ComPtr<ID3D11ComputeShader> s_mv_compose;    // src/shaders/mv_compose.hlsl
		ComPtr<ID3D11SamplerState>  s_clamp_sampler; // linear clamp, for the compose pass
		ComPtr<ID3D11Buffer>        s_mv_params;     // the compose pass's own 16-byte cbuffer (WL-023: mover fix ON)
		ComPtr<ID3D11Buffer>        s_mv_params_old; // the same with the game's mover jitter bias (MoverMotionFix=0)

		std::atomic<uint32_t> s_captured        { 0 };
		std::atomic<uint32_t> s_evaluated       { 0 };
		std::atomic<uint32_t> s_delivered       { 0 };
		std::atomic<uint32_t> s_dropped_aged    { 0 };
		std::atomic<uint32_t> s_dropped_full    { 0 };
		std::atomic<uint32_t> s_jitter_fallback { 0 };

		// ---- Phase 4 recon: the stable TAA-output set ----------------------------------------
		//
		// The game rotates its TAA render target through a small number of textures. This ring holds
		// the DISTINCT ones, and it is what a composite draw's t86 gets matched against.
		//
		// It must be separate from the pending queue, which is the mistake the reference had to
		// correct: queue entries are erased when they flush or age out, so a composite recorded at
		// an unlucky moment relative to its frame's capture found nothing to match and fell back to
		// showing a raw low-res frame - about once a second in gameplay. A texture the game has ever
		// used as a TAA target stays a TAA target; that is the durable fact, so that is what is
		// stored.
		//
		// Cleared on a render-resolution change: those are fresh allocations, and a stale pointer
		// could otherwise false-positive against a recycled address at the new size.
		constexpr size_t k_taa_history = 4;
		ComPtr<ID3D11Texture2D> s_taa_history[k_taa_history];
		size_t                  s_taa_history_next = 0;
		uint32_t                s_taa_history_w = 0, s_taa_history_h = 0;

		// The format the TAA resolves into (R10G10B10A2_UNORM on this game). Recorded rather than
		// assumed, because it is one of the six things the upscale blit has to match and a
		// hard-coded constant is exactly what the port got wrong about the delivery format once
		// already. UNKNOWN until a TAA draw has been seen, which makes the condition unsatisfiable
		// rather than accidentally true.
		DXGI_FORMAT             s_taa_output_format = DXGI_FORMAT_UNKNOWN;

		// 🔴 WL-015: THE CHAIN CAN CARRY MORE THAN ONE COLOUR FORMAT AT ONCE, AND A SINGLE
		// REMEMBERED FORMAT CANNOT EXPRESS THAT.
		//
		// `s_taa_output_format` above holds the LAST TAA output's format, and the upscale-blit key
		// compared the blit's source against it for exact equality. That was right for every
		// configuration the recon ever saw, because the game resolves TAA into R10G10B10A2_UNORM
		// and its post chain carries the same format, so "equal to the TAA's" and "is a colour
		// texture" were the same test.
		//
		// RenoDX breaks that identity WITHOUT breaking either half's intent. It upgrades resources
		// as they are CREATED, and this game creates TAA targets at different moments, so run 4
		// measured two live targets - one R10G10B10A2 and one FP16 - and a post chain in FP16.
		// The key then compared FP16 against whichever target we had recorded last and refused
		// the pass whenever that was the R10G10B10A2 one:
		//
		//     upscale blit: t0 1720x720 fmt=24 -> 3440x1440 | MATCHED - taking this pass over
		//     upscale blit: t0 1720x720 fmt=10 -> 3440x1440 | not matched: [source format is not the TAA's]
		//
		// The user's report is the same sentence from the other side: at 100% everything works, at
		// 50% "DLSS upscaling doesn't work, it's rendering as DLAA". 100% never needs this pass.
		//
		// So the term becomes SET MEMBERSHIP over the formats the game's own TAA has actually
		// resolved into. That is still a positive identification and still fails toward vanilla:
		// the set is empty until a TAA draw has been seen, so the condition is unsatisfiable rather
		// than accidentally true, exactly as UNKNOWN was. It is not a relaxation of the key
		// (ARCHITECTURE §2f) - it is the same question asked of a chain that has two answers.
		//
		// Four is generous: two formats is what a mixed chain produces and the third and fourth
		// slots exist so that a chain doing something stranger is VISIBLE rather than silently
		// truncated - `s_taa_formats_dropped` counts what did not fit.
		DXGI_FORMAT             s_taa_formats[4]    = { DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN,
		                                                DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN };
		uint32_t                s_taa_format_count  = 0;
		std::atomic<uint32_t>   s_taa_formats_dropped { 0 };

		// Caller holds s_mutex.
		void note_taa_format(DXGI_FORMAT fmt)
		{
			if (fmt == DXGI_FORMAT_UNKNOWN)
				return;
			for (uint32_t i = 0; i < s_taa_format_count; ++i)
				if (s_taa_formats[i] == fmt)
					return;
			if (s_taa_format_count >= 4)
			{
				s_taa_formats_dropped.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			s_taa_formats[s_taa_format_count++] = fmt;
			log::write("capture: the TAA has now resolved into %u distinct colour format(s); "
			           "newest is %u. The upscale-blit key accepts any of them.",
				s_taa_format_count, static_cast<uint32_t>(fmt));
		}

		// Caller holds s_mutex.
		bool is_taa_colour_format(DXGI_FORMAT fmt)
		{
			for (uint32_t i = 0; i < s_taa_format_count; ++i)
				if (s_taa_formats[i] == fmt)
					return true;
			return false;
		}

		std::atomic<uint32_t> s_comp_scene_known   { 0 };
		std::atomic<uint32_t> s_comp_scene_unknown { 0 };
		std::atomic<uint32_t> s_comp_rt_larger     { 0 };
		std::atomic<uint32_t> s_upscale_delivered  { 0 };

		// ---- Phase 4 proper --------------------------------------------------------------------
		//
		// Four counters and not one, because the gaps between them are four different failures:
		// the draw never reaching us (event route), reaching us and being rejected (the seven-part
		// key), matching with no capture waiting (the TAA draw did not run or did not capture),
		// and matching with a capture that would not evaluate (NGX).
		std::atomic<uint32_t> s_blit_seen           { 0 };
		std::atomic<uint32_t> s_blit_matched        { 0 };
		std::atomic<uint32_t> s_blit_redirected     { 0 };
		std::atomic<uint32_t> s_upscale_eval_ok     { 0 };
		std::atomic<uint32_t> s_upscale_eval_failed { 0 };
		std::atomic<uint32_t> s_upscale_no_entry    { 0 };

		// The give-up counter, and it is the whole reason upscale mode is safe to ship.
		//
		// In upscale mode the TAA draw is SKIPPED and its target holds our raw jittered colour, so
		// a frame whose evaluate fails is not a vanilla frame - it is an unresolved one. That is
		// "fail toward broken", which this project does not do. So a run of consecutive failures
		// drops the latch: captures go back to DLAA at render resolution, the game's own stretch
		// comes back, and the picture is soft but correct. It is logged loudly, once.
		constexpr uint32_t    k_upscale_fail_limit = 10;
		std::atomic<uint32_t> s_upscale_fail_streak { 0 };

		// One redirect per frame. Run 3 measured this draw at exactly 1.00/frame, but "measured
		// once" is not "obligated", and a second scaling draw in the same frame would be handed a
		// delivery texture holding a result that had already been consumed. The stamp makes the
		// first one win and the rest fall through untouched.
		std::atomic<uint32_t> s_blit_redirect_frame { 0 };

		// ---- Phase 4: upscaling ---------------------------------------------------------------
		//
		// The latch. Captures switch to upscale mode ONLY after a display-res consumer of a low-res
		// scene has actually been observed recording. Until then a reduced-resolution frame gets
		// Phase 3's behaviour - DLAA at render resolution, which the game then stretches. That is
		// bug B8 and it looks soft, but it is a picture; the alternative if we guessed wrong is the
		// raw un-resolved low-res frame on screen. Fail toward the worse-looking correct thing.
		std::atomic<bool> s_upscale_consumers_seen { false };

		// The display-resolution result the composite samples, and its SRV.
		//
		// Deliberately NOT NGX's own output texture, which is what the composite would otherwise be
		// rebound to. Two reasons, both load-bearing:
		//   1. the rebind is recorded into the composite's command list frames before it executes,
		//      so the SRV must stay valid across NGX feature recreations (resolution, preset, HDR);
		//   2. binding NGX's output directly flickered on the reference implementation.
		// This texture is recreated only when the display size or format changes.
		ComPtr<ID3D11Texture2D>          s_delivery;
		ComPtr<ID3D11ShaderResourceView> s_delivery_srv;
		uint32_t                         s_delivery_w = 0, s_delivery_h = 0;
		DXGI_FORMAT                      s_delivery_format = DXGI_FORMAT_UNKNOWN;

		// The upscale colour snapshot ring. THIS IS THE B19 FIX AND IT IS NOT OPTIONAL.
		//
		// In upscale mode the evaluate's colour input is the game's own TAA output - a texture the
		// engine rotates through three objects and rewrites every frame. Handing that to NGX live is
		// provably safe for any in-queue reader, which is exactly why it passed review on the
		// reference implementation and then cost seven rounds of a flicker hunt: NGX D3D11's network
		// reads its inputs OUT OF BAND, whenever the network actually runs, not where the evaluate
		// sits in the command stream. A mistimed read of a live recycled texture bakes another
		// frame's content into the result.
		//
		// So: copy the completed low-res frame into a private texture on the immediate context
		// immediately before the evaluate, and hand NGX the copy.
		ComPtr<ID3D11Texture2D> s_upscale_snap[k_ring_depth];
		size_t                  s_upscale_snap_next = 0;

		// The bias/reactive mask (`pInBiasCurrentColorMask`) is deliberately not wired up. Origins
		// built it, measured it, and took it out: the input ARRIVED and preset K ignored it, with
		// the resolve logged by name so "ignored" could be told from "never arrived". The mask is a
		// CNN-era input that the transformer presets do not consume at all.
		//
		// If it is ever wanted again (a preset that consumes it, or B10's particle ghosting), the
		// shape to rebuild is: snapshot t88 at the draw into the ring slot, pass it as
		// `pInBiasCurrentColorMask`, and log the resolve fate by name - never silently pass NULL.

		// Two counters, deliberately not one. `dispatched` is incremented where the decode is
		// RECORDED (at the draw); `decoded` where the decoded texture is actually HANDED to NGX.
		// A single counter at either site would report a value it never measured. They should track
		// each other exactly; a divergence means entries are being dropped between the two.
		std::atomic<uint32_t> s_motion_dispatched    { 0 };
		std::atomic<uint32_t> s_motion_decoded_count { 0 };

		bool create_shared_resources(ID3D11DeviceContext *deferred, uint32_t width, uint32_t height)
		{
			if (!s_device || deferred == nullptr)
				return false;

			// Exposure: a 1x1 texture holding 1.0. The TAA pass runs AFTER this game's own
			// tonemapping and exposure, so there is nothing left for DLSS to measure - a constant
			// is not a simplification, it is the correct value. NGX auto-exposure would add a pass
			// to estimate something we already know.
			if (!s_exposure_one)
			{
				const float one = 1.0f;
				D3D11_TEXTURE2D_DESC desc = {};
				desc.Width = desc.Height = 1;
				desc.MipLevels = desc.ArraySize = 1;
				desc.Format = DXGI_FORMAT_R32_FLOAT;
				desc.SampleDesc.Count = 1;
				desc.Usage = D3D11_USAGE_IMMUTABLE;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

				D3D11_SUBRESOURCE_DATA init = {};
				init.pSysMem     = &one;
				init.SysMemPitch = sizeof(float);

				if (FAILED(s_device->CreateTexture2D(&desc, &init, s_exposure_one.ReleaseAndGetAddressOf())))
				{
					log::warn("capture: exposure texture creation failed");
					return false;
				}
			}

			// The compose pass and the three objects it needs.
			//
			// ⚠ NOT gated on `config::use_motion_vectors()`. This pass produces the depth NGX is
			// given as well as the motion vectors (ensure_slot), so it is load-bearing whichever
			// way that key is set. Gating creation on it - which this code did until the review
			// that caught it - meant `UseMotionVectors=0` left the shader null forever, so no
			// depth was ever produced, so every capture failed and the mod silently did NOTHING
			// instead of the "DLSS with zero motion, stable but ghosty" the ini promises. The key
			// gates one thing only: whether the MOTION half of the result is handed to NGX.
			if (!s_mv_compose)
			{
				// The FALLBACK sampler, used only if the game has none bound at the slot its own
				// TAA samples with. Linear + CLAMP: clamp rather than wrap because every tap is at
				// a jitter-corrected UV that can land a fraction of a texel outside [0,1] at the
				// frame border, and wrapping there would read the opposite edge and put a stripe of
				// impossible motion around the picture.
				//
				// ComparisonFunc is set EXPLICITLY. A zeroed D3D11_SAMPLER_DESC leaves it at 0,
				// which is not a member of D3D11_COMPARISON_FUNC (the enum starts at 1), and
				// CreateSamplerState validates it whatever the filter is. Getting that wrong would
				// fail creation, which after the gate above means the mod does nothing at all for
				// the whole session - a total failure from one unset field.
				D3D11_SAMPLER_DESC sd = {};
				sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
				sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
				sd.MaxAnisotropy  = 1;
				sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
				sd.MinLOD         = 0.0f;
				sd.MaxLOD         = D3D11_FLOAT32_MAX;

				// 16 bytes, immutable, holding the MotionClamp choice. Immutable because the key is
				// ini-only and read once at load, and because an immutable buffer cannot be caught
				// mid-update by a worker thread recording a dispatch.
				const float params[4]     = { config::motion_clamp() ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f };
				const float params_old[4] = { params[0], 1.0f, 0.0f, 0.0f };   // WL-023: MoverMotionFix=0
				D3D11_SUBRESOURCE_DATA bi_old = {};
				bi_old.pSysMem = params_old;
				D3D11_BUFFER_DESC bd = {};
				bd.ByteWidth      = sizeof(params);
				bd.Usage          = D3D11_USAGE_IMMUTABLE;
				bd.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
				D3D11_SUBRESOURCE_DATA bi = {};
				bi.pSysMem = params;

				if (FAILED(s_device->CreateComputeShader(g_mv_compose_cs, sizeof(g_mv_compose_cs), nullptr,
						s_mv_compose.ReleaseAndGetAddressOf())) ||
					FAILED(s_device->CreateSamplerState(&sd, s_clamp_sampler.ReleaseAndGetAddressOf())) ||
					FAILED(s_device->CreateBuffer(&bd, &bi, s_mv_params.ReleaseAndGetAddressOf())) ||
					FAILED(s_device->CreateBuffer(&bd, &bi_old, s_mv_params_old.ReleaseAndGetAddressOf())))
				{
					// `once`, not `warn`: this is retried on every TAA draw, so a device that keeps
					// refusing would otherwise write one line per frame forever. And it says what
					// actually happens now, which is not "zero motion" - without this pass there is
					// no depth either, so DLSS does not run at all.
					log::once("compose-setup-fail",
						"capture: compose pass setup FAILED - DLSS cannot run without it "
						"(it produces the depth as well as the motion). The game renders its own frames.");
					s_mv_compose.Reset();
					s_clamp_sampler.Reset();
					s_mv_params.Reset();
					s_mv_params_old.Reset();
				}
				else
				{
					log::write("capture: motion-vector compose shader ready (MotionClamp=%d)",
						config::motion_clamp() ? 1 : 0);
				}
			}

			// Zero motion vectors. This is the fallback whenever the decode is off or unavailable:
			// correct result is a STABLE but GHOSTY image. Ghosting here is the expected outcome,
			// not a bug - it is what proves colour, depth and jitter are right before motion is
			// added as the next single variable.
			D3D11_TEXTURE2D_DESC existing = {};
			if (s_motion_zero)
				s_motion_zero->GetDesc(&existing);

			if (!s_motion_zero || existing.Width != width || existing.Height != height)
			{
				D3D11_TEXTURE2D_DESC desc = {};
				desc.Width  = width;
				desc.Height = height;
				desc.MipLevels = desc.ArraySize = 1;
				desc.Format = DXGI_FORMAT_R16G16_FLOAT;
				desc.SampleDesc.Count = 1;
				desc.Usage = D3D11_USAGE_DEFAULT;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

				if (FAILED(s_device->CreateTexture2D(&desc, nullptr, s_motion_zero.ReleaseAndGetAddressOf())))
				{
					log::warn("capture: zero motion texture creation failed at %ux%u", width, height);
					return false;
				}

				// D3D11_USAGE_DEFAULT textures start UNDEFINED, not zeroed - feeding DLSS
				// uninitialised memory as motion would look like violent random smearing, not like
				// the "no motion" this step intends. Cleared through a UAV; a one-off per
				// resolution change.
				//
				// Recorded on the DEFERRED context, not the immediate one. We are on an engine worker
				// thread here, and ID3D11DeviceContext is not thread-safe: touching the immediate
				// context from this thread races the render thread that owns it. Recording the clear
				// alongside the snapshot copies also puts it at the right point in the command
				// stream, so it is guaranteed submitted before the evaluate that reads it - the
				// entry only becomes ready once this very list has executed.
				ComPtr<ID3D11UnorderedAccessView> uav;
				if (SUCCEEDED(s_device->CreateUnorderedAccessView(s_motion_zero.Get(), nullptr, &uav)))
				{
					const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
					deferred->ClearUnorderedAccessViewFloat(uav.Get(), zero);
				}
				else
				{
					log::warn("capture: could not clear the zero motion texture - refusing to use it");
					s_motion_zero.Reset();
					return false;
				}

				log::write("capture: zero motion texture ready %ux%u (Phase 3 step 1: no motion vectors)",
					width, height);
			}

			return true;
		}

		// The colour snapshot inherits its format from the source description. That is the rule that
		// makes a colour-mode change nearly free: nothing here needs to know whether the game is in
		// HDR, it simply copies whatever format the TAA pass is already using.
		//
		// 🔴 THE DEPTH SNAPSHOT DOES NOT, AND THAT IS THE POINT OF THIS FUNCTION.
		//
		// Both Assassin's Creed titles feed their TAA a linearised `R32_FLOAT` - a fully typed
		// format, so copying it and handing NGX the copy is trivially correct. Wildlands feeds the
		// actual depth-stencil buffer, whose RESOURCE format is `R32G8X24_TYPELESS`
		// (`D32_FLOAT_S8X24_UINT`), viewed by the game as `R32_FLOAT_X8X24_TYPELESS`.
		//
		// A typeless resource has no format of its own, so `CreateShaderResourceView` with a null
		// desc on one fails outright - and creating views for the resources you hand it is exactly
		// what NGX has to do. Whether NGX's D3D11 layer maps this particular typeless family to the
		// right float view is not something this project knows, and the failure would be either a
		// feature that refuses to create or depth that is silently garbage.
		//
		// So the depth we give NGX is a plain `R32_FLOAT`, written by the motion-compose dispatch
		// as its second output. That removes the question, removes a 20 MB/frame CopyResource, and
		// guarantees the depth NGX sees is the same depth the motion vectors were computed from.
		bool ensure_slot(SnapshotSet &slot, const D3D11_TEXTURE2D_DESC &color_desc)
		{
			if (slot.color && slot.depth &&
				slot.width == color_desc.Width && slot.height == color_desc.Height &&
				slot.color_format == color_desc.Format)
				return true;

			D3D11_TEXTURE2D_DESC colour = {};
			colour.Width      = color_desc.Width;
			colour.Height     = color_desc.Height;
			colour.MipLevels  = 1;
			colour.ArraySize  = 1;
			colour.Format     = color_desc.Format;
			colour.SampleDesc = color_desc.SampleDesc;
			colour.Usage      = D3D11_USAGE_DEFAULT;
			colour.BindFlags  = D3D11_BIND_SHADER_RESOURCE;

			D3D11_TEXTURE2D_DESC depth = colour;
			depth.Format     = DXGI_FORMAT_R32_FLOAT;
			depth.SampleDesc.Count   = 1;
			depth.SampleDesc.Quality = 0;
			depth.BindFlags  = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

			slot.color.Reset();
			slot.depth.Reset();
			slot.depth_uav.Reset();
			if (FAILED(s_device->CreateTexture2D(&colour, nullptr, slot.color.ReleaseAndGetAddressOf())) ||
				FAILED(s_device->CreateTexture2D(&depth, nullptr, slot.depth.ReleaseAndGetAddressOf())) ||
				FAILED(s_device->CreateUnorderedAccessView(slot.depth.Get(), nullptr,
					slot.depth_uav.ReleaseAndGetAddressOf())))
			{
				log::warn("capture: snapshot slot creation failed at %ux%u", color_desc.Width, color_desc.Height);
				slot.color.Reset();
				slot.depth.Reset();
				slot.depth_uav.Reset();
				return false;
			}

			slot.width        = color_desc.Width;
			slot.height       = color_desc.Height;
			slot.color_format = color_desc.Format;
			slot.depth_format = DXGI_FORMAT_R32_FLOAT;
			slot.motion_decoded.Reset();
			slot.motion_decoded_uav.Reset();
			slot.motion_format = DXGI_FORMAT_UNKNOWN;
			log::write("capture: snapshot slot ready %ux%u colour=%u depth=R32_FLOAT (written by the compose pass)",
				slot.width, slot.height, static_cast<uint32_t>(slot.color_format));
			return true;
		}

		// The decoded-motion destination, created lazily per ring slot.
		//
		// There is no packed-source copy any more: the decode DISPATCH is recorded at the TAA draw
		// on the game's own deferred context, so it reads t86 and t87 live, at the exact position
		// the draw would have occupied. The dispatch is the snapshot. That is what makes the
		// far-depth branch possible at all - b2/b4/b6 are bound on the pixel stage right there,
		// and gone by the time the evaluate runs on the immediate context.
		bool ensure_motion(SnapshotSet &slot, const D3D11_TEXTURE2D_DESC &packed_desc)
		{
			if (slot.motion_decoded && slot.motion_format == packed_desc.Format &&
				slot.width == packed_desc.Width && slot.height == packed_desc.Height)
				return true;

			slot.motion_decoded.Reset();
			slot.motion_decoded_uav.Reset();
			slot.motion_format = DXGI_FORMAT_UNKNOWN;

			D3D11_TEXTURE2D_DESC decoded = {};
			decoded.Width      = packed_desc.Width;
			decoded.Height     = packed_desc.Height;
			decoded.MipLevels  = decoded.ArraySize = 1;
			decoded.Format     = DXGI_FORMAT_R16G16_FLOAT;
			decoded.SampleDesc.Count = 1;
			decoded.Usage      = D3D11_USAGE_DEFAULT;
			decoded.BindFlags  = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

			if (FAILED(s_device->CreateTexture2D(&decoded, nullptr, slot.motion_decoded.ReleaseAndGetAddressOf())) ||
				FAILED(s_device->CreateUnorderedAccessView(slot.motion_decoded.Get(), nullptr,
					slot.motion_decoded_uav.ReleaseAndGetAddressOf())))
			{
				log::warn("capture: decoded-motion texture creation failed at %ux%u",
					packed_desc.Width, packed_desc.Height);
				slot.motion_decoded.Reset();
				slot.motion_decoded_uav.Reset();
				return false;
			}

			slot.motion_format = packed_desc.Format;
			log::write("capture: motion slot ready %ux%u packed=%u -> R16G16_FLOAT",
				packed_desc.Width, packed_desc.Height, static_cast<uint32_t>(packed_desc.Format));
			return true;
		}

		// ---- state, and the reason the RENDER TARGETS come off ---------------------------------
		//
		// Two separate problems, one guard.
		//
		// 1. NGX's D3D11 evaluate is a compute path and it does not put the context back as it
		//    found it. On this game we are on the immediate context, mid-frame, in the middle of
		//    the game's own recording - so anything it leaves behind is state the next draw sees.
		//
		// 2. 🔴 THE DELIVERY COPIES WRITE INTO TEXTURES THAT ARE STILL BOUND AS RENDER TARGETS.
		//    We are standing at the TAA draw; RTV0 and RTV1 are bound to the output merger right
		//    now, and those are exactly the two resources the delivery copies into. `CopyResource`
		//    into a currently-bound render target is a resource hazard: the debug layer complains
		//    and the runtime is entitled to drop the copy. Nothing would be logged and nothing
		//    would appear on screen, which is the same silent shape as the format mismatch in
		//    dlss.cpp - so the targets come off before the evaluate and go back on afterwards.
		//
		// The guard is a scope object because the delivery below has several early returns, and a
		// path that returns without restoring the output merger would leave the game drawing into
		// nothing at all.
		// 3. AND AT THE PHASE 4 SITE THERE IS A THIRD PROBLEM, WHICH IS WHY `full` EXISTS.
		//    Everywhere else this guard is used we have just SKIPPED the game's draw, and the engine
		//    goes on to set up its next one. At the upscale blit we do the opposite: the game has
		//    already bound its shader, its two textures, its samplers, its viewport and its target,
		//    and the very next thing to happen is the draw itself. Any stage NGX leaves altered is a
		//    stage that draw inherits, and the symptom would be a garbage frame nobody can attribute.
		//
		//    Whether NVIDIA's evaluate touches the graphics stages at all is not something this
		//    project can know - it is behind a DLL we cannot read, the same class of fact as the
		//    UpdateSubresource route that cost run 1 and the jitter sign that cost runs 2-4. So it
		//    is defended against rather than argued about, for ~30 COM calls once a frame.
		struct StateGuard
		{
			ID3D11DeviceContext        *ctx;
			bool                        full = false;
			ComPtr<ID3D11ComputeShader> cs;
			ID3D11ShaderResourceView   *cs_srv[8] = {};
			ID3D11Buffer               *cs_cb[8]  = {};
			ID3D11SamplerState         *cs_smp[4] = {};
			ID3D11UnorderedAccessView  *cs_uav[8] = {};
			ID3D11RenderTargetView     *rtv[8]    = {};
			ComPtr<ID3D11DepthStencilView> dsv;

			// `full` only. Sized to what a full-screen post draw can reference, not to the API
			// maxima - 128 sampler slots would be 128 AddRefs a frame to protect two.
			static constexpr UINT k_ps_srv = 8, k_ps_smp = 16, k_cb = 14, k_vb = 4;
			static constexpr UINT k_vp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
			ComPtr<ID3D11PixelShader>       ps;
			ComPtr<ID3D11VertexShader>      vs;
			ID3D11ShaderResourceView       *ps_srv[k_ps_srv] = {};
			ID3D11SamplerState             *ps_smp[k_ps_smp] = {};
			ID3D11Buffer                   *ps_cb[k_cb] = {};
			ID3D11Buffer                   *vs_cb[k_cb] = {};
			ComPtr<ID3D11InputLayout>       layout;
			D3D11_PRIMITIVE_TOPOLOGY        topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
			ID3D11Buffer                   *vb[k_vb] = {};
			UINT                            vb_stride[k_vb] = {}, vb_offset[k_vb] = {};
			ComPtr<ID3D11Buffer>            ib;
			DXGI_FORMAT                     ib_format = DXGI_FORMAT_UNKNOWN;
			UINT                            ib_offset = 0;
			ComPtr<ID3D11RasterizerState>   rs;
			D3D11_VIEWPORT                  viewports[k_vp] = {};
			UINT                            viewport_count = k_vp;
			D3D11_RECT                      scissors[k_vp] = {};
			UINT                            scissor_count = k_vp;
			ComPtr<ID3D11BlendState>        blend;
			float                           blend_factor[4] = {};
			UINT                            sample_mask = 0xFFFFFFFFu;
			ComPtr<ID3D11DepthStencilState> depth_state;
			UINT                            stencil_ref = 0;

			explicit StateGuard(ID3D11DeviceContext *c, bool full_graphics = false)
				: ctx(c), full(full_graphics)
			{
				ctx->CSGetShader(cs.GetAddressOf(), nullptr, nullptr);
				ctx->CSGetShaderResources(0, 8, cs_srv);
				ctx->CSGetConstantBuffers(0, 8, cs_cb);
				ctx->CSGetSamplers(0, 4, cs_smp);
				ctx->CSGetUnorderedAccessViews(0, 8, cs_uav);
				ctx->OMGetRenderTargets(8, rtv, dsv.GetAddressOf());

				if (full)
				{
					ctx->PSGetShader(ps.GetAddressOf(), nullptr, nullptr);
					ctx->VSGetShader(vs.GetAddressOf(), nullptr, nullptr);
					ctx->PSGetShaderResources(0, k_ps_srv, ps_srv);
					ctx->PSGetSamplers(0, k_ps_smp, ps_smp);
					ctx->PSGetConstantBuffers(0, k_cb, ps_cb);
					ctx->VSGetConstantBuffers(0, k_cb, vs_cb);
					ctx->IAGetInputLayout(layout.GetAddressOf());
					ctx->IAGetPrimitiveTopology(&topology);
					ctx->IAGetVertexBuffers(0, k_vb, vb, vb_stride, vb_offset);
					ctx->IAGetIndexBuffer(ib.GetAddressOf(), &ib_format, &ib_offset);
					ctx->RSGetState(rs.GetAddressOf());
					ctx->RSGetViewports(&viewport_count, viewports);
					ctx->RSGetScissorRects(&scissor_count, scissors);
					ctx->OMGetBlendState(blend.GetAddressOf(), blend_factor, &sample_mask);
					ctx->OMGetDepthStencilState(depth_state.GetAddressOf(), &stencil_ref);

					// And take the pixel stage's textures off, for the same reason the render
					// targets come off: the Phase 4 evaluate copies INTO our delivery texture,
					// and that texture was bound at t0 by the previous frame's redirect. Writing
					// to a resource that is still bound for reading makes the runtime silently
					// unbind it - legal, invisible, and one more thing that could put a frame on
					// screen nobody can account for. They are restored with the rest below.
					ID3D11ShaderResourceView *no_srv[k_ps_srv] = {};
					ctx->PSSetShaderResources(0, k_ps_srv, no_srv);
				}

				ID3D11RenderTargetView *none[8] = {};
				ctx->OMSetRenderTargets(8, none, nullptr);
			}

			~StateGuard()
			{
				ctx->CSSetShader(cs.Get(), nullptr, 0);
				ctx->CSSetShaderResources(0, 8, cs_srv);
				ctx->CSSetConstantBuffers(0, 8, cs_cb);
				ctx->CSSetSamplers(0, 4, cs_smp);
				ctx->CSSetUnorderedAccessViews(0, 8, cs_uav, nullptr);

				if (full)
				{
					ctx->PSSetShader(ps.Get(), nullptr, 0);
					ctx->VSSetShader(vs.Get(), nullptr, 0);
					ctx->PSSetShaderResources(0, k_ps_srv, ps_srv);
					ctx->PSSetSamplers(0, k_ps_smp, ps_smp);
					ctx->PSSetConstantBuffers(0, k_cb, ps_cb);
					ctx->VSSetConstantBuffers(0, k_cb, vs_cb);
					ctx->IASetInputLayout(layout.Get());
					ctx->IASetPrimitiveTopology(topology);
					ctx->IASetVertexBuffers(0, k_vb, vb, vb_stride, vb_offset);
					ctx->IASetIndexBuffer(ib.Get(), ib_format, ib_offset);
					ctx->RSSetState(rs.Get());
					if (viewport_count != 0)
						ctx->RSSetViewports(viewport_count, viewports);
					if (scissor_count != 0)
						ctx->RSSetScissorRects(scissor_count, scissors);
					ctx->OMSetBlendState(blend.Get(), blend_factor, sample_mask);
					ctx->OMSetDepthStencilState(depth_state.Get(), stencil_ref);

					for (auto *p : ps_srv) if (p != nullptr) p->Release();
					for (auto *p : ps_smp) if (p != nullptr) p->Release();
					for (auto *p : ps_cb)  if (p != nullptr) p->Release();
					for (auto *p : vs_cb)  if (p != nullptr) p->Release();
					for (auto *p : vb)     if (p != nullptr) p->Release();
				}

				// The output merger goes back LAST, so in `full` mode the pipeline the following
				// draw inherits is complete at the moment its targets reappear.
				ctx->OMSetRenderTargets(8, rtv, dsv.Get());

				// Get* handed us references; the Set* calls took their own.
				for (auto *p : cs_srv) if (p != nullptr) p->Release();
				for (auto *p : cs_cb)  if (p != nullptr) p->Release();
				for (auto *p : cs_smp) if (p != nullptr) p->Release();
				for (auto *p : cs_uav) if (p != nullptr) p->Release();
				for (auto *p : rtv)    if (p != nullptr) p->Release();
			}

			StateGuard(const StateGuard &) = delete;
			StateGuard &operator=(const StateGuard &) = delete;
		};

		ID3D11Texture2D *texture_of(ID3D11Resource *resource)
		{
			if (resource == nullptr)
				return nullptr;
			ID3D11Texture2D *texture = nullptr;
			if (FAILED(resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&texture))))
				return nullptr;
			return texture; // caller releases
		}
	}

	// Defined below, beside flush_ready. Both the inline path (capture_taa_draw, this game) and the
	// deferred fallback (flush_ready) end in it.
	bool run_evaluate(ID3D11DeviceContext *immediate, Pending &&moved);

	void on_init_device(ID3D11Device *device)
	{
		std::lock_guard<std::mutex> lock(s_mutex);
		s_device = device;
		s_immediate.Reset();
		if (device != nullptr)
			device->GetImmediateContext(s_immediate.ReleaseAndGetAddressOf());
	}

	void on_destroy_device()
	{
		std::lock_guard<std::mutex> lock(s_mutex);
		s_pending.clear();
		for (auto &slot : s_ring)
			slot = {};
		s_motion_zero.Reset();
		s_exposure_one.Reset();
		s_mv_compose.Reset();
		s_clamp_sampler.Reset();
		s_mv_params.Reset();
		s_mv_params_old.Reset();

		// Phase 4 state. The history and the latch go too: on a new device every texture pointer we
		// hold is meaningless, and a stale latch would put the very first capture into upscale mode
		// before any consumer on this device had been seen.
		for (auto &h : s_taa_history)
			h.Reset();
		s_taa_history_next = 0;
		s_taa_history_w = s_taa_history_h = 0;
		for (auto &s : s_upscale_snap)
			s.Reset();
		s_upscale_snap_next = 0;
		s_delivery.Reset();
		s_delivery_srv.Reset();
		s_delivery_w = s_delivery_h = 0;
		s_delivery_format = DXGI_FORMAT_UNKNOWN;
		s_upscale_consumers_seen.store(false, std::memory_order_relaxed);

		s_immediate.Reset();
		s_device.Reset();
	}

	bool capture_taa_draw(reshade::api::command_list *cmd_list, ID3D11DeviceContext *deferred,
		float jitter_x, float jitter_y, bool jitter_valid, bool scene_cut)
	{
		DLSS_TRACE("capture_taa_draw");

		// The master switch. It is also the only per-frame site that still runs when the switch is
		// off - the game's own TAA draw keeps firing this handler - so it is where our texture mip
		// LOD bias has to be taken back off. samplers::disable() is one atomic load once the bias is
		// already 0, and update_for() below re-applies it on the first capture after a re-tick.
		if (!config::enabled.load() || !dlss::available())
		{
			samplers::disable();
			return false;
		}
		if (deferred == nullptr || cmd_list == nullptr)
			return false;

		// The inputs, pulled here rather than tracked per-draw (§10 rule 2). Held as ComPtrs for the
		// whole capture: colour, depth and motion are bound again below, for the compose dispatch.
		//
		// t0..t5 in one call. Wildlands' TAA reads six textures and we want three of them; fetching
		// the block and dropping the rest is one COM call instead of three, and PSGetShaderResources
		// AddRefs every view it returns, so the ones we do not want still have to be released -
		// which is what the ComPtrs are for.
		ComPtr<ID3D11ShaderResourceView> srv_all[shaders::k_taa_srv_count];
		ComPtr<ID3D11RenderTargetView>   rtv[2];
		{
			ID3D11ShaderResourceView *raw[shaders::k_taa_srv_count] = {};
			deferred->PSGetShaderResources(0, shaders::k_taa_srv_count, raw);
			for (uint32_t i = 0; i < shaders::k_taa_srv_count; ++i)
				srv_all[i].Attach(raw[i]);

			// BOTH render targets. The game's TAA ends `mov o0.xyzw, r1.xyzw` / `mov o1.xyzw,
			// r1.xyzw` - the two targets receive identical content, RTV0 feeding the history copy
			// and RTV1 feeding the post chain and the screen. We are replacing that draw, so we owe
			// both of them the same result. (recon/shader_B7909055.asm, last three instructions.)
			deferred->OMGetRenderTargets(2, rtv[0].GetAddressOf(), nullptr);
		}

		ComPtr<ID3D11ShaderResourceView> &srv_color  = srv_all[shaders::k_taa_srv_colour];
		ComPtr<ID3D11ShaderResourceView> &srv_depth  = srv_all[shaders::k_taa_srv_depth];
		ComPtr<ID3D11ShaderResourceView> &srv_motion = srv_all[shaders::k_taa_srv_motion];

		// The positive gate. A draw that does not have colour, depth and at least one target bound
		// is not the pass we think it is, so the capture fails and the caller does NOT skip it -
		// the game renders its own frame. Fail toward vanilla.
		if (!srv_color || !srv_depth || !rtv[0])
			return false;

		ComPtr<ID3D11Resource> color_res, depth_res, output_res, output2_res, motion_res;
		srv_color->GetResource(&color_res);
		srv_depth->GetResource(&depth_res);
		rtv[0]->GetResource(&output_res);
		if (rtv[1])
			rtv[1]->GetResource(&output2_res);
		// t5. NOT optional any more, and the comment used to say it was: the compose pass that reads
		// it also produces the only depth NGX can be given, so a frame with nothing bound here is a
		// frame we cannot capture at all. The abort is below, with a log line naming the reason.
		if (srv_motion)
			srv_motion->GetResource(&motion_res);

		ComPtr<ID3D11Texture2D> color_tex, depth_tex, output_tex, output2_tex;
		color_tex.Attach(texture_of(color_res.Get()));
		depth_tex.Attach(texture_of(depth_res.Get()));
		output_tex.Attach(texture_of(output_res.Get()));
		output2_tex.Attach(texture_of(output2_res.Get()));
		if (!color_tex || !depth_tex || !output_tex)
			return false;

		D3D11_TEXTURE2D_DESC color_desc = {}, depth_desc = {}, output_desc = {};
		color_tex->GetDesc(&color_desc);
		depth_tex->GetDesc(&depth_desc);
		output_tex->GetDesc(&output_desc);

		if (color_desc.Width == 0 || color_desc.Height == 0)
			return false;
		// The TAA pass resolves into a target of its own size in both modes - what changes at reduced
		// resolution is that a LATER pass scales it up, not this one. A mismatch here means the
		// topology is not what we think it is, so fail toward vanilla rather than guess.
		if (output_desc.Width != color_desc.Width || output_desc.Height != color_desc.Height)
			return false;

		// ---- THE `hdr` FLAG NEEDS TWO FACTS, AND A FORMAT IS ONLY ONE OF THEM -------------------
		//
		// NGX's IsHDR means "the colour I am handed is LINEAR", not "the display is HDR". Deriving
		// it from the texture format alone means a chain upgraded by an HDR add-on is picked up
		// with no rebuild - which is the point, and it worked - but a container proves nothing
		// about an encoding, and 2026-08-20 produced the configuration that shows why:
		//
		//   swapchain      R16G16B16A16_FLOAT, colour space scRGB (linear)
		//   TAA colour     upgraded to FP16
		//   the tonemap    0x0B34EFD7, UNTOUCHED - still writing gamma-encoded, display-referred
		//                  values, because the HDR add-on installed was built for the Assassin's
		//                  Creed titles and does not know this game's tonemap hash
		//
		// Format alone said "linear" and we told NGX so, over sRGB-encoded data. The second fact
		// closes it: THE GAME'S OWN TONEMAP STILL BEING IN THE PIPELINE IS POSITIVE EVIDENCE THAT
		// THE VALUES ARE STILL ENCODED, whatever they are stored in. Nothing but a replacement
		// tonemapper can make this chain linear - that shader is where the curve and the gamma
		// encode live (recon/shader_0B34EFD7.asm: a filmic curve, then pow by cb5[11].w, then a
		// hard clamp to 1.0).
		//
		// Fails toward the game's own truth, which is SDR: `game_tonemap_present` defaults to
		// false meaning "not seen yet", and the FP16 term means that on an unmodified install this
		// expression cannot change an outcome either way.
		// ⚠ CORRECTED IN WL-014. Everything above this line describes why the tonemap hash was
		// chosen as the encoding half of this flag, and WL-013 measured that the choice was wrong -
		// not because the reasoning failed, but because the fact it rests on is unobtainable at
		// pipeline creation. `game_tonemap_present` records THE HASH THE GAME ASKED FOR. RenoDX
		// swaps the bytecode afterwards, and run 2 caught us doing exactly that: `matched TAA
		// hash=0xB7909055` and `the tonemap 0x0B34EFD7 is the one the recon knows`, in a process
		// where both had already been replaced by 0x6970B92A and 0x8EA4C7E2. We hashed first.
		//
		// So the encoding fact now comes from the SWAPCHAIN'S COLOUR SPACE, which is a declaration
		// about an encoding rather than a container, and which no add-on sets by accident. See
		// status.h. `game_tonemap_present` survives as a WITNESS ONLY - it still names the alpha
		// hazard in §2o.1 - and no longer decides anything.
		const bool colour_is_fp16 = (color_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
		const bool game_tonemap   = status::game_tonemap_present.load(std::memory_order_relaxed);

		// DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 == 2: gamma 1.0, i.e. linear scRGB.
		constexpr uint32_t k_colour_space_scrgb_linear = 2;
		const bool cs_seen   = status::swapchain_colour_space_seen.load(std::memory_order_relaxed);
		const uint32_t cs    = status::swapchain_colour_space.load(std::memory_order_relaxed);
		const bool cs_linear = cs_seen && cs == k_colour_space_scrgb_linear;

		// Both halves required, and both fail toward the game's own truth: an unmodified install is
		// R10G10B10A2 in an sRGB chain, so neither term can be satisfied and the flag is false
		// exactly as before. This changes no outcome without an HDR add-on present.
		const bool hdr = colour_is_fp16 && cs_linear;

		// 🔴 THE FLAG CAN NOW CHANGE BETWEEN CAPTURES, AND THAT IS WORTH A LINE EVERY TIME.
		//
		// `colour_is_fp16` is a property of THIS capture's colour texture, and WL-015 established
		// that a RenoDX chain holds more than one - so consecutive captures can disagree about hdr
		// while the presentation chain has not changed at all. Each flip forces ensure_feature to
		// rebuild the NGX feature with different flags, throwing away DLSS's accumulated history,
		// which is a plausible reading of "enabling DLSS makes the game look noisy".
		//
		// This is deliberately a WITNESS and not yet a fix. The rule that would stabilise it -
		// deriving hdr from the colour space alone, since a replaced tonemap makes the values
		// linear whatever container they land in - is defensible on paper and would change what
		// NGX is told on every frame of an HDR session. That is not a change to make from a log
		// that has never once printed a counter. One run at LogLevel=2 decides it.
		{
			static std::atomic<int> s_last_hdr { -1 };
			const int now = hdr ? 1 : 0;
			const int was = s_last_hdr.exchange(now, std::memory_order_relaxed);
			if (was != -1 && was != now)
			{
				log::write("dlss: hdr flag %d -> %d (this capture's colour is format %u, colour "
				           "space %u). Each flip REBUILDS the NGX feature and discards its history.",
					was, now, static_cast<uint32_t>(color_desc.Format), cs);
			}
		}

		if (colour_is_fp16 && !cs_seen)
		{
			log::once("fp16-no-colourspace",
				"the colour chain is FP16 but no swapchain colour space has been recorded yet, so "
				"the hdr flag has fallen back to SDR. If this line appears at all, on_init_swapchain "
				"ran after the first capture and the ORDER is the bug, not the flag.");
		}
		else if (colour_is_fp16 && !cs_linear)
		{
			log::once("fp16-not-linear",
				"the colour chain is FP16 but the swapchain colour space is %u, not %u (scRGB "
				"linear), so NGX is being told SDR. That is an HDR add-on which upgraded the "
				"formats without making the presentation chain linear - it has put display-referred "
				"values into a wider container, which is not the same as making the game HDR.",
				cs, k_colour_space_scrgb_linear);
		}
		else if (hdr && game_tonemap)
		{
			// Expected under RenoDX, and no longer a problem - it is the signature of having
			// hashed before the swap. Recorded because it is the thing that misled §2o.
			log::once("hdr-with-tonemap-hash-seen",
				"hdr=true, and the game's own tonemap hash 0x%08X was ALSO seen at pipeline "
				"creation. That is not a contradiction: we hashed the pipeline before the HDR "
				"add-on substituted its bytecode. The colour space is what settles the encoding "
				"(ARCHITECTURE 2q).",
				shaders::k_hash_tonemap);
		}
		status::taa_colour_format.store(static_cast<uint32_t>(color_desc.Format),
			std::memory_order_relaxed);
		if (static_cast<uint32_t>(color_desc.Format) != shaders::k_taa_colour_format_expected)
		{
			log::once("taa-colour-format",
				"the TAA colour is format %u, not the %u this game's recon measured. Something has "
				"upgraded the colour chain - an HDR add-on is the usual cause. DLSS is now being "
				"told its input is %s, which is correct ONLY if that upgrade also made the values "
				"linear. If the picture's contrast looks flat, this line is why.",
				static_cast<uint32_t>(color_desc.Format), shaders::k_taa_colour_format_expected,
				hdr ? "LINEAR/HDR" : "gamma-encoded");
		}

		// unique_lock rather than lock_guard: the immediate-context path at the bottom of this
		// function has to release the mutex before calling run_evaluate, which takes it itself and
		// is not recursive.
		std::unique_lock<std::mutex> lock(s_mutex);
		if (!s_device)
			return false;
		if (!create_shared_resources(deferred, color_desc.Width, color_desc.Height))
			return false;

		SnapshotSet &slot = s_ring[s_ring_next];
		if (!ensure_slot(slot, color_desc))
			return false;
		s_ring_next = (s_ring_next + 1) % k_ring_depth;

		// Upscale mode: reduced render resolution AND a confirmed display-res consumer. The latch is
		// what keeps a wrong guess harmless - see s_upscale_consumers_seen.
		const uint32_t display_w = status::display_width.load(std::memory_order_relaxed);
		const uint32_t display_h = status::display_height.load(std::memory_order_relaxed);

		// Publish what the game is rendering at. Only the TAA draw knows this - the swapchain is
		// display-sized whatever the Resolution Scale says, and the ini setting is the game's, not
		// ours. The Phase 4 scanner reads it to decide whether there is anything to look for.
		status::render_width.store(output_desc.Width, std::memory_order_relaxed);
		status::render_height.store(output_desc.Height, std::memory_order_relaxed);
		const bool reduced_res   = display_w != 0 && display_h != 0 &&
		                           (output_desc.Width < display_w || output_desc.Height < display_h);
		// At 1:1 we deliver directly, always. The AC family's `DlaaDelivery=2` route - which sends
		// DLAA through the upscale shape so that a rotating output pair is taken out of the delivery
		// path - has nothing to fix here and one thing to break; config.h has the argument. There is
		// no rotating pair on this game because the evaluate runs inline, into the very targets the
		// draw had bound.
		if (!reduced_res)
			s_upscale_consumers_seen.store(false, std::memory_order_relaxed);
		const bool upscale_mode = reduced_res && config::upscaling.load() &&
		                          s_upscale_consumers_seen.load(std::memory_order_relaxed);

		// Texture mip LOD bias (B9). Driven from the capture because this is the one place both
		// resolutions are known to be this frame's. Cheap and idempotent - it only does work when the
		// value actually changes, which is when the user moves the Resolution Modifier.
		//
		// Keyed on upscale_mode, not on reduced_res: if the redirect is not engaged the game is
		// showing its own stretched low-res frame, and biasing samplers for a reconstruction that is
		// not happening would just alias it.
		if (upscale_mode)
			samplers::update_for(output_desc.Width, display_w);
		else
			samplers::update_for(output_desc.Width, output_desc.Width);

		// Recorded onto the SAME context, at this draw's position in the command stream. That is
		// what makes the snapshot a snapshot: the copies execute where the draw would have, before
		// anything downstream can rewrite the sources.
		//
		// There is no depth copy any more - the compose dispatch below writes the depth NGX gets,
		// as a plain R32_FLOAT. See ensure_slot for why a copy could not have worked here.

		if (upscale_mode)
		{
			// THE PASSTHROUGH. Write this frame's jittered, unaccumulated colour into the TAA
			// target, exactly where the TAA draw would have written its resolved result.
			//
			// Two things depend on it. The game's own post-TAA low-res work - water above all -
			// renders INTO this texture in a later command list and would otherwise composite onto
			// whatever the previous frame left there (that is the magenta-band lesson, B2). And the
			// delayed evaluate reads the finished low-res frame back out of it, which is only the
			// right image because the passthrough put our colour there first.
			//
			// This is also why skipping the game's TAA draw stopped being optional in P4-002: if it
			// ran too, it would overwrite this with an already-resolved, unjittered image, and an
			// unjittered input is a broken input, not merely a redundant one.
			//
			// ⚠ UNDER THE GUARD, for the same reason the delivery copies are: we are standing at
			// the TAA draw and `output_res` is bound to the output merger RIGHT NOW. Copying into a
			// currently-bound render target is a resource hazard the runtime may simply drop - and
			// if it dropped THIS one the post chain would run over whatever the previous frame left
			// in that texture, silently.
			//
			// 🔴 BOTH TARGETS, AND THE SECOND ONE IS THE LOAD-BEARING ONE ON THIS GAME. The
			// reference implementation writes only RTV0 because on those engines that is the
			// texture the post chain reads. The Wildlands trace says the opposite - RTV1 is what
			// the first post pass consumes, and RTV0 is the one the engine copies into its history:
			//
			//   35649  PS 0xB7909055  rt0=046866 rt1=409244            <- the TAA resolve
			//   35655  COPY 046866 -> 458350                           <- RTV0 becomes the history
			//   35661  CS 0x93F69600  t0=409244 t1=<depth> u0=661863   <- RTV1 feeds the post chain
			//
			// Writing RTV0 alone would have left the post chain reading the previous frame's
			// content: a whole-frame ghost that no counter in this add-on would have reported.
			StateGuard passthrough_guard(deferred);
			deferred->CopyResource(output_res.Get(), color_res.Get());
			if (output2_res)
				deferred->CopyResource(output2_res.Get(), color_res.Get());
		}
		else
		{
			deferred->CopyResource(slot.color.Get(), color_res.Get());
		}

		// ---- THE MOTION VECTORS ---------------------------------------------------------------
		//
		// Dispatched HERE, at the draw's own position in the command stream, because this is the
		// only place its inputs exist. The compose shader needs the TemporalAA cbuffer (sizes,
		// jitter, and the whole clip-to-previous-clip reprojection matrix) and the engine's global
		// cbuffer - b5 and b1 - and both are bound on the PIXEL stage of this draw and nowhere
		// else. Fetching them here and rebinding them to the compute stage costs two calls.
		//
		// ⚠ THE GAME'S t5 IS NOT A MOTION-VECTOR BUFFER AND MUST NOT BE HANDED TO DLSS DIRECTLY.
		// It carries dynamic objects only; static geometry and sky are reprojected from depth
		// inside the TAA itself, per pixel, through a matrix. Passing t5 straight through would
		// give DLSS zero motion across most of the screen whenever the camera moves - see
		// src/shaders/mv_compose.hlsl, which is a transcription of the branch the game takes.
		//
		// Recording a dispatch mid-stream does mean we mutate compute state the game owns, so every
		// stage we touch is saved before and restored after.
		//
		// ⚠ THE DISPATCH IS NOT GATED ON `UseMotionVectors`, AND THAT IS DELIBERATE. It writes TWO
		// outputs: the motion vectors at u0, and at u1 the R32_FLOAT depth that is the only depth
		// NGX can be given (ensure_slot explains why a copy of the game's typeless depth-stencil
		// buffer will not do). So the pass is load-bearing whichever way the ini key is set; the key
		// decides only whether the MOTION half of its result is HANDED to NGX, which is the A/B the
		// key exists for and is decided at the evaluate.
		//
		// The consequence, stated plainly: if this dispatch cannot run, the capture fails and the
		// game renders its own frame. One code path, always exercised.
		bool motion_ready = false;
		bool depth_ready  = false;
		if (s_mv_compose && motion_res && srv_motion)
		{
			ComPtr<ID3D11Texture2D> motion_tex;
			motion_tex.Attach(texture_of(motion_res.Get()));
			if (motion_tex)
			{
				D3D11_TEXTURE2D_DESC motion_desc = {};
				motion_tex->GetDesc(&motion_desc);

				// Both the motion texture AND the depth buffer have to be the colour's size. The
				// depth check is not decoration: the compose pass now writes the DLSS depth with
				// `Load(id.xy)` over a grid sized from the colour, so a depth buffer of a different
				// size would be read at the wrong coordinate for every texel - misaligning both the
				// depth NGX gets and the camera-reprojection branch, with no fault and no log line.
				if (motion_desc.Width == color_desc.Width && motion_desc.Height == color_desc.Height &&
					depth_desc.Width  == color_desc.Width && depth_desc.Height  == color_desc.Height &&
					ensure_motion(slot, motion_desc))
				{
					// Save what we are about to overwrite.
					ComPtr<ID3D11ComputeShader>       prev_cs;
					ID3D11ShaderResourceView         *prev_srv[3] = {};
					ID3D11Buffer                     *prev_cb[3]  = {};
					ID3D11SamplerState               *prev_smp[1] = {};
					ID3D11UnorderedAccessView        *prev_uav[2] = {};
					deferred->CSGetShader(prev_cs.GetAddressOf(), nullptr, nullptr);
					deferred->CSGetShaderResources(0, 3, prev_srv);
					deferred->CSGetConstantBuffers(0, 3, prev_cb);
					deferred->CSGetSamplers(0, 1, prev_smp);
					deferred->CSGetUnorderedAccessViews(0, 2, prev_uav);

					// TemporalAA -> b0, engine globals -> b1, matching mv_compose.hlsl's register
					// order. On the game's side those are b5 and b1 (shaders.h).
					ComPtr<ID3D11Buffer> cb_temporal, cb_global;
					deferred->PSGetConstantBuffers(shaders::k_taa_cb_temporal, 1, cb_temporal.GetAddressOf());
					deferred->PSGetConstantBuffers(shaders::k_taa_cb_global,   1, cb_global.GetAddressOf());

					// ---- THE SAMPLER IS THE GAME'S OWN, AND THAT IS NOT A CONVENIENCE --------
					//
					// The compose pass replicates the game's own taps, so it has to replicate their
					// FILTERING too, and this project has no way to know what that filtering is: a
					// trace records which sampler slot a draw used, never the sampler's state.
					//
					// It matters at every silhouette. If the game's sampler is POINT and ours is
					// LINEAR, the far-test `depth < 0.005` runs on a foreground/background average,
					// the reprojection feeds that averaged depth into the matrix and rings every
					// object with wrong previous-frame positions, and the colour's ALPHA - a binary
					// "this pixel has a velocity" flag - becomes fractional, so a one-pixel halo of
					// static background reads a moving object's velocity.
					//
					// Taking the game's own sampler makes the question moot rather than answered.
					// s10 is the slot its TAA samples every current-frame texture with
					// (recon/shader_B7909055.asm). Our own linear-clamp sampler is the fallback for
					// the case where nothing is bound there.
					ComPtr<ID3D11SamplerState> game_sampler;
					deferred->PSGetSamplers(shaders::k_taa_sampler, 1, game_sampler.GetAddressOf());

					// Colour first: the compose pass reads its ALPHA, which is the game's own
					// "this pixel has a velocity of its own" flag.
					ID3D11ShaderResourceView  *srvs[3] = { srv_color.Get(), srv_depth.Get(), srv_motion.Get() };
					// b2 is OURS, and leaving it unbound was a real bug the review caught: CS slot 2
					// would keep whatever the game's last compute dispatch left there, so the
					// shader's MotionClamp switch read an arbitrary float from unrelated engine data
					// and flipped frame to frame.
					ID3D11Buffer              *cbs[3]  = { cb_temporal.Get(), cb_global.Get(),
						config::mover_mv_fix.load(std::memory_order_relaxed) ? s_mv_params.Get() : s_mv_params_old.Get() };
					ID3D11SamplerState        *smps[1] = { game_sampler ? game_sampler.Get() : s_clamp_sampler.Get() };
					// u0 = motion vectors, u1 = the R32_FLOAT depth NGX gets.
					ID3D11UnorderedAccessView *uavs[2] = { slot.motion_decoded_uav.Get(), slot.depth_uav.Get() };

					// Once, so the filter the pass actually ran with is on the record rather than
					// assumed. A D3D11_FILTER of 0 is MIN_MAG_MIP_POINT; 0x15 is MIN_MAG_MIP_LINEAR.
					if (game_sampler)
					{
						D3D11_SAMPLER_DESC gd = {};
						game_sampler->GetDesc(&gd);
						log::once("compose-sampler",
							"capture: compose pass uses the GAME's sampler from s%u - filter=0x%02X "
							"address=%u/%u", shaders::k_taa_sampler,
							static_cast<uint32_t>(gd.Filter),
							static_cast<uint32_t>(gd.AddressU), static_cast<uint32_t>(gd.AddressV));
					}
					else
					{
						log::once("compose-sampler",
							"capture: nothing bound at the game's sampler slot s%u - the compose pass "
							"is using our own linear-clamp fallback", shaders::k_taa_sampler);
					}

					deferred->CSSetShader(s_mv_compose.Get(), nullptr, 0);
					deferred->CSSetShaderResources(0, 3, srvs);
					deferred->CSSetConstantBuffers(0, 3, cbs);
					deferred->CSSetSamplers(0, 1, smps);
					deferred->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
					deferred->Dispatch((color_desc.Width + 7) / 8, (color_desc.Height + 7) / 8, 1);

					// Unbind ours before restoring, so a UAV can never remain bound to a texture
					// something downstream reads as an SRV.
					ID3D11UnorderedAccessView *null_uav[2] = {};
					deferred->CSSetUnorderedAccessViews(0, 2, null_uav, nullptr);

					deferred->CSSetShader(prev_cs.Get(), nullptr, 0);
					deferred->CSSetShaderResources(0, 3, prev_srv);
					deferred->CSSetConstantBuffers(0, 3, prev_cb);
					deferred->CSSetSamplers(0, 1, prev_smp);
					deferred->CSSetUnorderedAccessViews(0, 2, prev_uav, nullptr);

					// CSGet* returns references we own.
					for (auto *s : prev_srv) if (s != nullptr) s->Release();
					for (auto *b : prev_cb)  if (b != nullptr) b->Release();
					for (auto *s : prev_smp) if (s != nullptr) s->Release();
					for (auto *u : prev_uav) if (u != nullptr) u->Release();

					if (!cb_temporal || !cb_global)
					{
						// Nothing faults: an unbound constant buffer reads as zeroes. But a zero
						// inverse render size makes every UV zero and a zero matrix sends the whole
						// frame to one point - motion would be garbage rather than absent, which is
						// the worse of the two failures. Say so, once, loudly.
						log::once("mv-cb-missing",
							"capture: TAA draw is missing a constant buffer (b%u=%d b%u=%d) - "
							"motion vectors will be WRONG, not merely absent",
							shaders::k_taa_cb_temporal, cb_temporal ? 1 : 0,
							shaders::k_taa_cb_global,   cb_global   ? 1 : 0);
					}
					else
					{
						depth_ready  = true;
						motion_ready = config::use_motion_vectors();
						s_motion_dispatched.fetch_add(1, std::memory_order_relaxed);
						log::once("first-mv-compose",
							"dlss: first compose dispatch at the draw (%ux%u) - motion (%s) + "
							"R32_FLOAT depth from a %u-format source",
							color_desc.Width, color_desc.Height,
							motion_ready ? "handed to NGX" : "computed but UseMotionVectors=0",
							static_cast<uint32_t>(depth_desc.Format));
					}
				}
			}
		}

		// No depth, no DLSS. The compose dispatch is the only producer of a depth NGX can consume
		// (ensure_slot), so a frame where it could not run is a frame we have no business capturing
		// - fail here and the game draws its own, which is the whole contract.
		//
		// It is logged once and always-on, because "DLSS silently does nothing" needs to name its
		// own reason. The three ways to get here are: the compose shader failed to compile at load,
		// the game bound no motion texture at t5, or the motion texture is not the render size.
		if (!depth_ready)
		{
			log::once("no-depth",
				"dlss: the compose dispatch could not run (shader=%d motion bound=%d) - no depth for "
				"NGX, so nothing is captured and the game renders its own frame",
				s_mv_compose ? 1 : 0, (motion_res && srv_motion) ? 1 : 0);
			return false;
		}

		if (!jitter_valid)
			s_jitter_fallback.fetch_add(1, std::memory_order_relaxed);

		// Remember this TAA target as one of the game's, for the composite pairing key (Phase 4).
		//
		// NO LOCK HERE, deliberately: `s_mutex` is already held from the top of this function and it
		// is not recursive, so taking it again would self-deadlock on the very first TAA draw. The
		// compiler's shadowing warning is what caught that; without it this would have shipped as a
		// hang on frame one.
		{
			if (s_taa_history_w != output_desc.Width || s_taa_history_h != output_desc.Height)
			{
				for (auto &h : s_taa_history)
					h.Reset();
				s_taa_history_next = 0;
				s_taa_history_w    = output_desc.Width;
				s_taa_history_h    = output_desc.Height;
			}
			s_taa_output_format = output_desc.Format;

			// 🔴 BOTH RENDER TARGETS, AND WL-015 GOT THIS WRONG BY RECORDING ONLY ONE.
			//
			// `output_desc` is RTV0. Run 5 measured RTV0=24 and RTV1=10 with the upscale blit's
			// source at 10, so a set built from RTV0 alone held {24} and refused the blit for
			// exactly the reason WL-015 was meant to remove:
			//
			//     capture: the TAA has now resolved into 1 distinct colour format(s); newest is 24
			//     upscale blit: t0 ... fmt=10 | not matched: [source format is not one the TAA resolves into]
			//
			// RTV1 is the one that matters here and it is not a coincidence: ARCHITECTURE §1 has
			// RTV1 feeding the post chain, and the blit's source IS the post chain's output
			// (question 7). So the format the blit arrives with is RTV1's, by construction - the
			// set has to contain it or the key can never match on an upgraded chain.
			//
			// The TAA's colour INPUT goes in too. It is the same texture family one frame older -
			// t0 measured 10 in the same run - and a chain that upgraded the input but not the
			// output is precisely the mixed state this set exists to represent.
			note_taa_format(output_desc.Format);
			if (output2_tex)
			{
				D3D11_TEXTURE2D_DESC o2 = {};
				output2_tex->GetDesc(&o2);
				note_taa_format(o2.Format);
			}
			note_taa_format(color_desc.Format);

			bool known = false;
			for (const auto &h : s_taa_history)
				if (h.Get() == output_tex.Get()) { known = true; break; }

			if (!known)
			{
				s_taa_history[s_taa_history_next] = output_tex;
				s_taa_history_next = (s_taa_history_next + 1) % k_taa_history;

				uint32_t distinct = 0;
				for (const auto &h : s_taa_history)
					if (h) ++distinct;
				log::write("capture: TAA output #%u is a new target (%ux%u) - %u distinct known",
					distinct, output_desc.Width, output_desc.Height, distinct);
			}
		}

		Pending entry;
		entry.upscale  = upscale_mode;
		// In upscale mode the colour is deliberately left null: the evaluate wants the FINISHED
		// low-res frame, which does not exist yet - the game has post-TAA work still to draw into
		// `output`. run_evaluate snapshots it out of `output` at evaluate time instead.
		if (!upscale_mode)
			entry.color = slot.color;
		entry.depth    = slot.depth;
		entry.output   = output_tex;
		entry.output2  = output2_tex;
		if (motion_ready)
			entry.motion_decoded = slot.motion_decoded;
		entry.scene_cut = scene_cut;
		entry.jitter_x = jitter_x;
		entry.jitter_y = jitter_y;
		entry.width    = color_desc.Width;
		entry.height   = color_desc.Height;
		entry.hdr      = hdr;
		entry.identity = deferred; // becomes the command list at FinishCommandList
		entry.frame_stamp = status::frames.load(std::memory_order_relaxed) + 1;

		s_captured.fetch_add(1, std::memory_order_relaxed);

		// ---- WILDLANDS: THE EVALUATE RUNS RIGHT HERE ------------------------------------------
		//
		// This game records its TAA on the IMMEDIATE context (trace i=35649, no `cl` field, and the
		// whole post chain with it). Both Assassin's Creed titles record theirs on a deferred one,
		// which is why the sibling projects need the pending queue, the FinishCommandList identity
		// chain and the ready latch at all: NGX's D3D11 evaluate cannot be recorded into a deferred
		// list, so it has to be displaced in time to the execute that carries the pass consuming the
		// TAA output, and every input has to survive that gap in a private snapshot.
		//
		// None of that displacement exists here. We are already on the immediate context, at exactly
		// the point in the command stream the game's own resolve would have occupied, and the two
		// render targets we are about to write are still bound. So: evaluate now, deliver now,
		// return true, and the game's draw is skipped.
		//
		// The queue below is kept, not deleted, and this is deliberate. It is the path that runs if
		// a future patch, a different graphics setting, or a wrapper ever moves this pass onto a
		// deferred context - in which case `s_pending` fills, `on_secondary_execute` walks it, and
		// `flush_ready` finishes the job exactly as it does on Odyssey. The alternative was to strip
		// it and have that case silently do nothing.
		// ---- PHASE 4: IN UPSCALE MODE THE EVALUATE DOES *NOT* RUN HERE -------------------------
		//
		// This is the one place the two modes genuinely differ in shape, and the reason is in the
		// trace rather than in anybody's preference.
		//
		// DLAA delivers into the two render targets this draw had bound, so the right moment is
		// now: the inputs are live, the targets are live, and nothing downstream has moved.
		//
		// Upscaling cannot. Its result is display-resolution and those targets are render-
		// resolution, so it goes to the pass that stretches the frame instead - and what that pass
		// samples is not this draw's output, it is the output of a whole post chain that has not
		// run yet (a compute pass off RTV1, a half-resolution chain, a composite). Evaluating here
		// would hand NGX a frame with none of that in it and then throw the game's own copy away.
		//
		// So the entry waits, in the queue, for THIS FRAME's upscale blit. The passthrough above
		// has already put our jittered colour where the post chain will find it; upscale_at_blit
		// picks the entry up a few hundred draws later, snapshots what the blit was about to
		// sample, and evaluates there.
		//
		// `ready` stays FALSE deliberately. It is flush_ready's latch - the deferred DLAA fallback
		// - and an upscale entry taken by that path would evaluate with no colour source at all and
		// be consumed for nothing.
		if (upscale_mode)
		{
			while (s_pending.size() >= k_max_pending)
			{
				s_pending.pop_front();
				s_dropped_full.fetch_add(1, std::memory_order_relaxed);
			}
			s_pending.push_back(std::move(entry));
			// The game's own resolve is skipped: it would overwrite the passthrough with an
			// already-accumulated, unjittered image, and an unjittered input is a broken input
			// rather than a redundant one.
			return true;
		}

		const bool on_immediate = (s_immediate && deferred == s_immediate.Get());
		if (on_immediate)
		{
			lock.unlock();   // run_evaluate takes s_mutex itself, and it is not recursive
			return run_evaluate(deferred, std::move(entry));
		}

		while (s_pending.size() >= k_max_pending)
		{
			s_pending.pop_front();
			s_dropped_full.fetch_add(1, std::memory_order_relaxed);
		}
		s_pending.push_back(std::move(entry));

		// The deferred path cannot deliver yet - the evaluate is still frames away - so the game's
		// own TAA draw is allowed to proceed and leave a valid image in the target. That is the
		// fail-toward-vanilla trade, and it is the reason this returns false rather than true.
		return false;
	}

	void on_secondary_execute(reshade::api::command_list *primary, reshade::api::command_list *secondary)
	{
		if (primary == nullptr || secondary == nullptr)
			return;

		void *primary_native   = reinterpret_cast<void *>(primary->get_native());
		void *secondary_native = reinterpret_cast<void *>(secondary->get_native());
		if (primary_native == nullptr || secondary_native == nullptr)
			return;

		std::lock_guard<std::mutex> lock(s_mutex);
		if (s_pending.empty())
			return;

		const bool primary_is_immediate = (s_immediate && primary_native == s_immediate.Get());

		for (auto &entry : s_pending)
		{
			if (entry.identity != secondary_native)
				continue;

			if (primary_is_immediate)
			{
				// ExecuteCommandList on the immediate context: the capture's own GPU work,
				// including our snapshot copies, is now submitted. The evaluate may use it.
				entry.ready = true;
			}
			else
			{
				// FinishCommandList: the recorded content moved into a new command list. Follow it.
				entry.identity = primary_native;
			}
			break;
		}
	}

	bool is_immediate_context(void *native)
	{
		if (native == nullptr)
			return false;
		std::lock_guard<std::mutex> lock(s_mutex);
		return s_immediate && native == s_immediate.Get();
	}

	bool upscale_engaged() { return s_upscale_consumers_seen.load(std::memory_order_relaxed); }

	ID3D11ShaderResourceView *note_composite_draw(ID3D11Resource *scene, uint32_t rt_width, uint32_t rt_height)
	{
		if (scene == nullptr)
			return nullptr;

		// THE MASTER SWITCH HAS TO REACH THE REDIRECT TOO. This is the P4-011 freeze.
		//
		// Unticking Enabled stops the capture (capture_taa_draw) and the evaluate (flush_ready), so
		// nothing writes s_delivery any more. Its SRV stays perfectly valid, and this function used
		// to hand it back regardless - so the composite went on sampling a texture nobody refreshes.
		// The scene froze on the last upscaled frame while the UI, which the composite draws from a
		// separate layer, carried on moving over the top of it. Game logic and input were never
		// touched, which is exactly what made it read as "rendering frozen, game still running".
		//
		// Upscale mode only, which is why the toggle behaved correctly at 100%: in DLAA `larger` is
		// false, nothing is redirected, and the game's own TAA draw refills its own target.
		//
		// Gated on dlss::available() as well, for the same reason flush_ready is: if NGX goes away
		// after a delivery, the deliveries stop and this texture would freeze the same way.
		if (!config::enabled.load() || !dlss::available())
		{
			log::on_change("copy-disabled",
				"copy: NOT redirected - DLSS is disabled, the game's own frame stands");
			return nullptr;
		}

		bool     known = false;
		uint32_t taa_w = 0, taa_h = 0;
		{
			std::lock_guard<std::mutex> lock(s_mutex);
			taa_w = s_taa_history_w;
			taa_h = s_taa_history_h;
			for (const auto &h : s_taa_history)
				if (h.Get() == scene) { known = true; break; }
		}

		(known ? s_comp_scene_known : s_comp_scene_unknown).fetch_add(1, std::memory_order_relaxed);

		// The scene texture's own size, so the "is this an upscaler?" test does not depend on the
		// scene happening to be one of our known TAA outputs. On this game it will not be: the
		// engine runs a whole post chain (sharpen, grain, vignette) between the TAA output and the
		// copy that would do the scaling, so the texture that copy samples is the post chain's
		// result, not the TAA's. Phase 4 needs to know that; this is how it gets told.
		uint32_t scene_w = 0, scene_h = 0;
		{
			ComPtr<ID3D11Texture2D> scene_tex;
			scene_tex.Attach(texture_of(scene));
			if (scene_tex)
			{
				D3D11_TEXTURE2D_DESC sd = {};
				scene_tex->GetDesc(&sd);
				scene_w = sd.Width;
				scene_h = sd.Height;
			}
		}

		// A target strictly larger than the source is the positive identification of an upscaling
		// consumer - i.e. the pass Phase 4 has to take over. Strictly larger rather than
		// "== display resolution" is deliberate: it cannot be fooled by a same-size offscreen user,
		// and it does not need to know the display resolution at all.
		const bool scales = scene_w != 0 && rt_width > scene_w && rt_height > scene_h;
		if (scales)
			s_comp_rt_larger.fetch_add(1, std::memory_order_relaxed);

		// 🔴 THIS FUNCTION NO LONGER REDIRECTS ANYTHING. IT IS PURE MEASUREMENT, AND THAT IS THE
		// PHASE 4 DECISION RATHER THAN AN OVERSIGHT.
		//
		// It was written for 0x4671BB12, the one-instruction full-screen copy, on the reference
		// implementation's assumption that the copy IS the upscaler. Runs 1 and 3 killed that here:
		// 360 of those copies an interval, every one render-res to render-res, `larger=0` all
		// session - and the pass that does scale, 0xC07F32E0, samples the post chain's output, so
		// `known` reads 0 by construction. The redirect could therefore only ever fire on a
		// coincidence, and one of the jobs 0x4671BB12 does is the FINAL BLIT of the finished,
		// UI-composited image into the swapchain. Firing on that would put the bare DLSS output on
		// screen with no HUD.
		//
		// Phase 4's redirect lives in upscale_at_blit instead, on a seven-part key. What survives
		// here is the counters - `known`, `unknown` and `larger` are how the pipeline shape gets
		// re-checked after a game patch, and they cost one increment on a draw we already inspect.
		const bool redirect = false;

		// One line per distinct topology, not per draw.
		//
		// ⚠ THE SITE KEY CARRIES THE SIZES, AND THAT IS NOT DECORATION. `log::on_change` remembers
		// the last line PER SITE and emits when it differs, which gives one line per topology only
		// as long as there is one topology. Both Assassin's Creed mods have exactly one composite a
		// frame, so a fixed site name was right there.
		//
		// This game issues 0x4671BB12 at least three times a frame for unrelated jobs, with
		// different sources and different sizes. On a single site key each of them would look like
		// "changed" to the one before it and the line would fire three or four times EVERY FRAME -
		// megabytes a minute at the default log level, and the flood would bury the lines that
		// matter. Keying by shape gives each distinct topology its own memory, which is what the
		// call was always meant to mean.
		char site[64];
		std::snprintf(site, sizeof(site), "copy-%ux%u-%ux%u", scene_w, scene_h, rt_width, rt_height);

		log::on_change(site,
			"copy: source %s %ux%u -> target %ux%u | %s",
			known ? "IS a known TAA output," : "is NOT a TAA output,",
			scene_w, scene_h, rt_width, rt_height,
			scales ? "scaling, but this pass is recon only - Phase 4 redirects 0xC07F32E0"
			       : "no scaling - recon only");

		if (!redirect)
			return nullptr;

		// Confirmed: a display-res consumer of a low-res scene, recording now. Latch it, so the NEXT
		// capture switches to upscale mode. Deliberately in this order - the redirect is proven to
		// engage before any capture starts relying on it, which costs one frame of DLAA-at-render-res
		// and buys the guarantee that we never passthrough into a frame nobody redirects.
		s_upscale_consumers_seen.store(true, std::memory_order_relaxed);

		// Rebind only once there is something to rebind TO. Before the first evaluate has delivered,
		// the delivery texture is empty; showing the game its own low-res frame for one frame is
		// correct, showing it an uninitialised texture is not.
		std::lock_guard<std::mutex> lock(s_mutex);
		return s_delivery_srv ? s_delivery_srv.Get() : nullptr;
	}

	// ---- PHASE 4: THE UPSCALE BLIT ---------------------------------------------------------------
	//
	// 0xC07F32E0, 440 bytes, three instructions:
	//
	//     sample o0.xyzw, v1.xy, t0.xyzw, s12      // colour, at the DESTINATION's uv
	//     sample r0.x,    v1.xy, t1.xyzw, s10      // depth
	//     mov    oDepth,  r0.x
	//
	// When the target is bigger than the source, the SAMPLER is the game's upscaler. That is the
	// whole of what "the game is scaling the frame up and this mod is not" means, and taking it
	// over is the whole of Phase 4: put a display-resolution reconstruction in t0 and the stretch
	// collapses to a 1:1 sample. The depth half is left completely alone - the trace shows the HUD
	// and the world-anchored markers drawn after this pass, and they depth-test against what it
	// writes.
	//
	// ---- WHY THE EVALUATE IS HERE AND NOT AT THE TAA DRAW ---------------------------------------
	//
	// Because this is the only site where the frame DLSS has to reconstruct actually exists. The
	// TAA draw is followed by a compute post pass, a half-resolution chain and a composite, all at
	// render resolution, and every one of them is part of the picture. Evaluating at the TAA draw
	// would upscale the frame as it was before any of that and then discard the game's own copy.
	//
	// ---- THE KEY IS SEVEN POSITIVE CONDITIONS, NOT ONE ------------------------------------------
	//
	// The reference implementation's key - "the source is a texture we watched the TAA write" -
	// cannot be used here: run 3 measured `known=0` for a whole session, because the post chain
	// runs in between. The answer is not to drop the key but to replace it with a stronger one, so
	// that a miss is still a miss and the redirect can never reach the engine's final blit of the
	// finished, UI-composited image into the swapchain:
	//
	//   1. the pixel shader is 0xC07F32E0            (the caller's dispatch; a game patch that
	//                                                 changes the pass changes its hash and the mod
	//                                                 quietly does nothing)
	//   2. a TAA draw has published a render size this session
	//   3. the sampled texture is EXACTLY that render size
	//   4. the target is strictly larger in both axes
	//   5. the target is EXACTLY the display size
	//   6. the sampled texture's format is the format the TAA resolves into
	//   7. it is recording on the IMMEDIATE context, because the evaluate happens right here
	//
	// Every one of them is something we measured rather than assumed, and a failure logs which.
	ID3D11ShaderResourceView *upscale_at_blit(ID3D11DeviceContext *immediate, ID3D11Resource *scene,
		uint32_t rt_width, uint32_t rt_height)
	{
		DLSS_TRACE("upscale_at_blit");
		s_blit_seen.fetch_add(1, std::memory_order_relaxed);
		log::once("h-upscale-blit", "handler reached: the upscale blit 0xC07F32E0 (first fire)");

		if (immediate == nullptr || scene == nullptr)
			return nullptr;

		// The master switch has to reach the redirect too - see note_composite_draw's P4-011 note.
		// Untick Enabled and the deliveries stop while this SRV stays perfectly valid, so the scene
		// would freeze on the last upscaled frame with the HUD still moving over it.
		if (!config::enabled.load() || !dlss::available() || !config::upscaling.load())
			return nullptr;

		// 🔴 THE IMMEDIATE CONTEXT, AND THIS IS A HARD GATE RATHER THAN AN ASSUMPTION.
		//
		// The evaluate happens right here, and NGX's D3D11 evaluate CANNOT be recorded into a
		// deferred command list. The 2026-08-18 trace puts this game's whole post chain on the
		// immediate context and run 3 measured the blit arriving on the plain `draw` route, but
		// neither of those is a promise: an engine is allowed to record any pass anywhere, and a
		// graphics setting or a patch is all it would take. Getting it wrong here is not a soft
		// failure, so it is checked rather than trusted.
		//
		// If it ever fires, the answer is the pending queue the DLAA path still carries - the
		// entry would wait for the execute that runs this list, exactly as it does on Odyssey.
		if (!is_immediate_context(immediate))
		{
			log::once("blit-deferred",
				"upscale blit: 0xC07F32E0 is being recorded on a DEFERRED context. The evaluate "
				"cannot run there, so upscaling stays off and the game does its own scaling.");
			return nullptr;
		}

		const uint32_t render_w  = status::render_width.load(std::memory_order_relaxed);
		const uint32_t render_h  = status::render_height.load(std::memory_order_relaxed);
		const uint32_t display_w = status::display_width.load(std::memory_order_relaxed);
		const uint32_t display_h = status::display_height.load(std::memory_order_relaxed);

		uint32_t    scene_w = 0, scene_h = 0;
		DXGI_FORMAT scene_fmt = DXGI_FORMAT_UNKNOWN;
		{
			ComPtr<ID3D11Texture2D> scene_tex;
			scene_tex.Attach(texture_of(scene));
			if (!scene_tex)
				return nullptr;
			D3D11_TEXTURE2D_DESC sd = {};
			scene_tex->GetDesc(&sd);
			scene_w   = sd.Width;
			scene_h   = sd.Height;
			scene_fmt = sd.Format;
		}

		DXGI_FORMAT taa_format   = DXGI_FORMAT_UNKNOWN;
		bool        fmt_is_colour = false;
		uint32_t    fmt_known     = 0;
		{
			std::lock_guard<std::mutex> lock(s_mutex);
			taa_format    = s_taa_output_format;
			fmt_is_colour = is_taa_colour_format(scene_fmt);
			fmt_known     = s_taa_format_count;
		}

		const bool have_render   = render_w != 0 && render_h != 0;
		const bool src_is_render = have_render && scene_w == render_w && scene_h == render_h;
		const bool rt_larger     = scene_w != 0 && rt_width > scene_w && rt_height > scene_h;
		const bool rt_is_display = display_w != 0 && display_h != 0 &&
		                           rt_width == display_w && rt_height == display_h;
		const bool src_is_colour = fmt_known != 0 && fmt_is_colour;
		const bool matched = src_is_render && rt_larger && rt_is_display && src_is_colour;

		// One line per distinct topology, keyed by shape - the same reason note_composite_draw
		// keys by shape. And it names WHICH condition failed, because "not matched" on its own is
		// four different problems with four different fixes. (Conditions 1 and 7 cannot reach this
		// line: the hash is the caller's dispatch and the context check returns above, each with
		// its own message.)
		{
			char site[80];
			std::snprintf(site, sizeof(site), "blit-%ux%u-%ux%u-%u",
				scene_w, scene_h, rt_width, rt_height, static_cast<uint32_t>(scene_fmt));
			log::on_change(site,
				"upscale blit: t0 %ux%u fmt=%u -> target %ux%u | render=%ux%u display=%ux%u | %s%s%s%s%s",
				scene_w, scene_h, static_cast<uint32_t>(scene_fmt), rt_width, rt_height,
				render_w, render_h, display_w, display_h,
				matched ? "MATCHED - taking this pass over" : "not matched:",
				matched ? "" : (src_is_render ? "" : " [source is not the render size]"),
				matched ? "" : (rt_larger     ? "" : " [target is not larger]"),
				matched ? "" : (rt_is_display ? "" : " [target is not the display size]"),
				matched ? "" : (src_is_colour ? "" : " [source format is not one the TAA resolves into]"));
		}

		if (!matched)
			return nullptr;

		s_blit_matched.fetch_add(1, std::memory_order_relaxed);

		// Confirmed: a display-res consumer of a render-res frame, recording now. Latch it so the
		// NEXT capture switches to upscale mode. Deliberately in this order - the redirect is
		// proven to engage before any capture starts relying on it, which costs one frame of
		// DLAA-at-render-res and buys the guarantee that we never pass a raw jittered frame
		// through into a frame nobody redirects.
		if (!s_upscale_consumers_seen.exchange(true, std::memory_order_relaxed))
			log::write("dlss: upscaling ENGAGED - %ux%u -> %ux%u via 0xC07F32E0. The next capture "
			           "switches to upscale mode; this frame still shows the game's own stretch.",
				render_w, render_h, display_w, display_h);

		// One redirect per frame (see s_blit_redirect_frame).
		const uint32_t frame_stamp = status::frames.load(std::memory_order_relaxed) + 1;
		if (s_blit_redirect_frame.load(std::memory_order_relaxed) == frame_stamp)
			return nullptr;

		// Take THIS frame's capture. A stamp compare rather than "whatever is at the front of the
		// queue": an entry from an earlier frame carries an earlier frame's jitter, depth and
		// motion, and handing those to NGX alongside this frame's colour is a misregistration that
		// nothing downstream could report.
		Pending entry;
		bool have_entry = false;
		{
			std::lock_guard<std::mutex> lock(s_mutex);
			for (auto it = s_pending.begin(); it != s_pending.end();)
			{
				if (!it->upscale)          { ++it; continue; }
				if (it->frame_stamp == frame_stamp)
				{
					entry = std::move(*it);
					s_pending.erase(it);
					have_entry = true;
					break;
				}
				// An upscale entry from an older frame will never be claimed - this is the only
				// site that can claim one - so drop it here rather than letting it age out.
				it = s_pending.erase(it);
				s_dropped_aged.fetch_add(1, std::memory_order_relaxed);
			}
		}

		if (!have_entry)
		{
			// No capture this frame means the TAA draw was not replaced, which means the game's own
			// resolve ran and its target holds a properly accumulated frame. Leaving the binding
			// alone shows exactly that, stretched - soft, correct, and the fail-toward-vanilla
			// answer. It is the normal state of the first frame or two after a resolution change.
			s_upscale_no_entry.fetch_add(1, std::memory_order_relaxed);
			// No frame number in the text: on_change emits when the LINE differs, so a value that
			// changes every frame would turn a state notice into a per-frame flood. The counter in
			// the periodic block is what carries the rate.
			log::on_change("blit-no-entry",
				"upscale blit: matched, but no capture is waiting for this frame - the game's own "
				"resolve ran and its own frame stands");
			return nullptr;
		}

		entry.upscale_src = scene;

		// 🔴 THE FULL STATE GUARD, AND IT EXISTS ONLY HERE. Every other evaluate site has just
		// skipped the game's draw; this one is standing between the game's bindings and the draw
		// that consumes them. run_evaluate takes its own guard for the compute stage and the output
		// merger; this outer one adds the graphics stages, and being outermost it restores last.
		bool ok = false;
		{
			StateGuard blit_guard(immediate, /*full_graphics=*/true);
			ok = run_evaluate(immediate, std::move(entry));
		}

		if (!ok)
		{
			s_upscale_eval_failed.fetch_add(1, std::memory_order_relaxed);

			// 🔴 A FAILED UPSCALE EVALUATE IS NOT A VANILLA FRAME, AND THAT IS WHY THIS EXISTS.
			//
			// In upscale mode the TAA draw was skipped and its targets hold our raw jittered
			// colour, so this frame shows an unresolved image - not the game's own. One is a
			// blink; a persistent failure is a broken mod that keeps insisting. So a streak drops
			// the latch: captures go back to DLAA at render resolution, the game's own stretch
			// returns, and the picture is soft but correct for the rest of the session.
			const uint32_t streak = s_upscale_fail_streak.fetch_add(1, std::memory_order_relaxed) + 1;
			if (streak >= k_upscale_fail_limit &&
				s_upscale_consumers_seen.exchange(false, std::memory_order_relaxed))
			{
				log::warn("dlss: %u upscale evaluates in a row failed - DISENGAGING upscaling and "
				          "falling back to DLAA at render resolution (%ux%u), which the game will "
				          "stretch itself. The picture will be softer and it will be correct.",
					streak, render_w, render_h);
			}
			return nullptr;
		}

		s_upscale_fail_streak.store(0, std::memory_order_relaxed);
		s_upscale_eval_ok.fetch_add(1, std::memory_order_relaxed);

		std::lock_guard<std::mutex> lock(s_mutex);
		if (!s_delivery_srv)
			return nullptr;

		s_blit_redirect_frame.store(frame_stamp, std::memory_order_relaxed);
		s_blit_redirected.fetch_add(1, std::memory_order_relaxed);
		log::once("first-blit-redirect",
			"dlss: first upscale redirect - 0xC07F32E0's t0 now reads our %ux%u result instead of "
			"a %ux%u frame it would have stretched", s_delivery_w, s_delivery_h, scene_w, scene_h);
		return s_delivery_srv.Get();
	}

	void flush_ready(ID3D11DeviceContext *immediate)
	{
		DLSS_TRACE("flush_ready");
		log::once("h-flush-ready", "handler reached: flush_ready on the immediate context (first fire)");

		if (immediate == nullptr || !config::enabled.load() || !dlss::available())
			return;

		Pending entry;
		{
			std::lock_guard<std::mutex> lock(s_mutex);
			// `!upscale` as well as `ready`: this is the DEFERRED DLAA fallback, and an upscale
			// entry belongs to the blit site, which supplies the colour source this path has not
			// got. Taking one here would evaluate on nothing and consume the frame's capture.
			auto it = s_pending.begin();
			for (; it != s_pending.end(); ++it)
				if (it->ready && !it->upscale)
					break;
			if (it == s_pending.end())
				return; // nothing submitted yet - leave the game's own frame alone

			entry = std::move(*it);
			s_pending.erase(it);
		}

		(void)run_evaluate(immediate, std::move(entry));
	}

	// Everything from "we have a complete capture" to "the result is on screen". Two callers:
	// `capture_taa_draw` calls it INLINE on this game, where the TAA runs on the immediate context
	// and nothing is displaced; `flush_ready` calls it for the deferred fallback, where the entry
	// has been waiting in the pending queue for its command list to execute.
	//
	// Returns true only if a result actually reached the game's render targets. The TAA-draw path
	// uses that as its skip decision, so a false anywhere in here means the game draws its own
	// frame and the mod is invisible for that frame - the fail-toward-vanilla contract, expressed
	// as a return value.
	bool run_evaluate(ID3D11DeviceContext *immediate, Pending &&moved)
	{
		Pending entry = std::move(moved);
		if (immediate == nullptr || !config::enabled.load() || !dlss::available())
			return false;

		// Everything below runs with the game's compute state saved and its render targets
		// UNBOUND. See StateGuard for the two reasons, the second of which is that the delivery
		// copies write into resources that are bound to the output merger right now.
		StateGuard guard(immediate);

		// The feature's output size is the display size in upscale mode and the render size in DLAA.
		// ensure_feature falls back to DLAA on its own if the display size is unknown or smaller,
		// so a bad swapchain report degrades rather than upscales to nonsense.
		const uint32_t target_w = entry.upscale
			? status::display_width.load(std::memory_order_relaxed) : entry.width;
		const uint32_t target_h = entry.upscale
			? status::display_height.load(std::memory_order_relaxed) : entry.height;

		// The format we are going to copy the result INTO. In DLAA that is the game's own TAA render
		// target (R10G10B10A2_UNORM here); in upscale mode it is our own delivery texture, which is
		// created from the NGX output's format and therefore imposes nothing.
		uint32_t delivery_format = 0;
		if (!entry.upscale && entry.output)
		{
			// 🔴 RTV1 WINS WHEN THE TWO DISAGREE, AND UNDER RENODX THEY DO.
			//
			// The recon measured both TAA render targets as R10G10B10A2_UNORM, so which one this
			// format came from never mattered and it was taken from RTV0. Run 2 measured them
			// DIFFERING for the first time - RenoDX upgrades RTV1 to FP16 and leaves RTV0 alone:
			//
			//     taa:   RTV0 = 1720x720 fmt=24   (R10G10B10A2_UNORM)
			//     taa:   RTV1 = 1720x720 fmt=10   (R16G16B16A16_FLOAT)
			//
			// One format has to be chosen, because CopyResource converts nothing. ARCHITECTURE
			// §1 settles which: `i=35655` copies RTV0 into the history, and `i=35661` reads RTV1
			// into the post chain - RTV1 IS THE ONE THAT REACHES THE SCREEN. Taking RTV0's format
			// makes the copy into RTV1 a mismatched no-op, so DLSS's frame lands only in the
			// history and the player sees the game's own TAA every frame, with
			// captured == evaluated == delivered logged beside it.
			//
			// RenoDX cannot have moved that topology: it replaces 22 pixel shaders and one vertex
			// shader and NO compute shaders at all, and the post-chain consumer 0x93F69600 is a
			// compute shader. Checked against its binary rather than assumed.
			//
			// On an unmodified install both targets are fmt 24 and this picks the same number it
			// always did, so the change is inert without an HDR add-on present.
			D3D11_TEXTURE2D_DESC d = {};
			entry.output->GetDesc(&d);
			delivery_format = static_cast<uint32_t>(d.Format);

			if (entry.output2)
			{
				D3D11_TEXTURE2D_DESC d2 = {};
				entry.output2->GetDesc(&d2);
				if (d2.Format != d.Format)
				{
					delivery_format = static_cast<uint32_t>(d2.Format);
					log::once("rtv-format-split",
						"the TAA's two render targets have DIFFERENT formats - RTV0=%u, RTV1=%u. "
						"The recon measured both as %u. Delivering in RTV1's format because RTV1 is "
						"what the post chain reads and the screen shows; RTV0 feeds the history "
						"copy and will be SKIPPED, loudly, rather than written by a no-op.",
						static_cast<uint32_t>(d.Format), static_cast<uint32_t>(d2.Format),
						static_cast<uint32_t>(shaders::k_taa_colour_format_expected));
				}
			}
		}
		else if (entry.upscale && entry.upscale_src)
		{
			// In upscale mode nothing forces a format on us - the delivery texture is ours and the
			// draw that samples it takes a float4 from whatever we give it. Ask for the SOURCE's
			// format anyway: the game's post chain is R10G10B10A2_UNORM here, and letting the
			// fallback pick RGBA8 would quantise the frame to 8 bits one step before a blit that
			// is going to sample it. Matching costs nothing and cannot lose precision.
			ComPtr<ID3D11Texture2D> src_tex;
			src_tex.Attach(texture_of(entry.upscale_src.Get()));
			if (src_tex)
			{
				D3D11_TEXTURE2D_DESC d = {};
				src_tex->GetDesc(&d);
				delivery_format = static_cast<uint32_t>(d.Format);
			}
		}

		if (!dlss::ensure_feature(immediate, entry.width, entry.height, target_w, target_h, entry.hdr,
				delivery_format))
			return false;

		// The upscale colour: snapshot the FINISHED low-res frame out of the game's TAA target now,
		// on the immediate context, right before the evaluate. By this point the passthrough has run
		// and so has every post-TAA low-res pass, because this is the composite's own execute.
		//
		// The copy is the B19 fix and it is not an optimisation to remove later. NGX D3D11's network
		// reads its inputs out of band, so handing it the game's live rotating texture bakes another
		// frame's content into the result - seven rounds of a flicker hunt on the reference before
		// that was believed.
		if (entry.upscale)
		{
			if (!entry.upscale_src)
				return false;   // no blit supplied a colour source; upscale_at_blit is the only one that can

			ComPtr<ID3D11Texture2D> src_tex;
			src_tex.Attach(texture_of(entry.upscale_src.Get()));
			if (!src_tex)
				return false;

			std::lock_guard<std::mutex> lock(s_mutex);
			ComPtr<ID3D11Texture2D> &snap = s_upscale_snap[s_upscale_snap_next];
			s_upscale_snap_next = (s_upscale_snap_next + 1) % k_ring_depth;

			D3D11_TEXTURE2D_DESC src_desc = {};
			src_tex->GetDesc(&src_desc);

			bool need_new = !snap;
			if (!need_new)
			{
				D3D11_TEXTURE2D_DESC have = {};
				snap->GetDesc(&have);
				need_new = have.Width != src_desc.Width || have.Height != src_desc.Height ||
				           have.Format != src_desc.Format;
			}
			if (need_new)
			{
				D3D11_TEXTURE2D_DESC desc = src_desc;
				desc.Usage          = D3D11_USAGE_DEFAULT;
				desc.BindFlags      = D3D11_BIND_SHADER_RESOURCE;
				desc.CPUAccessFlags = 0;
				desc.MiscFlags      = 0;
				// Create before releasing: NGX tracks resources by object identity, and handing a
				// fresh allocation the address of one it just saw freed has delivered garbage on
				// the reference implementation after resolution changes.
				ComPtr<ID3D11Texture2D> created;
				if (FAILED(s_device->CreateTexture2D(&desc, nullptr, &created)))
				{
					log::once("upscale-snap-fail",
						"capture: upscale colour snapshot creation failed at %ux%u - falling back to "
						"a vanilla frame this run", src_desc.Width, src_desc.Height);
					return false;
				}
				snap = created;
				log::write("capture: upscale colour snapshot ready %ux%u format=%u",
					src_desc.Width, src_desc.Height, static_cast<uint32_t>(src_desc.Format));
			}

			immediate->CopyResource(snap.Get(), entry.upscale_src.Get());
			entry.color = snap;
		}

		if (!entry.color)
			return false;

		// Motion vectors were decoded at the draw, into this entry's own ring-slot texture, by a
		// dispatch recorded in the same command list - so by the time we are here, that list has
		// executed and the texture holds this frame's motion. Nothing to do but pick it.
		ID3D11Resource *motion = s_motion_zero.Get();
		if (entry.motion_decoded)
		{
			motion = entry.motion_decoded.Get();
			s_motion_decoded_count.fetch_add(1, std::memory_order_relaxed);
		}

		dlss::EvaluateParams params;
		params.color         = entry.color.Get();
		params.depth         = entry.depth.Get();
		params.motion        = motion;
		params.exposure      = s_exposure_one.Get();

		params.render_width  = entry.width;
		params.render_height = entry.height;
		// HISTORY DISCARD AT A SCENE CUT (dlss-modding B34; docs/ARCHITECTURE.md).
		//
		// `params.reset` was declared, documented "history discard (resolution change, cut)" and
		// wired through to NGX's InReset when this project was written - and then never assigned
		// by anything, in four sibling projects at once. So DLSS accumulated history straight
		// across every loading-screen exit and area change.
		//
		// ⚠ ON THIS GAME THE DETECTOR IS STILL INERT - Wildlands' TAA cbuffer is a different
		// layout and no per-scene constant has been identified yet, so `entry.scene_cut` is
		// always false until the churn profile names one. The plumbing is complete and correct;
		// only the two indices in interception.cpp's detect_scene_cut are missing.
		params.reset         = entry.scene_cut && config::dlss_reset_on_cut();
		if (entry.scene_cut)
			log::write("dlss: SCENE CUT at capture - InReset %s (%ux%u)",
				params.reset ? "SET" : "suppressed by DlssResetOnCut=0", entry.width, entry.height);

		params.jitter_x      = entry.jitter_x;
		params.jitter_y      = entry.jitter_y;


		ID3D11Resource *result = nullptr;
		const bool evaluated = dlss::evaluate(immediate, params, &result);

		if (!evaluated || result == nullptr)
			return false;

		s_evaluated.fetch_add(1, std::memory_order_relaxed);
		status::evaluated_total.fetch_add(1, std::memory_order_relaxed);
		log::once("first-evaluate", "dlss: first evaluate returned a result (%ux%u, jitter %.4f/%.4f)",
			entry.width, entry.height, entry.jitter_x, entry.jitter_y);

		// Upscale delivery. The result is at display resolution and must NOT go back into the game's
		// TAA target - that texture is render-res, and the composite has already been rebound to
		// sample our delivery texture instead.
		//
		// The delivery texture exists rather than binding NGX's output directly because the rebind
		// was recorded into the composite's command list frames ago and has to stay valid across
		// every NGX feature recreation. Its identity is stable; only its contents change, and they
		// change here - immediately before the list that samples it executes.
		if (entry.upscale)
		{
			std::lock_guard<std::mutex> lock(s_mutex);

			D3D11_TEXTURE2D_DESC res_desc = {};
			if (ComPtr<ID3D11Texture2D> res_tex; SUCCEEDED(result->QueryInterface(IID_PPV_ARGS(&res_tex))) && res_tex)
				res_tex->GetDesc(&res_desc);

			if (res_desc.Width == 0)
				return false;

			if (!s_delivery || s_delivery_w != res_desc.Width || s_delivery_h != res_desc.Height ||
				s_delivery_format != res_desc.Format)
			{
				D3D11_TEXTURE2D_DESC desc = res_desc;
				desc.Usage          = D3D11_USAGE_DEFAULT;
				desc.BindFlags      = D3D11_BIND_SHADER_RESOURCE;
				desc.CPUAccessFlags = 0;
				desc.MiscFlags      = 0;

				ComPtr<ID3D11Texture2D>          created;
				ComPtr<ID3D11ShaderResourceView> created_srv;
				if (FAILED(s_device->CreateTexture2D(&desc, nullptr, &created)) ||
					FAILED(s_device->CreateShaderResourceView(created.Get(), nullptr, &created_srv)))
				{
					log::once("delivery-create-fail",
						"capture: upscale delivery texture creation failed at %ux%u - the composite "
						"keeps its own low-res frame", res_desc.Width, res_desc.Height);
					return false;
				}
				s_delivery        = created;
				s_delivery_srv    = created_srv;
				s_delivery_w      = res_desc.Width;
				s_delivery_h      = res_desc.Height;
				s_delivery_format = res_desc.Format;
				log::write("capture: upscale delivery texture ready %ux%u format=%u",
					res_desc.Width, res_desc.Height, static_cast<uint32_t>(res_desc.Format));
			}

			immediate->CopyResource(s_delivery.Get(), result);
			s_delivered.fetch_add(1, std::memory_order_relaxed);
			s_upscale_delivered.fetch_add(1, std::memory_order_relaxed);
			status::delivered_total.fetch_add(1, std::memory_order_relaxed);
			status::last_delivered_frame.store(status::frames.load(std::memory_order_relaxed) + 1,
				std::memory_order_relaxed);
			log::once("first-upscale-delivery",
				"dlss: first UPSCALE delivery - %ux%u result into the display-res delivery texture",
				res_desc.Width, res_desc.Height);
			return true;
		}

		// ---- DLAA delivery: BOTH of the TAA draw's render targets ------------------------------
		//
		// The pass we are replacing ends
		//     mov o0.xyzw, r1.xyzw
		//     mov o1.xyzw, r1.xyzw
		// so its two targets receive the same value. RTV0 is copied into the history texture right
		// after the draw and RTV1 is what the post chain and the screen read. Writing one and
		// leaving the other holding the previous frame is exactly the shape of defect that produces
		// an intermittent flicker nobody can attribute, so we write both. Two full-resolution copies
		// a frame is the price of not having to be right about which one matters.
		//
		// CopyResource needs matching dimensions and a compatible format. The format match is
		// arranged upstream - dlss.cpp creates the NGX output in the colour input's own format - so
		// a mismatch here means the topology is not what the recon says.
		D3D11_TEXTURE2D_DESC out_desc = {};
		entry.output->GetDesc(&out_desc);
		if (out_desc.Width != entry.width || out_desc.Height != entry.height)
		{
			log::once("delivery-mismatch",
				"dlss: delivery skipped - output %ux%u does not match capture %ux%u",
				out_desc.Width, out_desc.Height, entry.width, entry.height);
			return false;
		}

		D3D11_TEXTURE2D_DESC dlaa_res_desc = {};
		if (ComPtr<ID3D11Texture2D> res_tex; SUCCEEDED(result->QueryInterface(IID_PPV_ARGS(&res_tex))) && res_tex)
			res_tex->GetDesc(&dlaa_res_desc);

		// 🔴 EACH TARGET IS CHECKED ON ITS OWN, because WL-013 measured them having different
		// formats. This check used to test RTV0 only and then copy into BOTH - so the RTV1 copy
		// was never checked at all, and under RenoDX it was a silent no-op into the one target
		// that reaches the screen. The failure that check exists to prevent was happening one
		// line below it. A health check belongs on every instrument in the build, not only the
		// one whose failure you happened to imagine.
		//
		// Delivering into ONE of the two is not a degraded mode. §2f wrote both because the recon
		// could not say which mattered and two copies were cheaper than being wrong; ARCHITECTURE
		// §1 later established that RTV1 feeds the screen and RTV0 feeds the history copy. When
		// they disagree, the screen is the one that must be right - and the game's own history
		// then holds the game's own TAA output, which is self-consistent, rather than a
		// half-converted frame.
		uint32_t skipped = 0;
		bool     wrote_any = false;

		const auto deliver_into = [&](ID3D11Texture2D *target, const char *which, const char *role)
		{
			if (target == nullptr)
				return;
			D3D11_TEXTURE2D_DESC d = {};
			target->GetDesc(&d);
			if (d.Format != dlaa_res_desc.Format)
			{
				++skipped;
				log::once(which,
					"dlss: %s (%s) NOT written - its format %u does not match the NGX output's %u, "
					"and CopyResource between them is a silent no-op rather than a conversion",
					which, role, static_cast<uint32_t>(d.Format),
					static_cast<uint32_t>(dlaa_res_desc.Format));
				return;
			}
			immediate->CopyResource(target, result);
			wrote_any = true;
		};

		deliver_into(entry.output.Get(),  "delivery-rtv0", "feeds the history copy");
		deliver_into(entry.output2.Get(), "delivery-rtv1", "feeds the post chain and the screen");

		// Nothing written at all is the original always-on failure and still ends the delivery:
		// the player would get the game's own frame every time with every counter reading perfect.
		if (!wrote_any)
		{
			log::once("delivery-format",
				"dlss: delivery skipped - the NGX output's format %u matched NEITHER render target. "
				"DLSS will do nothing until this is fixed.",
				static_cast<uint32_t>(dlaa_res_desc.Format));
			return false;
		}
		if (skipped != 0)
			status::delivery_partial.store(true, std::memory_order_relaxed);

		s_delivered.fetch_add(1, std::memory_order_relaxed);
		status::delivered_total.fetch_add(1, std::memory_order_relaxed);
		status::last_delivered_frame.store(status::frames.load(std::memory_order_relaxed) + 1,
			std::memory_order_relaxed);
		log::once("first-delivery",
			"dlss: first delivery into the game's TAA targets (%ux%u, %s render target%s)",
			out_desc.Width, out_desc.Height, entry.output2 ? "both" : "one", entry.output2 ? "s" : "");
		return true;
	}

	void on_present()
	{
		std::lock_guard<std::mutex> lock(s_mutex);
		for (auto it = s_pending.begin(); it != s_pending.end();)
		{
			if (++(it->presents_survived) > k_max_presents)
			{
				it = s_pending.erase(it);
				s_dropped_aged.fetch_add(1, std::memory_order_relaxed);
			}
			else
			{
				++it;
			}
		}
	}

	Stats stats_snapshot_and_reset()
	{
		Stats out = {};
		out.captured        = s_captured.exchange(0, std::memory_order_relaxed);
		out.evaluated       = s_evaluated.exchange(0, std::memory_order_relaxed);
		out.delivered       = s_delivered.exchange(0, std::memory_order_relaxed);
		out.dropped_aged    = s_dropped_aged.exchange(0, std::memory_order_relaxed);
		out.dropped_full    = s_dropped_full.exchange(0, std::memory_order_relaxed);
		out.jitter_fallback = s_jitter_fallback.exchange(0, std::memory_order_relaxed);
		out.motion_dispatched = s_motion_dispatched.exchange(0, std::memory_order_relaxed);
		out.motion_decoded  = s_motion_decoded_count.exchange(0, std::memory_order_relaxed);
		out.comp_scene_known   = s_comp_scene_known.exchange(0, std::memory_order_relaxed);
		out.comp_scene_unknown = s_comp_scene_unknown.exchange(0, std::memory_order_relaxed);
		out.comp_rt_larger     = s_comp_rt_larger.exchange(0, std::memory_order_relaxed);
		out.upscale_delivered  = s_upscale_delivered.exchange(0, std::memory_order_relaxed);
		out.blit_seen           = s_blit_seen.exchange(0, std::memory_order_relaxed);
		out.blit_matched        = s_blit_matched.exchange(0, std::memory_order_relaxed);
		out.blit_redirected     = s_blit_redirected.exchange(0, std::memory_order_relaxed);
		out.upscale_eval_ok     = s_upscale_eval_ok.exchange(0, std::memory_order_relaxed);
		out.upscale_eval_failed = s_upscale_eval_failed.exchange(0, std::memory_order_relaxed);
		out.upscale_no_entry    = s_upscale_no_entry.exchange(0, std::memory_order_relaxed);
		{
			std::lock_guard<std::mutex> lock(s_mutex);
			out.pending_now = static_cast<uint32_t>(s_pending.size());
		}
		return out;
	}
}
