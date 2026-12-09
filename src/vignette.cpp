#include "vignette.h"
#include "config.h"
#include "dlss.h"
#include "log.h"

#include "shaders/vignette_cs.h"

#include <atomic>
#include <cstring>

#include <d3d11_1.h>
#include <wrl/client.h>
#include <Windows.h>

namespace dlssdx11::vignette
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		constexpr UINT k_cb_slot         = 5;     // the tonemap's CB5[14]
		constexpr UINT k_cb_min_bytes    = 224;   // the shader reads cb5[0..13]
		constexpr UINT k_exponent_offset = 16;    // cb5[1].x, bytes into the cbuffer

		// Both sides run on the render thread (the tonemap and the TAA are on the immediate context, §1b), so
		// nothing here needs a lock.
		ComPtr<ID3D11Buffer>              s_patched, s_orig, s_zero;   // cb5 with [1].x zeroed / unmodified / 16 zero bytes
		UINT                              s_cb_bytes = 0;
		uint64_t                          s_patched_draws = 0;
		bool                              s_draw_failed = false;
		LARGE_INTEGER                     s_last_eval = {};           // the last successful DLSS evaluate
		LARGE_INTEGER                     s_qpc_freq = {};

		ComPtr<ID3D11ComputeShader>       s_cs;
		ComPtr<ID3D11Buffer>              s_params;
		ComPtr<ID3D11Texture2D>           s_out;
		ComPtr<ID3D11UnorderedAccessView> s_out_uav;
		ComPtr<ID3D11ShaderResourceView>  s_out_srv;
		uint64_t                          s_seen_draws = 0;
		uint32_t                          s_evals_since_draw = 0;
		uint64_t                          s_applied = 0;
		bool                              s_apply_failed = false;

		bool draw_fail(const char *what)
		{
			s_draw_failed = true;
			log::warn("vignette: %s - the game's vignette stays in place this session", what);
			return false;
		}

		bool is_supported_target(DXGI_FORMAT f)
		{
			return f == DXGI_FORMAT_R10G10B10A2_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM;
		}

		// DLSS evaluated within the last half second. A failed or stopped DLSS lets the game's own TAA run, and
		// that must get the game's own (vignetted) input back.
		bool dlss_running()
		{
			if (s_last_eval.QuadPart == 0)
				return false;
			if (s_qpc_freq.QuadPart == 0)
				QueryPerformanceFrequency(&s_qpc_freq);
			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);
			return (now.QuadPart - s_last_eval.QuadPart) < s_qpc_freq.QuadPart / 2;
		}
	}

	bool on_draw(ID3D11DeviceContext *ctx, const DrawArgs &args)
	{
		if (ctx == nullptr || s_draw_failed || !config::enabled.load(std::memory_order_relaxed) || !dlss::available() ||
			!dlss_running())
			return false;

		// Positive identification of the encoding: the game's tonemap writes R10G10B10A2_UNORM (§1f). Anything
		// else is somebody's HDR chain and is left exactly as shipped.
		{
			ComPtr<ID3D11RenderTargetView> rtv;
			ctx->OMGetRenderTargets(1, rtv.GetAddressOf(), nullptr);
			if (!rtv)
				return false;
			D3D11_RENDER_TARGET_VIEW_DESC rd = {};
			rtv->GetDesc(&rd);
			if (!is_supported_target(rd.Format))
			{
				log::once("vignette-format", "vignette: the tonemap writes format %u (not 8/10-bit UNORM) - the "
					"game's vignette stays inside DLSS's input", static_cast<uint32_t>(rd.Format));
				return false;
			}
		}

		// cb5 as the shader sees it: a whole buffer, or a window into one (D3D11.1 offsets).
		ComPtr<ID3D11Buffer> game_cb;
		UINT first_constant = 0, num_constants = 0;
		ComPtr<ID3D11DeviceContext1> ctx1;
		ctx->QueryInterface(IID_PPV_ARGS(&ctx1));
		if (ctx1)
			ctx1->PSGetConstantBuffers1(k_cb_slot, 1, game_cb.GetAddressOf(), &first_constant, &num_constants);
		else
			ctx->PSGetConstantBuffers(k_cb_slot, 1, game_cb.GetAddressOf());
		if (!game_cb)
			return false;
		D3D11_BUFFER_DESC gd = {};
		game_cb->GetDesc(&gd);
		const UINT src_offset = first_constant * 16u;
		UINT bytes = (num_constants != 0) ? num_constants * 16u : gd.ByteWidth;
		if (src_offset >= gd.ByteWidth)
			return false;
		if (bytes > gd.ByteWidth - src_offset)
			bytes = gd.ByteWidth - src_offset;
		bytes &= ~15u;
		if (bytes < k_cb_min_bytes)
			return false;

		if (s_cb_bytes != bytes)
		{
			ComPtr<ID3D11Device> dev;
			ctx->GetDevice(dev.GetAddressOf());
			if (!dev)
				return false;
			D3D11_BUFFER_DESC d = {};
			d.ByteWidth = bytes; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			D3D11_BUFFER_DESC z = d; z.ByteWidth = 16;
			const uint8_t zeros[16] = {};
			D3D11_SUBRESOURCE_DATA zd = { zeros, 0, 0 };
			if (FAILED(dev->CreateBuffer(&d, nullptr, s_patched.ReleaseAndGetAddressOf())) ||
				FAILED(dev->CreateBuffer(&d, nullptr, s_orig.ReleaseAndGetAddressOf())) ||
				FAILED(dev->CreateBuffer(&z, &zd, s_zero.ReleaseAndGetAddressOf())))
				return draw_fail("constant buffer creation failed");
			s_cb_bytes = bytes;
			log::write("vignette: tonemap 0x0B34EFD7 - cb5 %u bytes at offset %u, the vignette moves after DLSS",
				bytes, src_offset);
		}

		// The unmodified copy feeds the re-application (it carries this frame's exponent and tone curve); the
		// patched one feeds this draw.
		const D3D11_BOX src_box = { src_offset, 0, 0, src_offset + bytes, 1, 1 };
		ctx->CopySubresourceRegion(s_orig.Get(), 0, 0, 0, 0, game_cb.Get(), 0, &src_box);
		ctx->CopySubresourceRegion(s_patched.Get(), 0, 0, 0, 0, game_cb.Get(), 0, &src_box);
		const D3D11_BOX zero_box = { 0, 0, 0, 4, 1, 1 };
		ctx->CopySubresourceRegion(s_patched.Get(), 0, k_exponent_offset, 0, 0, s_zero.Get(), 0, &zero_box);   // cb5[1].x = 0

		ID3D11Buffer *p = s_patched.Get();
		ctx->PSSetConstantBuffers(k_cb_slot, 1, &p);
		const uint32_t instances = args.instances != 0 ? args.instances : 1;
		if (args.indexed)
			ctx->DrawIndexedInstanced(args.count, instances, args.start, args.base_vertex, args.first_instance);
		else
			ctx->DrawInstanced(args.count, instances, args.start, args.first_instance);
		// Put the game's binding back exactly as it was, window included.
		ID3D11Buffer *g = game_cb.Get();
		if (ctx1 && num_constants != 0)
			ctx1->PSSetConstantBuffers1(k_cb_slot, 1, &g, &first_constant, &num_constants);
		else
			ctx->PSSetConstantBuffers(k_cb_slot, 1, &g);
		if (s_patched_draws++ == 0)
			log::write("vignette: first tonemap drawn without its vignette");
		return true;
	}

	ID3D11Resource *apply(ID3D11Device *device, ID3D11DeviceContext *immediate, ID3D11Resource *like,
		ID3D11ShaderResourceView *src, ID3D11ShaderResourceView **out_srv)
	{
		QueryPerformanceCounter(&s_last_eval);

		// Only while the tonemap is being drawn without its vignette - with a few evaluates of slack, so a frame
		// whose tonemap and TAA straddle an evaluate never drops the vignette for one frame.
		if (s_patched_draws != s_seen_draws)
		{
			s_seen_draws = s_patched_draws;
			s_evals_since_draw = 0;
		}
		else if (s_evals_since_draw < 1000u)
			++s_evals_since_draw;
		if (s_apply_failed || s_draw_failed || device == nullptr || like == nullptr || src == nullptr ||
			s_patched_draws == 0 || s_evals_since_draw > 3u || !s_orig)
			return nullptr;

		auto fail = [](const char *what) -> ID3D11Resource * {
			s_apply_failed = true;
			log::warn("vignette: %s - not re-applied this session", what);
			return nullptr;
		};

		if (!s_cs)
		{
			D3D11_BUFFER_DESC bd = {};
			bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DYNAMIC; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			if (FAILED(device->CreateComputeShader(g_vignette_cs, sizeof(g_vignette_cs), nullptr, &s_cs)) ||
				FAILED(device->CreateBuffer(&bd, nullptr, &s_params)))
				return fail("shader creation failed");
		}

		ComPtr<ID3D11Texture2D> like_tex;
		if (FAILED(like->QueryInterface(IID_PPV_ARGS(&like_tex))))
			return nullptr;
		D3D11_TEXTURE2D_DESC od = {};
		like_tex->GetDesc(&od);
		if (!is_supported_target(od.Format))
			return nullptr;
		bool need = !s_out;
		if (!need)
		{
			D3D11_TEXTURE2D_DESC have = {};
			s_out->GetDesc(&have);
			need = have.Width != od.Width || have.Height != od.Height || have.Format != od.Format;
		}
		if (need)
		{
			D3D11_TEXTURE2D_DESC d = od;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			d.Usage = D3D11_USAGE_DEFAULT; d.CPUAccessFlags = 0; d.MiscFlags = 0;
			if (FAILED(device->CreateTexture2D(&d, nullptr, s_out.ReleaseAndGetAddressOf())) ||
				FAILED(device->CreateUnorderedAccessView(s_out.Get(), nullptr, s_out_uav.ReleaseAndGetAddressOf())) ||
				FAILED(device->CreateShaderResourceView(s_out.Get(), nullptr, s_out_srv.ReleaseAndGetAddressOf())))
				return fail("target creation failed");
		}

		struct Params { uint32_t w, h, pad0, pad1; };
		const Params prm = { od.Width, od.Height, 0u, 0u };
		D3D11_MAPPED_SUBRESOURCE m = {};
		if (FAILED(immediate->Map(s_params.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
			return nullptr;
		std::memcpy(m.pData, &prm, sizeof(prm));
		immediate->Unmap(s_params.Get(), 0);

		// The caller saves and restores the compute stage around the whole evaluate, which covers these slots.
		ID3D11Buffer *cbs[2] = { s_orig.Get(), s_params.Get() };
		ID3D11UnorderedAccessView *u = s_out_uav.Get();
		immediate->CSSetShader(s_cs.Get(), nullptr, 0);
		immediate->CSSetConstantBuffers(0, 2, cbs);
		immediate->CSSetShaderResources(0, 1, &src);
		immediate->CSSetUnorderedAccessViews(0, 1, &u, nullptr);
		immediate->Dispatch((od.Width + 7) / 8, (od.Height + 7) / 8, 1);
		ID3D11ShaderResourceView *ns = nullptr; ID3D11UnorderedAccessView *nu = nullptr; ID3D11Buffer *nb[2] = {};
		immediate->CSSetShaderResources(0, 1, &ns);
		immediate->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
		immediate->CSSetConstantBuffers(0, 2, nb);

		if (s_applied++ == 0)
			log::write("vignette: first re-application after DLSS (%ux%u format %u)", od.Width, od.Height,
				static_cast<uint32_t>(od.Format));
		*out_srv = s_out_srv.Get();
		return s_out.Get();
	}

	void release()
	{
		s_patched.Reset(); s_orig.Reset(); s_zero.Reset(); s_cb_bytes = 0;
		s_cs.Reset(); s_params.Reset();
		s_out.Reset(); s_out_uav.Reset(); s_out_srv.Reset();
		s_last_eval.QuadPart = 0;
	}
}
