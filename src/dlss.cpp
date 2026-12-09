#include "dlss.h"

#include "config.h"
#include "log.h"
#include "paths.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#include <d3d11.h>
#include <wrl/client.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>

#include "shaders/exposure_cs.h"
#include "shaders/rcas_cs.h"
#include "vignette.h"

namespace dlssdx11::dlss
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		// A project ID is required by NGX and identifies this application to NVIDIA's telemetry and
		// to the driver's per-app DLSS overrides. Ours, not borrowed from any other mod.
		constexpr const char *k_project_id = "b7c1e0d4-3f52-4a86-9c17-8ad2e6f04b31";

		// ---- evaluate timing ----------------------------------------------------------------
		//
		// Accumulated in raw QPC ticks and converted only at report time: the conversion is a
		// division, and doing it per frame would put a floating-point op inside the thing being
		// timed for no reason.
		std::atomic<uint64_t> s_eval_ticks   { 0 };
		std::atomic<uint64_t> s_eval_worst   { 0 };
		std::atomic<uint32_t> s_eval_calls   { 0 };

		int64_t qpc_frequency()
		{
			static const int64_t freq = [] {
				LARGE_INTEGER f;
				QueryPerformanceFrequency(&f);
				return f.QuadPart != 0 ? f.QuadPart : 1;
			}();
			return freq;
		}

		struct Runtime
		{
			ComPtr<ID3D11Device>    device;
			ComPtr<ID3D11Texture2D> output;

			// The optional RCAS sharpen pass. Scratch target, because RCAS reads a 5-tap cross and
			// so cannot run in place. Allocated only when the slider is first moved off zero, and
			// only for UNORM outputs - see the colour-space note in rcas.hlsl.
			ComPtr<ID3D11ComputeShader>        sharpen_cs;
			ComPtr<ID3D11Texture2D>            sharpen_target;
			ComPtr<ID3D11UnorderedAccessView>  sharpen_uav;
			ComPtr<ID3D11ShaderResourceView>   output_srv;
			ComPtr<ID3D11Buffer>               sharpen_cb;
			float                              sharpen_cb_value = -1.0f;
			float                              sharpen_cb_paper_white = -1.0f;
			bool                               sharpen_failed   = false;

			// WL-021 adaptive exposure (shaders/exposure.hlsl). `adaptive` = the live feature was created with
			// IsHDR over display-referred colour and wants a measured exposure each frame. A ring of 1x1
			// textures, because NGX D3D11 may read an input after the call returns (B19): each frame writes the
			// next one and reads the previous one for the easing. Views over the colour snapshots are cached by
			// texture, holding a reference so an address cannot be recycled under a cached view.
			static constexpr uint32_t          k_exposure_ring = 4;
			bool                               adaptive        = false;
			bool                               exposure_failed = false;
			uint32_t                           exposure_next   = 0;
			uint64_t                           exposure_runs   = 0;
			ComPtr<ID3D11ComputeShader>        exposure_cs;
			ComPtr<ID3D11Buffer>               exposure_cb;
			ComPtr<ID3D11Texture2D>            exposure[k_exposure_ring];
			ComPtr<ID3D11ShaderResourceView>   exposure_srv[k_exposure_ring];
			ComPtr<ID3D11UnorderedAccessView>  exposure_uav[k_exposure_ring];
			ComPtr<ID3D11Texture2D>            exposure_src[k_exposure_ring];
			ComPtr<ID3D11ShaderResourceView>   exposure_src_srv[k_exposure_ring];
			uint32_t                           exposure_src_next = 0;
			NVSDK_NGX_Parameter    *parameters = nullptr;
			NVSDK_NGX_Handle       *feature    = nullptr;

			uint32_t    width       = 0;   // RENDER resolution - what NGX reconstructs FROM
			uint32_t    height      = 0;
			uint32_t    out_width   = 0;   // DISPLAY resolution - what it reconstructs TO
			uint32_t    out_height  = 0;
			int         preset      = -1;
			int         flags       = 0;
			DXGI_FORMAT out_format  = DXGI_FORMAT_UNKNOWN;

			bool needs_reset  = false;  // set when a feature is created; consumed by the next evaluate
			// -1 so the FIRST evaluate always logs the transform in force, rather than only ever
			// naming it when somebody changes it. A run whose log does not state which convention
			// produced its picture cannot be read afterwards.
			int  jitter_transform = -1;
			bool jitter_scale_fix = false, jitter_scale_fix_known = false;   // WL-023: a live change resets history
			bool mover_mv_fix = false, mover_mv_fix_known = false;
			bool initialised  = false;
			bool init_failed  = false;
			bool create_failed = false;
			bool eval_failed  = false;
			bool supported    = false;

			char status[192] = "not initialised";
		};

		Runtime s_ngx;

		const char *result_text(NVSDK_NGX_Result result)
		{
			switch (result)
			{
			case NVSDK_NGX_Result_Success:                        return "Success";
			case NVSDK_NGX_Result_FAIL_FeatureNotSupported:       return "FeatureNotSupported";
			case NVSDK_NGX_Result_FAIL_PlatformError:             return "PlatformError";
			case NVSDK_NGX_Result_FAIL_FeatureAlreadyExists:      return "FeatureAlreadyExists";
			case NVSDK_NGX_Result_FAIL_FeatureNotFound:           return "FeatureNotFound";
			case NVSDK_NGX_Result_FAIL_InvalidParameter:          return "InvalidParameter";
			case NVSDK_NGX_Result_FAIL_ScratchBufferTooSmall:     return "ScratchBufferTooSmall";
			case NVSDK_NGX_Result_FAIL_NotInitialized:            return "NotInitialized";
			case NVSDK_NGX_Result_FAIL_UnsupportedInputFormat:    return "UnsupportedInputFormat";
			case NVSDK_NGX_Result_FAIL_RWFlagMissing:             return "RWFlagMissing";
			case NVSDK_NGX_Result_FAIL_MissingInput:              return "MissingInput";
			case NVSDK_NGX_Result_FAIL_UnableToInitializeFeature: return "UnableToInitializeFeature";
			case NVSDK_NGX_Result_FAIL_OutOfDate:                 return "OutOfDate";
			case NVSDK_NGX_Result_FAIL_OutOfGPUMemory:            return "OutOfGPUMemory";
			case NVSDK_NGX_Result_FAIL_UnsupportedFormat:         return "UnsupportedFormat";
			case NVSDK_NGX_Result_FAIL_UnableToWriteToAppDataPath:return "UnableToWriteToAppDataPath";
			case NVSDK_NGX_Result_FAIL_UnsupportedParameter:      return "UnsupportedParameter";
			case NVSDK_NGX_Result_FAIL_Denied:                    return "Denied";
			case NVSDK_NGX_Result_FAIL_NotImplemented:            return "NotImplemented";
			default:                                              return "Unknown";
			}
		}

		// Deliberately does NOT drop s_ngx.output: ensure_feature must create the replacement before
		// the old one is released (see the comment at the CreateTexture2D call), so the old texture
		// has to stay alive across this. shutdown() drops it explicitly.
		void release_feature()
		{
			if (s_ngx.feature != nullptr)
			{
				NVSDK_NGX_D3D11_ReleaseFeature(s_ngx.feature);
				s_ngx.feature = nullptr;
			}
			// The sharpen scratch and the output's SRV are sized to the output, so they go with it.
			// The compiled shader is not - it survives every resolution change.
			s_ngx.output_srv.Reset();
			s_ngx.sharpen_target.Reset();
			s_ngx.sharpen_uav.Reset();

			s_ngx.width         = 0;
			s_ngx.height        = 0;
			s_ngx.out_width     = 0;
			s_ngx.out_height    = 0;
			s_ngx.preset        = -1;
			s_ngx.flags         = 0;
			s_ngx.out_format    = DXGI_FORMAT_UNKNOWN;
			s_ngx.create_failed = false;
			s_ngx.eval_failed   = false;
		}

		// Is this a fixed-point [0,1] format? RCAS's peak term assumes it (rcas.hlsl); on an FP16
		// HDR output the maths is simply wrong, so the pass is skipped rather than guessed at.
		bool is_unorm(DXGI_FORMAT format)
		{
			switch (format)
			{
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			case DXGI_FORMAT_R10G10B10A2_UNORM:
				return true;
			default:
				return false;
			}
		}

		// Sharpen `s_ngx.output` in place-ish: RCAS reads a 5-tap cross so it cannot run in place,
		// and the result is left in the scratch target, which the caller then delivers instead.
		// Returns the texture to deliver - the untouched output if anything at all is not ready.
		//
		// The caller has already saved and restored the compute stage around the whole evaluate
		// (capture.cpp), so this borrows that and only has to unbind its own views afterwards so
		// nothing is still bound when the delivery copy reads them.
		ID3D11Resource *apply_sharpen(ID3D11DeviceContext *immediate, float sharpness)
		{
			ID3D11Resource *unsharpened = s_ngx.output.Get();

			// The vignette fix (src/vignette.h): the game's vignette, taken out of DLSS's input at the tonemap,
			// goes back on here, before RCAS, which then sharpens the re-vignetted image. The view over the
			// output is made here rather than borrowed from RCAS's block: at Sharpness 0 that block never runs.
			ID3D11ShaderResourceView *post_src = nullptr;
			if (s_ngx.output && !s_ngx.output_srv &&
				FAILED(s_ngx.device->CreateShaderResourceView(s_ngx.output.Get(), nullptr, s_ngx.output_srv.ReleaseAndGetAddressOf())))
				s_ngx.output_srv.Reset();
			{
				ID3D11ShaderResourceView *vig_srv = nullptr;
				if (ID3D11Resource *v = vignette::apply(s_ngx.device.Get(), immediate, s_ngx.output.Get(),
					s_ngx.output_srv.Get(), &vig_srv))
				{
					unsharpened = v;
					post_src = vig_srv;
				}
			}

			if (sharpness <= 0.0f || s_ngx.sharpen_failed || !s_ngx.output)
				return unsharpened;

			// HDR: hand the shader paper white and it does an encode/decode round-trip so RCAS's
			// [0,1] peak assumption holds. 0 means UNORM, and the shader skips the round-trip.
			//
			// 2.5 is 200-nit paper white in scRGB, where 1.0 = 80 nits. A constant rather than a
			// setting: the game owns its own HDR calibration, this only has to put the sharpener in
			// roughly the right decade so the lobe limiter reasons about display-referred contrast.
			// If it ever needs to be exact it should come from the game's paper-white slider, not
			// from a new control of ours.
			const float paper_white = is_unorm(s_ngx.out_format) ? 0.0f : 2.5f;

			if (!s_ngx.sharpen_cs)
			{
				if (FAILED(s_ngx.device->CreateComputeShader(g_rcas_cs, sizeof(g_rcas_cs), nullptr,
					&s_ngx.sharpen_cs)))
				{
					s_ngx.sharpen_failed = true;
					log::warn("dlss: RCAS shader creation failed - sharpening disabled for this session");
					return unsharpened;
				}
				log::write("dlss: RCAS sharpen shader ready");
			}

			if (!s_ngx.sharpen_target || !s_ngx.sharpen_uav || !s_ngx.output_srv)
			{
				D3D11_TEXTURE2D_DESC desc = {};
				s_ngx.output->GetDesc(&desc);
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				desc.Usage     = D3D11_USAGE_DEFAULT;

				ComPtr<ID3D11Texture2D>           target;
				ComPtr<ID3D11UnorderedAccessView> uav;
				ComPtr<ID3D11ShaderResourceView>  srv;
				if (FAILED(s_ngx.device->CreateTexture2D(&desc, nullptr, &target)) ||
					FAILED(s_ngx.device->CreateUnorderedAccessView(target.Get(), nullptr, &uav)) ||
					FAILED(s_ngx.device->CreateShaderResourceView(s_ngx.output.Get(), nullptr, &srv)))
				{
					s_ngx.sharpen_failed = true;
					log::warn("dlss: RCAS scratch target creation failed at %ux%u - sharpening disabled",
						desc.Width, desc.Height);
					return unsharpened;
				}
				s_ngx.sharpen_target = target;
				s_ngx.sharpen_uav    = uav;
				s_ngx.output_srv     = srv;
				log::write("dlss: RCAS scratch ready %ux%u format=%u",
					desc.Width, desc.Height, static_cast<uint32_t>(desc.Format));
			}

			// The constant buffer is rebuilt only when the slider actually moves, not per frame.
			if (!s_ngx.sharpen_cb || s_ngx.sharpen_cb_value != sharpness ||
				s_ngx.sharpen_cb_paper_white != paper_white)
			{
				const float params[4] = { sharpness, paper_white, 0.0f, 0.0f };
				D3D11_BUFFER_DESC bd = {};
				bd.ByteWidth = sizeof(params);
				bd.Usage     = D3D11_USAGE_IMMUTABLE;
				bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
				D3D11_SUBRESOURCE_DATA init = {};
				init.pSysMem = params;

				ComPtr<ID3D11Buffer> cb;
				if (FAILED(s_ngx.device->CreateBuffer(&bd, &init, &cb)))
				{
					s_ngx.sharpen_failed = true;
					log::warn("dlss: RCAS constant buffer creation failed - sharpening disabled");
					return unsharpened;
				}
				s_ngx.sharpen_cb       = cb;
				s_ngx.sharpen_cb_value = sharpness;
				s_ngx.sharpen_cb_paper_white = paper_white;
				log::write("dlss: RCAS strength -> %.0f%%%s", static_cast<double>(sharpness * 100.0f),
					paper_white > 0.0f ? " (HDR, paper white 2.5)" : "");
			}

			D3D11_TEXTURE2D_DESC desc = {};
			s_ngx.output->GetDesc(&desc);

			ID3D11ShaderResourceView  *srv = post_src ? post_src : s_ngx.output_srv.Get();
			ID3D11UnorderedAccessView *uav = s_ngx.sharpen_uav.Get();
			ID3D11Buffer              *cb  = s_ngx.sharpen_cb.Get();

			immediate->CSSetShader(s_ngx.sharpen_cs.Get(), nullptr, 0);
			immediate->CSSetShaderResources(0, 1, &srv);
			immediate->CSSetConstantBuffers(0, 1, &cb);
			immediate->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			immediate->Dispatch((desc.Width + 7) / 8, (desc.Height + 7) / 8, 1);

			// Unbind ours: the caller is about to CopyResource out of the scratch, and reading a
			// resource still bound as a UAV is a hazard rather than an untidiness.
			ID3D11ShaderResourceView  *null_srv = nullptr;
			ID3D11UnorderedAccessView *null_uav = nullptr;
			immediate->CSSetShaderResources(0, 1, &null_srv);
			immediate->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);

			return s_ngx.sharpen_target.Get();
		}

		// WL-021: the exposure NGX reads this frame, measured on the GPU from `color` (no readback). Returns
		// `fallback` (the constant 1.0) when the feature is not adaptive or anything failed to build - an IsHDR
		// feature at exposure 1.0 still measured better than the old LDR path, so failing here is not vanilla
		// but it is not broken either. The caller saves and restores the compute stage around the evaluate.
		ID3D11Resource *adaptive_exposure(ID3D11DeviceContext *immediate, ID3D11Resource *color,
			ID3D11Resource *fallback, bool reset)
		{
			if (!s_ngx.adaptive || s_ngx.exposure_failed || color == nullptr || !s_ngx.device)
				return fallback;

			auto fail = [&](const char *what) -> ID3D11Resource * {
				s_ngx.exposure_failed = true;
				log::warn("dlss: adaptive exposure: %s - DLSS runs at exposure 1.0 this session", what);
				return fallback;
			};

			if (!s_ngx.exposure_cs)
			{
				D3D11_BUFFER_DESC bd = {};
				bd.ByteWidth = 48; bd.Usage = D3D11_USAGE_DYNAMIC; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
				bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
				if (FAILED(s_ngx.device->CreateComputeShader(g_exposure_cs, sizeof(g_exposure_cs), nullptr,
						&s_ngx.exposure_cs)) ||
					FAILED(s_ngx.device->CreateBuffer(&bd, nullptr, &s_ngx.exposure_cb)))
					return fail("shader creation failed");

				const float one = 1.0f;
				D3D11_TEXTURE2D_DESC d = {};
				d.Width = d.Height = 1; d.MipLevels = d.ArraySize = 1; d.Format = DXGI_FORMAT_R32_FLOAT;
				d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
				d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				D3D11_SUBRESOURCE_DATA init = { &one, sizeof(float), 0 };
				for (uint32_t i = 0; i < Runtime::k_exposure_ring; ++i)
					if (FAILED(s_ngx.device->CreateTexture2D(&d, &init, &s_ngx.exposure[i])) ||
						FAILED(s_ngx.device->CreateShaderResourceView(s_ngx.exposure[i].Get(), nullptr, &s_ngx.exposure_srv[i])) ||
						FAILED(s_ngx.device->CreateUnorderedAccessView(s_ngx.exposure[i].Get(), nullptr, &s_ngx.exposure_uav[i])))
						return fail("texture creation failed");
				log::write("dlss: adaptive exposure ready (target 1.0, range 1-32, ring %u)", Runtime::k_exposure_ring);
			}

			ComPtr<ID3D11Texture2D> color_tex;
			if (FAILED(color->QueryInterface(IID_PPV_ARGS(&color_tex))) || !color_tex)
				return fallback;
			D3D11_TEXTURE2D_DESC cd = {};
			color_tex->GetDesc(&cd);
			if ((cd.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0)
				return fallback;

			ID3D11ShaderResourceView *color_srv = nullptr;
			for (uint32_t i = 0; i < Runtime::k_exposure_ring; ++i)
				if (s_ngx.exposure_src[i].Get() == color_tex.Get())
					color_srv = s_ngx.exposure_src_srv[i].Get();
			if (color_srv == nullptr)
			{
				const uint32_t slot = s_ngx.exposure_src_next;
				ComPtr<ID3D11ShaderResourceView> srv;
				if (FAILED(s_ngx.device->CreateShaderResourceView(color_tex.Get(), nullptr, &srv)))
					return fail("colour view creation failed");
				s_ngx.exposure_src[slot]     = color_tex;
				s_ngx.exposure_src_srv[slot] = srv;
				s_ngx.exposure_src_next      = (slot + 1) % Runtime::k_exposure_ring;
				color_srv = srv.Get();
			}

			// WL-024: + the highlight cap - the brightest 2% of the samples may reach 1.0 and no further (shader comment).
			struct Params { uint32_t w, h, reset, pad; float target, lo, hi, blend; float cap, frac, pad1, pad2; };
			const Params prm = { cd.Width, cd.Height, reset ? 1u : 0u, 0u, 1.0f, 1.0f, 32.0f, 0.1f,
				config::exposure_cap.load(std::memory_order_relaxed) ? 1.0f : 0.0f, 0.02f, 0.0f, 0.0f };
			D3D11_MAPPED_SUBRESOURCE m = {};
			if (FAILED(immediate->Map(s_ngx.exposure_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
				return fallback;
			std::memcpy(m.pData, &prm, sizeof(prm));
			immediate->Unmap(s_ngx.exposure_cb.Get(), 0);

			const uint32_t cur  = s_ngx.exposure_next;
			const uint32_t prev = (cur + Runtime::k_exposure_ring - 1) % Runtime::k_exposure_ring;
			s_ngx.exposure_next = (cur + 1) % Runtime::k_exposure_ring;

			ID3D11ShaderResourceView  *srvs[2] = { color_srv, s_ngx.exposure_srv[prev].Get() };
			ID3D11UnorderedAccessView *uav     = s_ngx.exposure_uav[cur].Get();
			ID3D11Buffer              *cb      = s_ngx.exposure_cb.Get();
			immediate->CSSetShader(s_ngx.exposure_cs.Get(), nullptr, 0);
			immediate->CSSetConstantBuffers(0, 1, &cb);
			immediate->CSSetShaderResources(0, 2, srvs);
			immediate->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			immediate->Dispatch(1, 1, 1);
			ID3D11ShaderResourceView *ns[2] = {}; ID3D11UnorderedAccessView *nu = nullptr; ID3D11Buffer *nb = nullptr;
			immediate->CSSetShaderResources(0, 2, ns);
			immediate->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
			immediate->CSSetConstantBuffers(0, 1, &nb);

			if (s_ngx.exposure_runs++ == 0)
				log::write("dlss: adaptive exposure - first measurement (%ux%u format %u)", cd.Width, cd.Height,
					static_cast<uint32_t>(cd.Format));
			return s_ngx.exposure[cur].Get();
		}
	}

	bool available()
	{
		return s_ngx.initialised && s_ngx.supported;
	}

	const char *status_text()
	{
		return s_ngx.status;
	}

	bool initialise(ID3D11Device *device)
	{
		if (s_ngx.initialised) return true;
		if (s_ngx.init_failed) return false;
		if (device == nullptr) return false;

		// NGX looks for nvngx_dlss.dll here. Next to the exe is where we deploy it.
		const std::wstring directory = paths::game_dir();
		wchar_t *paths_list[] = { const_cast<wchar_t *>(directory.c_str()) };
		NVSDK_NGX_FeatureCommonInfo common = {};
		common.PathListInfo.Path   = paths_list;
		common.PathListInfo.Length = 1;

		const NVSDK_NGX_Result init = NVSDK_NGX_D3D11_Init_with_ProjectID(
			k_project_id, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0",
			directory.c_str(), device, &common, NVSDK_NGX_Version_API);

		if (NVSDK_NGX_FAILED(init))
		{
			s_ngx.init_failed = true;
			std::snprintf(s_ngx.status, sizeof(s_ngx.status), "NGX init failed: %s (0x%08X)",
				result_text(init), static_cast<uint32_t>(init));
			log::warn("dlss: %s", s_ngx.status);
			log::warn("dlss: is nvngx_dlss.dll present next to GRW.exe?");
			return false;
		}

		const NVSDK_NGX_Result params = NVSDK_NGX_D3D11_GetCapabilityParameters(&s_ngx.parameters);
		if (NVSDK_NGX_FAILED(params) || s_ngx.parameters == nullptr)
		{
			s_ngx.init_failed = true;
			std::snprintf(s_ngx.status, sizeof(s_ngx.status), "NGX parameters failed: %s",
				result_text(params));
			log::warn("dlss: %s", s_ngx.status);
			NVSDK_NGX_D3D11_Shutdown1(device);
			return false;
		}

		// Ask NGX whether DLSS is actually usable here rather than assuming an NVIDIA vendor ID is
		// enough - an old driver or a GPU without the hardware both report a vendor match.
		int supported = 0;
		s_ngx.parameters->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &supported);
		s_ngx.supported = (supported != 0);

		if (!s_ngx.supported)
		{
			int needs_update = 0;
			s_ngx.parameters->Get(NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needs_update);
			std::snprintf(s_ngx.status, sizeof(s_ngx.status),
				"DLSS not available on this system%s", needs_update ? " - driver needs updating" : "");
			log::warn("dlss: %s", s_ngx.status);
		}
		else
		{
			std::snprintf(s_ngx.status, sizeof(s_ngx.status), "NGX ready");
		}

		s_ngx.device      = device;
		s_ngx.initialised = true;
		log::write("dlss: NGX initialised, SuperSampling_Available=%d, feature path=%ls",
			supported, directory.c_str());
		return true;
	}

	void shutdown()
	{
		release_feature();
		s_ngx.output.Reset();

		// The RCAS pass's own objects. release_feature() drops the ones sized to the output; these
		// three are not, so they used to outlive the device that created them. Harmless while a
		// session has one device - and a cross-device use the moment a game recreates its own, which
		// is a legal thing for a game to do. Dropped here, where the device reference is dropped.
		s_ngx.sharpen_cs.Reset();
		s_ngx.sharpen_cb.Reset();
		s_ngx.sharpen_cb_value       = -1.0f;
		s_ngx.sharpen_cb_paper_white = -1.0f;
		s_ngx.sharpen_failed         = false;

		// WL-021's exposure objects, for the same reason: they belong to the device dropped below.
		s_ngx.exposure_cs.Reset();
		s_ngx.exposure_cb.Reset();
		for (uint32_t i = 0; i < Runtime::k_exposure_ring; ++i)
		{
			s_ngx.exposure[i].Reset(); s_ngx.exposure_srv[i].Reset(); s_ngx.exposure_uav[i].Reset();
			s_ngx.exposure_src[i].Reset(); s_ngx.exposure_src_srv[i].Reset();
		}
		s_ngx.exposure_failed = false;
		s_ngx.exposure_runs   = 0;

		if (s_ngx.parameters != nullptr)
		{
			NVSDK_NGX_D3D11_DestroyParameters(s_ngx.parameters);
			s_ngx.parameters = nullptr;
		}
		if (s_ngx.initialised && s_ngx.device)
			NVSDK_NGX_D3D11_Shutdown1(s_ngx.device.Get());

		s_ngx.device.Reset();
		s_ngx.initialised = false;
		s_ngx.init_failed = false;
		s_ngx.supported   = false;
		std::snprintf(s_ngx.status, sizeof(s_ngx.status), "shut down");
	}

	// Which quality level NGX is told about. It does NOT set the resolutions - InWidth and
	// InTargetWidth do that, and they are passed explicitly - but it selects which of the six preset
	// hints the runtime consults, so it has to roughly match the ratio or the preset the user chose
	// is read out of the wrong slot. We set all six to the same value anyway, which makes this
	// belt-and-braces; it is still worth getting right, because "all six" is a defence against a
	// mistake here rather than a licence to make one.
	NVSDK_NGX_PerfQuality_Value quality_for(uint32_t render, uint32_t display)
	{
		if (display == 0)
			return NVSDK_NGX_PerfQuality_Value_DLAA;
		const float ratio = static_cast<float>(render) / static_cast<float>(display);
		if (ratio >= 0.99f) return NVSDK_NGX_PerfQuality_Value_DLAA;
		if (ratio >= 0.63f) return NVSDK_NGX_PerfQuality_Value_MaxQuality;      // 0.667
		if (ratio >= 0.54f) return NVSDK_NGX_PerfQuality_Value_Balanced;        // 0.58
		if (ratio >= 0.42f) return NVSDK_NGX_PerfQuality_Value_MaxPerf;         // 0.5
		return NVSDK_NGX_PerfQuality_Value_UltraPerformance;                    // 0.333
	}

	ID3D11Resource *output_texture() { return s_ngx.output.Get(); }
	uint32_t        output_width()   { return s_ngx.out_width; }
	uint32_t        output_height()  { return s_ngx.out_height; }

	bool ensure_feature(ID3D11DeviceContext *immediate, uint32_t render_width, uint32_t render_height,
		uint32_t out_width, uint32_t out_height, bool hdr, uint32_t delivery_format)
	{
		if (!available() || immediate == nullptr || render_width == 0 || render_height == 0)
			return false;

		// A caller that does not know the display size gets DLAA rather than a guess. Upscaling to
		// the wrong target is worse than not upscaling.
		if (out_width == 0 || out_height == 0 || out_width < render_width || out_height < render_height)
		{
			out_width  = render_width;
			out_height = render_height;
		}

		const int preset = config::preset.load();

		// MVLowRes says the motion vectors are at RENDER resolution, which is what our compose pass
		// produces in both modes - it runs over the game's own render-res motion texture and writes
		// a render-res result. Correct for DLAA and still correct when the two resolutions diverge;
		// it is exactly the case the flag exists for.
		int flags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
		if (hdr)
			flags |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;

		// ---- WL-021: adaptive exposure (ARCHITECTURE §9) -----------------------------------------
		//
		// The colour is display-referred (`hdr` false: post-tonemap, gamma-encoded). In LDR mode DLSS takes
		// those values as they are, and at night most of the frame sits in the bottom few percent of the range
		// where preset K trusts its history - the light a vehicle carries over the road smears behind it. Created
		// with IsHDR instead, the same values are scaled by the exposure we measure from each frame
		// (adaptive_exposure above) before the network sees them; its output comes back in the input's encoding,
		// so nothing downstream changes. Not for L and M (measured slightly worse), and never for a linear HDR
		// chain (RenoDX), which keeps exactly what it shipped with.
		const bool adaptive = !hdr && config::adaptive_exposure.load(std::memory_order_relaxed) &&
			config::adaptive_exposure_applies(preset);
		if (adaptive)
			flags |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;

		// ---- DepthInverted: SET, and this is the opposite of both sibling projects --------------
		//
		// Origins and Odyssey feed their TAA's own depth input, which on those games is a LINEAR
		// VIEW-SPACE R32_FLOAT written by a separate linearise pass, larger = farther - so neither
		// sets this flag. Wildlands binds the actual depth-stencil buffer (R32G8X24_TYPELESS viewed
		// as R32_FLOAT_X8X24_TYPELESS) and it is REVERSED-Z: near = 1, far = 0.
		//
		// Two independent things in the game's own TAA say so (recon/shader_B7909055.asm):
		//   1. `lt r0.y, r4.z, l(0.005000)` selects "this is far away, reproject it from depth
		//      instead of reading a velocity". A 0.005 threshold only means "far" on a reversed-Z
		//      buffer; on a conventional one it would select the first half-percent of the frustum
		//      and the branch would be dead code.
		//   2. the pass normalises its neighbourhood depth comparisons with `div 1.0 / depth`,
		//      which is proportional to linear view depth only under reversed-Z.
		// And the reprojection matrix consumes that value directly as a clip-space Z, which is what
		// a device-depth buffer is and a linearised one is not.
		flags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;

		// NOT AutoExposure: TAA runs after the game's tonemapping. NGX's own auto-exposure targets linear light
		// and measured worse than LDR in daylight on these display values; ours (target 1.0 on the display mean)
		// was best or tied at every light level offline (WL-021).
		// NOT DoSharpening: removed by NVIDIA, does nothing - our RCAS pass handles it (§9a).

		// ---- THE OUTPUT FORMAT IS THE DELIVERY TARGET'S, NOT A CONSTANT ------------------------
		//
		// Both Assassin's Creed titles resolve TAA into R8G8B8A8_UNORM, so their port could hard-
		// code `hdr ? FP16 : RGBA8` here and the delivery CopyResource always matched. WILDLANDS
		// RESOLVES INTO R10G10B10A2_UNORM. CopyResource between R8G8B8A8 and R10G10B10A2 is not a
		// conversion and not an error - it is a NO-OP with a debug-layer message nobody sees. The
		// carried-across constant would have produced a mod that ran perfectly, logged
		// captured == evaluated == delivered, and put nothing whatsoever on screen.
		//
		// So the caller passes the format it is going to copy into, and we create the output in it.
		DXGI_FORMAT want_format = delivery_format != 0
			? static_cast<DXGI_FORMAT>(delivery_format)
			: (hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM);

		// NGX writes its result through a UAV, and typed UAV store is only guaranteed for a short
		// list of formats - R10G10B10A2_UNORM is in D3D11.3's ADDITIONAL set, not the required one.
		// Every RTX card supports it and DLSS requires an RTX card, so this is expected to pass; it
		// exists so a machine where it does not gets a log line naming the reason instead of a black
		// screen, and falls back to a format the delivery path will visibly refuse.
		{
			UINT support = 0;
			if (SUCCEEDED(s_ngx.device->CheckFormatSupport(want_format, &support)) &&
				(support & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW) == 0)
			{
				log::warn("dlss: format %u cannot be a typed UAV on this device - DLSS cannot write "
				          "into it. Falling back to %s; delivery will refuse the format mismatch.",
					static_cast<uint32_t>(want_format), hdr ? "FP16" : "RGBA8");
				want_format = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
			}
		}

		// The format joins the reuse key. Without it, a delivery target whose format changed under
		// us would keep an output texture that can no longer be copied from, and the symptom would
		// be DLSS silently doing nothing from that moment on.
		if (s_ngx.feature != nullptr && s_ngx.width == render_width && s_ngx.height == render_height &&
			s_ngx.out_width == out_width && s_ngx.out_height == out_height &&
			s_ngx.preset == preset && s_ngx.flags == flags && s_ngx.out_format == want_format)
			return true;

		release_feature();
		if (s_ngx.create_failed)
			return false;

		// The output texture is at DISPLAY resolution. Everything downstream - the RCAS scratch,
		// the output SRV, the delivery copy - inherits its size from this desc, so there is exactly
		// one place that decides how big the result is.
		D3D11_TEXTURE2D_DESC desc = {};
		desc.Width      = out_width;
		desc.Height     = out_height;
		desc.MipLevels  = 1;
		desc.ArraySize  = 1;
		desc.Format     = want_format;
		desc.SampleDesc.Count = 1;
		desc.Usage      = D3D11_USAGE_DEFAULT;
		desc.BindFlags  = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		// CREATE THE REPLACEMENT BEFORE RELEASING THE OLD ONE. This is the rule for every texture
		// handed to NGX, and it is not style. NGX's out-of-band D3D11 output path tracks resources
		// by object identity; release-then-create invites the runtime to hand the replacement the
		// pointer it just freed, and a stale identity on a fresh resource intermittently delivered
		// garbage after resolution and SDR<->HDR changes on the reference implementation. Creating
		// first guarantees a distinct object.
		ComPtr<ID3D11Texture2D> new_output;
		if (FAILED(s_ngx.device->CreateTexture2D(&desc, nullptr, &new_output)) || !new_output)
		{
			s_ngx.create_failed = true;
			log::warn("dlss: output texture creation failed at %ux%u", out_width, out_height);
			return false;
		}
		s_ngx.output     = new_output;
		s_ngx.out_format = desc.Format;

		// The preset is set on every quality level: which one NGX consults depends on the perf
		// value, and setting only DLAA left the selector silently dead on the previous project.
		for (const auto key : {
				NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,
				NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
				NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,
				NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
				NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance,
				NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality })
			NVSDK_NGX_Parameter_SetI(s_ngx.parameters, key, preset);

		NVSDK_NGX_DLSS_Create_Params create = {};
		create.Feature.InWidth            = render_width;
		create.Feature.InHeight           = render_height;
		create.Feature.InTargetWidth      = out_width;
		create.Feature.InTargetHeight     = out_height;
		create.Feature.InPerfQualityValue = quality_for(render_width, out_width);
		create.InFeatureCreateFlags       = flags;
		create.InEnableOutputSubrects     = false;

		const NVSDK_NGX_Result result =
			NGX_D3D11_CREATE_DLSS_EXT(immediate, &s_ngx.feature, s_ngx.parameters, &create);

		if (NVSDK_NGX_FAILED(result) || s_ngx.feature == nullptr)
		{
			s_ngx.create_failed = true;
			s_ngx.output.Reset();
			std::snprintf(s_ngx.status, sizeof(s_ngx.status), "feature creation failed: %s",
				result_text(result));
			log::warn("dlss: %s at %ux%u -> %ux%u", s_ngx.status, render_width, render_height, out_width, out_height);
			return false;
		}

		s_ngx.width      = render_width;
		s_ngx.height     = render_height;
		s_ngx.out_width  = out_width;
		s_ngx.out_height = out_height;
		s_ngx.preset = preset;
		s_ngx.flags  = flags;
		s_ngx.adaptive = adaptive;
		// A brand-new feature has no history, but it also inherits nothing that says so. Ask for a
		// reset on its first evaluate: without it the first frame after a resolution, preset or
		// colour-mode change reprojects against whatever the network was left holding.
		s_ngx.needs_reset = true;

		// The status string is what the overlay and every periodic log line report, so it has to say
		// which mode is actually running. "DLAA 1720x720" while the game stretches the result
		// afterwards is exactly how bug B8 hid in plain sight for three runs.
		if (out_width == render_width && out_height == render_height)
			std::snprintf(s_ngx.status, sizeof(s_ngx.status), "DLAA %ux%u preset %s%s",
				render_width, render_height, config::preset_label_of(preset),
				hdr ? " HDR" : adaptive ? " adaptive exposure" : "");
		else
			std::snprintf(s_ngx.status, sizeof(s_ngx.status), "UPSCALING %ux%u -> %ux%u preset %s%s",
				render_width, render_height, out_width, out_height,
				config::preset_label_of(preset), hdr ? " HDR" : adaptive ? " adaptive exposure" : "");
		log::write("dlss: feature created - %s (flags 0x%X)", s_ngx.status, flags);
		return true;
	}

	bool evaluate(ID3D11DeviceContext *immediate, const EvaluateParams &params, ID3D11Resource **out_color)
	{
		if (!available() || s_ngx.feature == nullptr || s_ngx.eval_failed) return false;
		if (immediate == nullptr || out_color == nullptr) return false;
		if (params.color == nullptr || params.depth == nullptr || params.motion == nullptr) return false;
		if (params.render_width != s_ngx.width || params.render_height != s_ngx.height) return false;

		NVSDK_NGX_D3D11_DLSS_Eval_Params eval = {};
		eval.Feature.pInColor  = params.color;
		eval.Feature.pInOutput = s_ngx.output.Get();
		// InSharpness deliberately left at 0: NVIDIA removed DLSS's sharpening and the SDK marks it
		// deprecated. Ours is a separate RCAS pass (§9a). Setting it here would be a dead control.
		eval.pInDepth          = params.depth;
		eval.pInMotionVectors  = params.motion;
		// WL-021: measured from this frame when the feature is adaptive; the constant 1.0 otherwise. Before
		// needs_reset is consumed below - a new feature starts from this frame's measurement, not an easing.
		eval.pInExposureTexture = adaptive_exposure(immediate, params.color, params.exposure,
			params.reset || s_ngx.needs_reset);
		// pInBiasCurrentColorMask deliberately left null. Run 14 measured it ARRIVING and being
		// ignored by preset K, with the resolve logged by name so "ignored" could be distinguished
		// from "never arrived"; the plumbing came out in P3-023. See ARCHITECTURE.md §11f.

		// ---- [Debug] JitterTransform -------------------------------------------------------
		//
		// The game's jitter is a 2-PHASE DIAGONAL pattern - exactly (+0.25,+0.25) and
		// (-0.25,-0.25), alternating every frame, measured at both resolutions in run 2. For a
		// pattern with that symmetry, negating both components is not a no-op and not a scale
		// error: it maps the set onto itself and swaps WHICH FRAME IS WHICH, so every frame is
		// misregistered by half a pixel in the opposite direction to its neighbour. Negating one
		// component rotates the pair onto the other diagonal instead. All four look plausible in a
		// still frame and three of them wobble in motion, which is precisely what run 2 reported.
		//
		// The disassembly proves what the GAME means by cb5[12].xy. It cannot prove what NVIDIA's
		// DLL means by InJitterOffsetX/Y - that is not a property of any shader, the same class of
		// fact as the UpdateSubresource route that cost run 1 an entire session. So it is measured,
		// with a live control, in one run instead of four.
		// 🔴 NGX GETS THE NEGATIVE OF cb5[12].xy, AND THIS IS THE EIGHTH THING THE PORT INHERITED
		// WRONG. Run 4 found it; four independent lines say the same thing.
		//
		// 1. THE GAME'S OWN DISASSEMBLY. Its TAA finds the current-frame sample belonging to pixel
		//    centre p by sampling at `p - j`:
		//        mad r0.yz, cb5[11].zzwz, v1.xxyx, -cb5[12].xxyx
		//    For that to be right, the content belonging to p must SIT at buffer position p - j -
		//    i.e. the jittered projection displaced the image by -j pixels. NGX asks for the
		//    displacement applied to the projection matrix (guide §3.7.3.3), which is -j.
		//
		// 2. NVIDIA REQUIRES JITTER AND MOTION VECTORS TO SHARE A DIRECTION SYSTEM. Guide §3.7.3.4,
		//    verbatim: "Use the same co-ordinate and direction system as motion vectors (see 3.6.1)".
		//    This game's TAA fetches history at `uv + mv` where both Assassin's Creed titles use
		//    `uv - mv`, which is why InMVScaleX/Y here are +render_width/+render_height where theirs
		//    are negative (ARCHITECTURE §2e). THE TWO FLIPS HAVE TO TRAVEL TOGETHER. The port caught
		//    the motion-vector one - it is loud, it smears - and missed its partner, because nothing
		//    connects them except one sentence in a PDF.
		//
		// 3. NVIDIA EXPECT THIS. Guide §8.4: "Different rendering engines implement sub-pixel jitter
		//    in different ways. Some flip or scale the amount of the offset." §8.4.1.6.c prescribes
		//    the remedy: "If negating or scaling one or both axes resolves the issue, in the game or
		//    engine, negate or scale the value of the appropriate component (or components) before
		//    calling DLSS." This is the documented fix, not a workaround.
		//
		// 4. AND IT IS WHAT THE RUN SAID. Run 4, ~172 s on the negated convention against ~91 s on
		//    the raw one: the raw value "just looks wrong in certain cases, has wobbling artifacts";
		//    the negated one is stable. For a symmetric two-phase pattern that is the ONLY visible
		//    difference a sign error can produce - the sample set is unchanged and only the
		//    frame-to-frame assignment flips, which misregisters every frame by half a pixel in the
		//    opposite direction to its neighbour. Exactly the B5 signature.
		//
		// The raw value stays what the LOG reports, because the log's job is to say what the game
		// stored. `jitter transform` reports what NGX was handed. Position 3 (negate both) returns
		// the raw value, so the pre-WL-005 behaviour is still one dropdown entry away.
		float jitter_x = -params.jitter_x;
		float jitter_y = -params.jitter_y;

		// ---- WL-023: the jitter the PROJECTION applied (ARCHITECTURE §10) ----------------------------
		// The 12-09 captures read the game's view cbuffer: at 50% its projection displaces the frame by
		// (+0.125,-0.375) and (+0.375,-0.125) render px (x right, y down) on the frames whose TAA cbuffer
		// says +0.25 and -0.25 - i.e. -cb5*r around a constant ((1-r)/2, -(1-r)/2), r = render/display: the
		// engine jitters by +-0.25 DISPLAY px and aligns the render grid to display pixel centres. The
		// frame-to-frame image shift measured 0.25 px, not the 0.5 the TAA constant implies. At r = 1 this
		// is exactly -cb5, the value runs 1-4 settled. interception.cpp's projection check logs the
		// measured values beside this formula at whatever scale is running.
		{
			const bool fix = config::jitter_scale_fix.load(std::memory_order_relaxed);
			if (fix && s_ngx.out_width > 0 && s_ngx.out_height > 0)
			{
				const float rx = static_cast<float>(params.render_width)  / static_cast<float>(s_ngx.out_width);
				const float ry = static_cast<float>(params.render_height) / static_cast<float>(s_ngx.out_height);
				jitter_x = -params.jitter_x * rx + 0.5f * (1.0f - rx);
				jitter_y = -params.jitter_y * ry - 0.5f * (1.0f - ry);
			}
			if (fix != s_ngx.jitter_scale_fix)
			{
				if (s_ngx.jitter_scale_fix_known)
					s_ngx.needs_reset = true;
				s_ngx.jitter_scale_fix_known = true;
				s_ngx.jitter_scale_fix = fix;
				log::write("dlss: jitter scale fix %s - NGX gets %.4f/%.4f for a TAA jitter of %.4f/%.4f",
					fix ? "ON" : "OFF", jitter_x, jitter_y, params.jitter_x, params.jitter_y);
			}
			const bool mvfix = config::mover_mv_fix.load(std::memory_order_relaxed);
			if (mvfix != s_ngx.mover_mv_fix)
			{
				if (s_ngx.mover_mv_fix_known)
					s_ngx.needs_reset = true;
				s_ngx.mover_mv_fix_known = true;
				s_ngx.mover_mv_fix = mvfix;
				log::write("dlss: mover motion fix %s", mvfix ? "ON" : "OFF");
			}
		}
		{
			const int transform = config::jitter_transform.load(std::memory_order_relaxed);
			switch (transform)
			{
			case 1:  jitter_x = -jitter_x;                      break;
			case 2:                        jitter_y = -jitter_y; break;
			case 3:  jitter_x = -jitter_x; jitter_y = -jitter_y; break;
			case 4:  jitter_x = 0.0f;      jitter_y = 0.0f;      break;
			case 5:  jitter_x *= 0.5f;     jitter_y *= 0.5f;     break;
			case 6:  jitter_x *= 2.0f;     jitter_y *= 2.0f;     break;
			default: break;
			}

			// A live change MUST discard the history. The frames already accumulated were placed
			// under the old convention, and mixing the two makes the first second after a switch
			// look worse than either - which is the interval a tester would be looking at.
			if (transform != s_ngx.jitter_transform)
			{
				s_ngx.jitter_transform = transform;
				s_ngx.needs_reset      = true;
				log::write("dlss: jitter transform -> %d (%s) - DLSS history reset",
					transform, config::jitter_transform_label(transform));
			}
		}

		eval.InJitterOffsetX = jitter_x;
		eval.InJitterOffsetY = jitter_y;
		eval.InRenderSubrectDimensions.Width  = params.render_width;
		eval.InRenderSubrectDimensions.Height = params.render_height;
		eval.InReset = (params.reset || s_ngx.needs_reset) ? 1 : 0;
		s_ngx.needs_reset = false;

		// The subrect we declare against what the inputs actually are. Every base is zero and the
		// dimensions come from the colour texture, so there is probably nothing here - but "probably
		// nothing" had been assumed for the whole life of the integration, and if these disagree by
		// a single pixel the frame edge is exactly where it would show. One line per resolution
		// change, then silent.
		{
			const auto dims = [](ID3D11Resource *r, uint32_t &w, uint32_t &h, uint32_t &fmt) {
				w = h = fmt = 0;
				if (r == nullptr) return;
				ComPtr<ID3D11Texture2D> t;
				if (SUCCEEDED(r->QueryInterface(IID_PPV_ARGS(&t))) && t)
				{
					D3D11_TEXTURE2D_DESC d = {};
					t->GetDesc(&d);
					w = d.Width; h = d.Height; fmt = static_cast<uint32_t>(d.Format);
				}
			};
			uint32_t cw, ch, cf, dw, dh, df, mw, mh, mf;
			dims(params.color,  cw, ch, cf);
			dims(params.depth,  dw, dh, df);
			dims(params.motion, mw, mh, mf);
			log::on_change("ngx-subrect",
				"dlss: subrect %ux%u @0,0 | colour %ux%u/%u depth %ux%u/%u motion %ux%u/%u",
				params.render_width, params.render_height,
				cw, ch, cf, dw, dh, df, mw, mh, mf);
		}

		// ---- The motion-vector scale, and it is POSITIVE on this game ---------------------------
		//
		// 🔴 BOTH SIBLING PROJECTS USE -width / -height HERE. COPYING THAT ACROSS WOULD MAKE EVERY
		// MOTION VECTOR POINT THE WRONG WAY, which is bug-catalogue B3 applied to the whole frame.
		//
		// The scale converts our compose pass's UV-space output into the pixels NGX wants, and
		// reconciles the two conventions. NGX ADDS the vector to the current position to reach the
		// previous one (DLSS Programming Guide §3.6), so it wants (previous - current).
		//
		//   Origins / Odyssey:  their TAA samples history at `uv - mv`, so the stored vector is
		//                       (current - previous). One negation converts it. Hence -width.
		//   Wildlands:          its TAA samples history at `uv + mv * 0.5`
		//                       (`add r1.zw, r1.zzzw, v1.xxxy` in recon/shader_B7909055.asm), so
		//                       the stored vector is ALREADY (previous - current).
		//
		// And mv_compose.hlsl emits `prev_uv - uv` directly, which is (previous - current) in UV.
		// So the only job left is UV -> pixels: multiply by the render dimensions, no negation.
		//
		// Same engine family, opposite sign. There is no symptom that separates a sign error from a
		// scale error at a glance - both just smear - which is why this is written down rather than
		// left to be rediscovered.
		eval.InMVScaleX = static_cast<float>(params.render_width);
		eval.InMVScaleY = static_cast<float>(params.render_height);

		eval.InPreExposure   = 1.0f;
		eval.InExposureScale = 1.0f;

		// An early `Flush()` here was the playbook's suggested mitigation for the internal sync -
		// hand the GPU the frame's backlog so the rendezvous has less to wait on. Removed in
		// P3-023: user-tested on this stack, no measurable difference either way, exactly as the
		// reference predicted. The damage is the rendezvous itself, not its duration, and flushing
		// early only moves the same wait rather than removing it. Do not re-add it.

		LARGE_INTEGER eval_begin;
		QueryPerformanceCounter(&eval_begin);

		const NVSDK_NGX_Result result =
			NGX_D3D11_EVALUATE_DLSS_EXT(immediate, s_ngx.feature, s_ngx.parameters, &eval);

		{
			LARGE_INTEGER eval_end;
			QueryPerformanceCounter(&eval_end);
			const int64_t ticks = eval_end.QuadPart - eval_begin.QuadPart;
			if (ticks > 0)
			{
				s_eval_ticks.fetch_add(static_cast<uint64_t>(ticks), std::memory_order_relaxed);
				s_eval_calls.fetch_add(1, std::memory_order_relaxed);
				uint64_t worst = s_eval_worst.load(std::memory_order_relaxed);
				while (static_cast<uint64_t>(ticks) > worst &&
					!s_eval_worst.compare_exchange_weak(worst, static_cast<uint64_t>(ticks),
						std::memory_order_relaxed))
					; // someone raised it first; re-read and retry
			}
		}

		if (NVSDK_NGX_FAILED(result))
		{
			// One failure poisons the feature: NGX does not recover mid-session, and retrying every
			// frame would spam the log and the CPU. Fail toward vanilla and say so once.
			s_ngx.eval_failed = true;
			std::snprintf(s_ngx.status, sizeof(s_ngx.status), "evaluate failed: %s", result_text(result));
			log::warn("dlss: %s - falling back to the game's own TAA for the rest of this session",
				s_ngx.status);
			return false;
		}

		// Optional RCAS sharpening of the DLSS result, before the game composites its UI - so the
		// HUD is never sharpened. Returns the untouched output when the slider is at 0, when the
		// format is not UNORM, or when any part of the pass failed to build.
		*out_color = apply_sharpen(immediate, config::sharpness.load(std::memory_order_relaxed));
		return true;
	}

	EvalTiming timing_snapshot_and_reset()
	{
		EvalTiming out;
		const uint64_t ticks = s_eval_ticks.exchange(0, std::memory_order_relaxed);
		const uint64_t worst = s_eval_worst.exchange(0, std::memory_order_relaxed);
		out.calls   = s_eval_calls.exchange(0, std::memory_order_relaxed);

		const double to_ms = 1000.0 / static_cast<double>(qpc_frequency());
		out.worst_ms = static_cast<double>(worst) * to_ms;
		// Guard the denominator. A mean printed from zero calls is exactly the class of diagnostic
		// that reports a value it never measured.
		out.mean_ms = out.calls != 0 ? (static_cast<double>(ticks) * to_ms) / out.calls : 0.0;
		return out;
	}
}
