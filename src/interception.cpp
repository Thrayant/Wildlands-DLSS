#include "interception.h"

#include <cmath>

#include "capture.h"
#include "crashguard.h"
#include "config.h"
#include "dlss.h"
#include "log.h"
#include "paths.h"
#include "reflex.h"
#include "samplers.h"
#include "shaders.h"
#include "status.h"
#include "vignette.h"

#include <reshade.hpp>
#include <utils/crc32_hash.hpp>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>

#include <d3d11.h>
#include <wrl/client.h>
#include <Windows.h>

namespace dlssdx11::interception
{
	namespace
	{
		using namespace reshade::api;
		using Microsoft::WRL::ComPtr;

		// ---- WL-023: the projection check (ARCHITECTURE §10) ---------------------------------------
		//
		// The engine's per-view cbuffer (1008 bytes, written ~37 times a frame with UpdateSubresource)
		// holds the main camera's projection at floats 72..87: rows (P00 0 P02 0) (0 P11 P12 0) (..)
		// (0 0 -1 0). P02/P12 are where the jitter lives; the 12-09 captures read them alternating
		// between two values per resolution. This keeps the last two distinct pairs so the log can put
		// what the projection did beside what dlss.cpp tells NGX - it is an instrument, never a source.
		//
		// The write length decides whether 88 floats may be read: an explicit box gives it; a whole-
		// buffer update (UINT64_MAX) is looked up in a width cache keyed by handle - one packed atomic
		// per slot, (handle << 16) | (width >> 4), so a reader can never pair a handle with another
		// buffer's width, and destroy_resource clears the slot so a recycled address is re-queried.
		// Reading past a write is the WL-019 crash; nothing here reads unless the width is exactly 1008.
		namespace projcheck
		{
			constexpr size_t   k_slots = 1024;
			constexpr uint32_t k_view_cb_bytes = 1008;
			std::atomic<uint64_t> s_width_cache[k_slots];
			std::mutex            s_mutex;
			float                 s_pair[2][2] = {};    // (P02, P12) x two distinct values
			uint32_t              s_count[2] = {};
			uint64_t              s_seen = 0;
			char                  s_text[200] = "projection check: no view-cbuffer write seen yet";

			size_t slot_of(uint64_t handle) { return static_cast<size_t>(handle >> 4) & (k_slots - 1); }

			uint64_t width_of(device *dev, uint64_t handle)
			{
				const uint64_t entry = s_width_cache[slot_of(handle)].load(std::memory_order_acquire);
				if (entry != 0 && (entry >> 16) == handle)
					return (entry & 0xFFFFu) << 4;
				if (dev == nullptr)
					return 0;
				const resource_desc d = dev->get_resource_desc(resource { handle });
				const uint64_t w = (d.type == resource_type::buffer) ? d.buffer.size : 0;
				if (w <= 0xFFFF0u && handle < (uint64_t(1) << 48))
					s_width_cache[slot_of(handle)].store((handle << 16) | (w >> 4), std::memory_order_release);
				return w;
			}

			void forget(uint64_t handle)
			{
				std::atomic<uint64_t> &e = s_width_cache[slot_of(handle)];
				uint64_t cur = e.load(std::memory_order_acquire);
				if (cur != 0 && (cur >> 16) == handle)
					e.compare_exchange_strong(cur, 0, std::memory_order_acq_rel);
			}

			void observe(device *dev, const void *data, uint64_t handle, uint64_t offset, uint64_t size)
			{
				if (data == nullptr || offset != 0)
					return;
				const uint64_t width = (size == UINT64_MAX) ? width_of(dev, handle) : size;
				if (width != k_view_cb_bytes)
					return;
				const float *f = static_cast<const float *>(data);
				if (f[84] != 0.0f || f[85] != 0.0f || f[86] != -1.0f || f[87] != 0.0f ||
					f[73] != 0.0f || f[76] != 0.0f || !(f[72] > 0.0f) || !(f[77] > 0.0f))
					return;   // not a perspective projection with w = -z (shadow cascades are ortho)
				const float p02 = f[74], p12 = f[78];
				std::lock_guard<std::mutex> lock(s_mutex);
				++s_seen;
				for (int i = 0; i < 2; ++i)
					if (s_count[i] != 0 && s_pair[i][0] == p02 && s_pair[i][1] == p12) { ++s_count[i]; return; }
				const int victim = (s_count[0] == 0) ? 0 : (s_count[1] == 0) ? 1 : (s_count[0] <= s_count[1] ? 0 : 1);
				s_pair[victim][0] = p02; s_pair[victim][1] = p12; s_count[victim] = 1;
				// a new value halves the old pair's weight, so a resolution change converges in a few frames
				s_count[victim ^ 1] = (s_count[victim ^ 1] + 1) / 2;
			}

			// Once a few hundred frames, from note_present: measured centre/amplitude vs the formula.
			void report()
			{
				const uint32_t rw = status::render_width.load(std::memory_order_relaxed);
				const uint32_t rh = status::render_height.load(std::memory_order_relaxed);
				const uint32_t dw = status::display_width.load(std::memory_order_relaxed);
				const uint32_t dh = status::display_height.load(std::memory_order_relaxed);
				float a[2][2]; uint32_t n0, n1; uint64_t seen;
				{
					std::lock_guard<std::mutex> lock(s_mutex);
					std::memcpy(a, s_pair, sizeof(a)); n0 = s_count[0]; n1 = s_count[1]; seen = s_seen;
				}
				if (seen == 0 || rw == 0 || dw == 0)
					return;
				if (n0 == 0 || n1 == 0)
				{
					std::snprintf(s_text, sizeof(s_text), "projection check: one jitter phase only (%llu writes)",
						static_cast<unsigned long long>(seen));
					log::on_change("jitter-check", "jitter: %s", s_text);
					return;
				}
				// projection displacement, render px, x right / y down (w = -z)
				const float dax = -a[0][0] * rw * 0.5f, day = a[0][1] * rh * 0.5f;
				const float dbx = -a[1][0] * rw * 0.5f, dby = a[1][1] * rh * 0.5f;
				const float cx = 0.5f * (dax + dbx), cy = 0.5f * (day + dby);
				const float ax = 0.5f * std::fabs(dax - dbx), ay = 0.5f * std::fabs(day - dby);
				const float rx = static_cast<float>(rw) / dw, ry = static_cast<float>(rh) / dh;
				const float fcx = 0.5f * (1.0f - rx), fcy = -0.5f * (1.0f - ry), fax = 0.25f * rx, fay = 0.25f * ry;
				const bool match = std::fabs(cx - fcx) < 0.02f && std::fabs(cy - fcy) < 0.02f &&
				                   std::fabs(ax - fax) < 0.02f && std::fabs(ay - fay) < 0.02f;
				std::snprintf(s_text, sizeof(s_text),
					"projection centre %+.3f/%+.3f amp %.3f/%.3f px vs formula %+.3f/%+.3f amp %.3f/%.3f (%ux%u->%ux%u) %s",
					cx, cy, ax, ay, fcx, fcy, fax, fay, rw, rh, dw, dh, match ? "MATCH" : "MISMATCH");
				log::on_change("jitter-check", "jitter: %s", s_text);
				if (!match)
					log::once("jitter-check-mismatch", "jitter: the projection disagrees with the JitterScaleFix formula at %ux%u -> %ux%u"
						" - NGX is being told the formula's value; report this line", rw, rh, dw, dh);
			}
		}


		// ---- matched pipelines -----------------------------------------------------------------
		//
		// A D3D11 `pipeline` handle is an ID3D11PixelShader*. The game creates its shaders once per
		// device, and this session saw 31 devices, so one slot per shader would not do. A small
		// fixed array keeps the draw-time lookup to a handful of integer compares with no map, no
		// allocation and no lock.
		//
		// Entries MUST be cleared on destroy_pipeline. A destroyed shader's address can be handed
		// straight back to the next allocation, and a stale entry would then mis-identify an
		// unrelated shader as the TAA pass. With 30 throwaway devices creating and destroying
		// shaders at load, that is a real race, not a theoretical one.
		constexpr size_t k_max_tracked = 32;

		std::atomic<uint64_t> s_tracked_handle[k_max_tracked];
		std::atomic<uint8_t>  s_tracked_kind[k_max_tracked];

		std::atomic<uint32_t> s_pixel_shaders_hashed { 0 };
		std::atomic<uint32_t> s_tracked_count        { 0 };

		// ---- per-frame counters ------------------------------------------------------------------

		std::atomic<uint32_t> s_taa_draws_this_frame       { 0 };
		std::atomic<uint32_t> s_composite_draws_this_frame { 0 };
		// Of the composite draws, how many were the upscale blit (0xC07F32E0) rather than the
		// full-screen copy (0x4671BB12). Both go through note_composite_draw and share its
		// known/unknown/larger counters; this is what says which shader produced them.
		std::atomic<uint32_t> s_blit_draws_this_frame      { 0 };
		std::atomic<uint32_t> s_taa_draws_total            { 0 };

		// Phase 5. Whether the other two draw routes are being watched at all, so the report can
		// say "not subscribed" instead of printing a 0 it never measured, and so the safety net
		// below knows whether a silent TAA is even possible.
		std::atomic<bool>     s_all_draw_routes_subscribed { false };

		// The safety net that REPLACES the subscription. `matched TAA hash=...` at pipeline
		// creation proves the pass exists in this game's shader set; `s_taa_draws_total` says
		// whether we have ever been handed one. The two disagreeing for a sustained stretch is the
		// exact signature of "a patch moved the resolve onto a route we stopped watching", which is
		// the only thing dropping those subscriptions could break - and it is the one failure that
		// would otherwise be completely silent, because a mod that sees no TAA draw does nothing
		// and looks exactly like a mod that is switched off.
		std::atomic<bool>     s_taa_shader_seen { false };

		// The tonemap witness. See shaders::k_hash_tonemap: that pass writes the TAA colour's
		// alpha, mv_compose.hlsl branches on it, and an HDR add-on replacing it by hash would
		// change what every motion vector in the frame is computed from - with no counter moving.
		// Watched at pipeline creation only; it is never tracked and never touched.
		std::atomic<bool>     s_tonemap_shader_seen { false };

		// The RenoDX witnesses. See shaders::k_hash_taa_renodx: these two hashes are that add-on's
		// replacements for the two passes above, confirmed from its binary by disassembly. Seeing
		// an ORIGINAL says we hashed before RenoDX swapped the bytecode; seeing a REPLACEMENT says
		// it swapped first and our TAA gate is missing. Watching both is what stops either answer
		// having to be inferred from a silence.
		std::atomic<bool>     s_renodx_taa_seen     { false };
		std::atomic<bool>     s_renodx_tonemap_seen { false };
		std::atomic<uint32_t> s_taa_draws_skipped          { 0 };
		std::atomic<uint32_t> s_composite_redirected      { 0 };

		// Frame pacing. Only ever touched on the present thread except for the worst-case CAS,
		// which is atomic for tidiness rather than because a second writer is expected.
		int64_t               s_last_present_qpc   = 0;
		std::atomic<int64_t>  s_frame_qpc_total    { 0 };
		std::atomic<int64_t>  s_frame_qpc_worst    { 0 };
		std::atomic<uint32_t> s_frame_qpc_count    { 0 };

		// ---- the jitter shadow (§10 rule 1) --------------------------------------------------------
		//
		// The whole CPU argument of this project rests on never reading the constant buffer back
		// from the GPU. Instead: learn which buffers the game binds at b5 on a TAA draw, then read
		// the bytes we need out of the mapped pointer at unmap time, before the driver takes it
		// back. ReShade fires map_buffer_region AFTER Map and unmap_buffer_region BEFORE Unmap, so
		// the pointer is valid in both.
		//
		// (Wildlands binds its TemporalAA cbuffer at b5, 320 bytes. Origins used b5/128 and Odyssey
		// b6/128 - shaders.h has the table. The adoption path keys on the SIZE, not the slot, and
		// the size is learned from the first TAA draw rather than hardcoded.)
		//
		// The engine round-robins constant buffers, and Origins was measured rotating through MORE
		// THAN 32 of them at that slot - a fixed array saturated and ~1-2% of frames resolved no
		// jitter at all. At 60 fps that is about one jitter-less frame per second, which presents as
		// intermittent wobble (B5): the artifact that is hardest of all to attribute.
		//
		// So this is an open-addressed table, not an array, sized so that saturation is not a
		// thing that happens. Power of two for the mask.
		//
		// Run 12 of the Origins integration found that "does not happen" was wrong: the table was
		// insert-only, because on_destroy_resource left the key in place to avoid breaking the probe
		// chain running through its slot. Every TAA-cbuffer-shaped buffer the game ever created
		// therefore held a slot forever, occupancy climbed 76 -> 447 of 512 in fifty seconds of
		// play, and insertions began failing. Nothing crashed - jitter would simply have fallen
		// back to (0,0) and the image would have quietly got worse.
		//
		// The fix is the textbook one: a distinct tombstone key that lookups probe THROUGH and
		// insertions may reclaim. Growing the table alone would only have delayed saturation.
		constexpr size_t k_watch_slots = 2048;
		constexpr size_t k_watch_mask  = k_watch_slots - 1;

		// 0 means "never used, the probe chain ends here"; 1 means "used, then freed - keep
		// probing, but you may take this slot". No real ID3D11Buffer* is ever 1.
		constexpr uint64_t k_watch_tombstone = 1;

		// Wildlands' TemporalAA cbuffer is 320 bytes, i.e. 80 floats: the trace reports that
		// ByteWidth for the buffer bound at b5 on the TAA draw, and the shader declares CB5[19]
		// (= 304 bytes used). We shadow the whole thing rather than only the jitter, so that a
		// layout that turns out to differ can be identified from one dump instead of a second test
		// cycle - and so `[Debug] DumpCBuffers` has something complete to print.
		constexpr size_t k_taa_cb_floats = shaders::k_taa_cb_floats;   // 80

		struct Watched
		{
			std::atomic<uint64_t> buffer     { 0 };   // ID3D11Buffer* as an identity token only
			std::atomic<void *>   mapped_ptr { nullptr };
			std::atomic<uint32_t> generation { 0 };   // liveness proof: 0 = never written
			uint32_t              byte_width { 0 };
			float                 shadow[k_taa_cb_floats] = {};
		};

		Watched               s_watched[k_watch_slots];
		std::atomic<uint32_t> s_watched_count     { 0 }; // live occupants, tombstones excluded
		std::atomic<uint32_t> s_watched_reclaimed { 0 }; // slots handed back by destroy_resource

		// Fibonacci hashing over the pointer. Buffer addresses are 16-byte aligned at best, so the
		// low bits carry no information and are shifted out first.
		constexpr size_t watch_hash(uint64_t handle)
		{
			return static_cast<size_t>(((handle >> 4) * 0x9E3779B97F4A7C15ull) >> 40) & k_watch_mask;
		}

		// ---- what the TAA draw actually resolved -----------------------------------------------
		//
		// Origins' run-2 bug, recorded so it is not repeated: an earlier design stored ONE global
		// shadow and overwrote it on every unmap of ANY watched buffer. Several buffers are mapped
		// per frame and only one of them is the buffer bound at the TAA cbuffer slot for that
		// frame's TAA draw, so the shadow held whichever unrelated write happened last. The engine
		// is entitled to reuse one cbuffer object for completely unrelated data - that is
		// architecture warning 7, and it bit that project.
		//
		// The fix is to key the shadow by buffer and resolve it at the draw, where the slot tells us
		// which buffer this draw will actually read.
		std::atomic<float>    s_jitter_x { 0.0f };
		std::atomic<float>    s_jitter_y { 0.0f };
		std::atomic<uint32_t> s_jitter_resolved   { 0 }; // draws that used the bound buffer's own shadow
		std::atomic<uint32_t> s_jitter_unresolved { 0 }; // draws that fell back to the global newest
		std::atomic<uint32_t> s_map_writes        { 0 };

		// Size rejections run at 5-12 THOUSAND a frame on this engine (every UpdateSubresource
		// of every constant buffer in the game, from every worker thread that records), so they
		// are striped by thread like the volume counters below rather than fighting over one
		// cache line. A user reading the interval line saw 3-7 million of these and asked whether
		// the scan was what was hitching; the honest answer was "one contended atomic per call".
		constexpr size_t      k_reject_lanes = 8;
		std::atomic<uint32_t> s_size_rejected[k_reject_lanes] = {};

		inline void note_size_rejected()
		{
			s_size_rejected[static_cast<size_t>(GetCurrentThreadId() >> 2) & (k_reject_lanes - 1)]
				.fetch_add(1, std::memory_order_relaxed);
		}
		std::atomic<uint32_t> s_cbuffer_dumps     { 0 }; // [Debug] DumpCBuffers budget consumed
		float                 s_resolved_shadow[k_taa_cb_floats] = {};

		// ---- 🔴 WHICH API THE GAME USES TO WRITE THAT CBUFFER (run 1) --------------------------
		//
		// Run 1: `jitter own=0 fallback=120 unresolved=120 | map writes=0 rejected=11621`, every
		// interval, for the whole session. The buffer was FOUND - three distinct 320-byte objects
		// were watched, resolved off the TAA draw's own b5 slot - and never once written through a
		// path this add-on could see. So NGX was handed jitter (0,0) for every frame of that run.
		//
		// It is a silent defect and it looks like success: reporting a constant zero jitter tells
		// DLSS every sample sits at the pixel centre, so instead of reconstructing detail from a
		// moving sample pattern it averages a stack of slightly-offset images. That is stable, it is
		// pleasant, and it is a temporal blur where the whole point was extra resolution.
		//
		// The cause is the sixth thing the port carried across for free. The Assassin's Creed games
		// write their TAA constants through Map/Unmap on a DYNAMIC buffer; Wildlands' is a DEFAULT
		// buffer written with UpdateSubresource, which reaches an add-on as `update_buffer_region`
		// and never as `map_buffer_region`. Nothing errors, and the counter that would have named it
		// (`map writes`) reads zero - which is also what "the game is not running" looks like.
		//
		// The liveness proof is what makes this readable at all: `unresolved` counts draws where the
		// buffer was identified but its generation was still 0, i.e. "found it, never saw it
		// written". Without that field, own=0 would have been indistinguishable from a wrong slot,
		// a wrong byte width or a wrong fingerprint. §17, and it paid for itself here.
		//
		// D3D11 leaves exactly three ways to put bytes into a constant buffer, so the space is
		// closed: Map/Unmap, UpdateSubresource, or a copy from another buffer. All three are watched
		// now, each counts separately, and the periodic block names the winner. A route that never
		// fires reads as 0 next to one that does, which is the whole point.
		std::atomic<uint32_t> s_cb_write_map     { 0 };
		std::atomic<uint32_t> s_cb_write_update  { 0 };
		std::atomic<uint32_t> s_cb_write_updcmd  { 0 };

		// Writes that reached the fingerprint and FAILED it. Without this, `update=0` would mean two
		// opposite things - "the event never fires, so the route is still wrong" and "the event fires
		// and the fingerprint is what is wrong" - because the route counters are only incremented
		// after the fingerprint passes. That ambiguity is precisely the one that made run 1's
		// `map writes=0` unreadable on its own, and it is not worth reproducing one layer down.
		std::atomic<uint32_t> s_cb_fingerprint_rejected { 0 };

		// ---- 🔴 THE WRITE'S OWN LENGTH BOUNDS THE COPY (WL-019, the ~hourly crash) -----------------
		//
		// Three users reported the same fault: ACCESS_VIOLATION READ inside this add-on, roughly an
		// hour into play, whether DLSS was engaged or not. One of them read the registers out of a
		// third-party crash log and found the instruction - the tail load of a 0x140-byte memcpy
		// whose source sat 0xA0..0x130 bytes before the end of a committed region. Five faults,
		// five different remaining spans, every one of them a multiple of 16 and every one of them
		// smaller than 320.
		//
		// The mechanism: ReShade hands `update_buffer_region` the write's own size - the D3D11 box
		// extent, or UINT64_MAX for a whole-buffer UpdateSubresource - and this add-on, for a
		// buffer it already tracked, copied the BUFFER'S ByteWidth (320) from the caller's pointer
		// instead. The engine reuses these 320-byte objects for unrelated constants and writes them
		// as smaller boxes (160, 224, 288, 304 bytes seen), so on every such write we read up to
		// 160 bytes past the end of whatever the game had allocated for it. That is harmless until
		// the allocation is the last thing in its region, which at ~5 such writes a frame comes
		// round about once an hour. The driver never crashed because the driver reads exactly the
		// box; we were the only reader going past it.
		//
		// The fingerprint-rejected counter had been carrying the evidence all along - it counts
		// precisely those unrelated writes into tracked objects, 600-3400 an interval - and the
		// crash log's fault address ended in 000 every time. A page-aligned fault address with a
		// fixed-size read is an overrun off the end of a smaller source, not a dead pointer (a dead
		// pointer faults at arbitrary addresses); the dlss-modding skill's crash-report doctrine
		// only knew the second pattern. This block is the first.
		//
		// Three counters make the mechanism readable from a log rather than from a disassembly:
		//   short    - writes into a tracked buffer too short to carry the fields the fingerprint
		//              reads (below 208 bytes). Never copied at all.
		//   partial  - writes that PASSED the fingerprint and were shorter than the buffer, i.e.
		//              the game's own TAA write arriving as a box. If this reads 600/600 the
		//              overrun was happening on every single frame of every session shipped.
		//   faults   - the guarded copy took an access violation and was abandoned. Zero is the
		//              expectation now; anything else means a source shorter than its own box, or a
		//              dead pointer, and either way the game and not this add-on gets to crash.
		std::atomic<uint32_t> s_cb_short_writes      { 0 };
		std::atomic<uint32_t> s_cb_partial_accepted  { 0 };
		std::atomic<uint32_t> s_cb_copy_faults       { 0 };

		// The first occurrence of each distinct write length into a tracked buffer, logged once
		// each, so the next report carries the size profile that this crash had to be reverse-
		// engineered out of register dumps. Bounded: twelve distinct lengths, then silence.
		constexpr size_t      k_seen_lengths = 12;
		std::atomic<uint32_t> s_seen_lengths[k_seen_lengths] = {};

		void note_tracked_write_length(uint32_t length, bool whole_buffer, uint32_t byte_width)
		{
			for (size_t i = 0; i < k_seen_lengths; ++i)
			{
				uint32_t expected = 0;
				const uint32_t seen = s_seen_lengths[i].load(std::memory_order_relaxed);
				if (seen == length)
					return;
				if (seen != 0)
					continue;
				if (s_seen_lengths[i].compare_exchange_strong(expected, length))
				{
					log::write("jitter: first %u-byte write into a tracked %u-byte cbuffer (%s)",
						length, byte_width,
						whole_buffer ? "whole buffer, no box" : "a box - the copy is bounded to it");
					return;
				}
				if (expected == length)
					return; // another thread logged this length first
			}
		}

		// ---- and what that jitter actually IS ---------------------------------------------------
		//
		// `own=120` says we read the value out of the right buffer. It does NOT say the value is a
		// jitter. A game whose temporal AA is enabled but whose sub-pixel offset is genuinely zero
		// and a fingerprint accidentally matching a buffer of zeroes produce the same counter.
		//
		// So report the magnitude alongside the count. An 8- or 16-phase Halton pattern lands
		// |offset| somewhere around 0.4-0.5 px and moves every frame; a flat 0.000 with own>0 is a
		// measurement that the game does not jitter, which is a completely different finding and one
		// this mod would have to be told rather than guess. Deliberately unsynchronised - a lost
		// sample costs nothing and this runs on the render thread.
		std::atomic<float>    s_jitter_last_x  { 0.0f };
		std::atomic<float>    s_jitter_last_y  { 0.0f };
		std::atomic<float>    s_jitter_absmax  { 0.0f };

		// THE SEQUENCE, not a sample of it. The periodic report fires every LogIntervalFrames and
		// that interval is EVEN, so a single sampled value can only ever observe the even-indexed
		// phases of whatever pattern the game uses - which makes a 2-phase diagonal and a 4-phase
		// rotated grid produce byte-identical reports. Run 2 hit exactly that: 37 samples, every
		// one of them (+0.25,+0.25) or (-0.25,-0.25), which reads as proof of a 2-phase pattern and
		// is nothing of the kind. Sixteen CONSECUTIVE frames settle the shape outright, for one
		// relaxed store per frame.
		constexpr uint32_t    k_jitter_ring = 16;
		std::atomic<float>    s_jitter_ring_x[k_jitter_ring] = {};
		std::atomic<float>    s_jitter_ring_y[k_jitter_ring] = {};
		std::atomic<uint32_t> s_jitter_ring_count { 0 };

		// cb5[12].zw - the UV bias the game ADDS to its reprojected history UV, but only in the
		// dynamic-object branch of its TAA. mv_compose.hlsl transcribes it because the game does;
		// what it IS has never been measured.
		//
		// 🔴 RUN 3 SETTLED WHAT IT IS, AND THE FIRST VERSION OF THIS PROBE ASKED THE WRONG QUESTION.
		//
		// It was built to test `prevBias == the frame-to-frame jitter delta`, on the theory that the
		// engine's velocity buffer carries (jitter_prev - jitter_curr) and something has to cancel
		// it. That test printed NO MATCH in 184 of 185 intervals, and the numbers beside it are why
		// printing them mattered:
		//
		//   jitter prevBias: -0.250 / -0.250 px vs jitter delta -0.500 / -0.500 px
		//
		// prevBias is exactly HALF the delta - which for a two-phase pattern is the CURRENT frame's
		// jitter. And `prevBias x renderSize` reads -0.250 px at 1720x720 AND at 3440x1440, so the
		// raw UV value halves as the width doubles: it is `cb5[12].xy / renderSize`, full stop.
		// cb5[12] is one float4 holding the jitter twice - `(x_px, y_px, x_uv, y_uv)`.
		//
		// So the game adds its own current jitter, in UV, to the reprojected history UV, and
		// mv_compose.hlsl transcribes that composition verbatim. Our motion vectors are clean, and
		// the "dynamic-object MVs carry an alternating half-pixel error" hypothesis is DEAD -
		// settled by arithmetic across two resolutions rather than by argument.
		//
		// The probe stays, testing the relationship that is now known, because a patch that changed
		// the layout would show up here as a value that stopped tracking the jitter.
		std::atomic<float>    s_prev_bias_x { 0.0f };
		std::atomic<float>    s_prev_bias_y { 0.0f };
		std::atomic<bool>     s_prev_bias_valid { false };

		// ---- learning buffers at MAP time (§9b correction 1) --------------------------------------
		//
		// Learning a TAA-cbuffer object the first time it is seen bound at a TAA draw structurally
		// misses the first frame of every NEW object, because that frame's Map/Unmap has already
		// happened by the time the draw is reached. The engine introduces new ones continuously -
		// several per second in steady gameplay - so this is not an edge case, it is the measured
		// 1-2% of frames that resolved nothing. Enlarging the table did not touch the cause.
		//
		// So: adopt at Map any write-mapped buffer whose size matches the TAA cbuffer's, and let the
		// content fingerprint at Unmap throw out the same-size impostors.
		std::atomic<uint32_t> s_taa_cb_bytewidth { 0 };   // learned at the first TAA capture; 0 = adoption off

		// Direct-mapped negative cache. This engine maps constant buffers at an enormous rate and the
		// size query must run once per buffer object, not once per map. Deliberately unsynchronised:
		// entries are only compared and overwritten whole, a race costs one redundant query, and a
		// stale hit self-heals because the buffer simply is not adopted for one frame.
		constexpr size_t k_reject_slots = 256;
		uint64_t s_reject_cache[k_reject_slots] = {};

		// ---- event volume (P3-021) -----------------------------------------------------------
		//
		// How many times per frame the game makes us do anything at all. Subscribing to draw and
		// map is what forces ReShade to intercept them, so these numbers ARE our per-call exposure,
		// and none of it can be reasoned about without knowing the multiplier: a handler costing
		// 100 ns is free at 150 calls a frame and expensive at 5 000.
		//
		// Striped by thread to keep the counting off a single contended cache line - these fire on
		// every worker thread the engine records on. Summed at report time; an occasional lost
		// increment would not change a number read to two significant figures.
		constexpr size_t k_volume_lanes = 8;
		std::atomic<uint32_t> s_draw_events[k_volume_lanes]  = {};
		std::atomic<uint32_t> s_map_events[k_volume_lanes]   = {};
		std::atomic<uint32_t> s_unmap_events[k_volume_lanes] = {};

		inline size_t volume_lane()
		{
			return static_cast<size_t>(GetCurrentThreadId() >> 2) & (k_volume_lanes - 1);
		}

		uint32_t drain_volume(std::atomic<uint32_t> (&lanes)[k_volume_lanes])
		{
			uint32_t total = 0;
			for (auto &lane : lanes)
				total += lane.exchange(0, std::memory_order_relaxed);
			return total;
		}

		// Newest validated jitter from ANY object - the fallback for a draw that binds a buffer we
		// have not yet learned. One frame of a neighbouring value beats zero, which would be a
		// visible wobble rather than a sub-pixel one.
		std::atomic<float> s_global_jitter_x { 0.0f };
		std::atomic<float> s_global_jitter_y { 0.0f };
		std::atomic<bool>  s_global_jitter_valid { false };

		// Identity is not enough: the engine reuses these buffer objects for unrelated data across
		// threads, so a write to a tracked object is not necessarily a TAA write. Accepting on
		// pointer identity alone consumes garbage as jitter, which presents as wobble (B5).
		//
		// Wildlands' fingerprint is the cbuffer's own size block, read straight off the TAA
		// disassembly (shaders.h): cb5[11] is (1/w, 1/h, w, h) and cb5[12].xy is the jitter in
		// pixels. Two integer-valued dimensions, two exact reciprocals and a sub-pixel magnitude
		// bound is a great deal of structure for an unrelated buffer to satisfy by accident.
		//
		// The jitter bound is +-2 rather than +-0.5. The game's own expression only requires it to
		// be a pixel offset, and a phase pattern wider than one pixel is a legal thing for an
		// engine to use; a bound that is too tight would reject real jitter and fall back silently,
		// which is the failure this fingerprint exists to prevent rather than cause.
		bool looks_like_taa_cbuffer(const float *f)
		{
			auto valid_size = [](float size) {
				return size >= 16.0f && size <= 16384.0f && size == static_cast<float>(static_cast<int>(size));
			};
			auto reciprocal = [](float size, float inv) {
				const float product = size * inv;
				return product > 0.999f && product < 1.001f;
			};

			const float inv_x = f[shaders::k_render_inv_float];
			const float inv_y = f[shaders::k_render_inv_float + 1];
			const float w     = f[shaders::k_render_size_float];
			const float h     = f[shaders::k_render_size_float + 1];
			const float jx    = f[shaders::k_jitter_float_x];
			const float jy    = f[shaders::k_jitter_float_y];

			return valid_size(w) && valid_size(h)
				&& reciprocal(w, inv_x) && reciprocal(h, inv_y)
				&& jx > -2.0f && jx < 2.0f
				&& jy > -2.0f && jy < 2.0f;
		}

		// ---- PHASE 4 RECON: which shader stretches the frame? ------------------------------------
		//
		// Run 1 closed the obvious answer and left the question open. At Resolution Scale 0.5 the
		// game rendered 1720x720 into a 3440x1440 swapchain, and our matched full-screen copy
		// (0x4671BB12) ran 360 times an interval sampling 1720x720 and writing 1720x720. Its `larger`
		// counter - measured from the sampled texture's OWN size, so it does not depend on the source
		// being one of ours - stayed at 0 all session. That pass is not the upscaler.
		//
		// A D3D11 copy cannot resize, so what remains is a draw or a dispatch, and nothing else. This
		// finds it by the only property it cannot hide: its target is strictly bigger than what it
		// reads. Then `tools/extract-shaders.py <hash>` pulls the bytecode and Phase 4 is designed
		// from the disassembly rather than from a second run.
		//
		// To report a hash for a shader we deliberately do not match, every pixel AND compute
		// shader's CRC has to be kept - about 1900 of them. The table is written once, at pipeline
		// creation, and read only when the scanner fires.
		constexpr size_t k_ps_slots = 8192;               // ~4x the game's 1932, so probes stay short
		constexpr size_t k_ps_mask  = k_ps_slots - 1;

		struct ShaderHash
		{
			std::atomic<uint64_t> pipeline { 0 };
			std::atomic<uint32_t> crc      { 0 };
		};

		ShaderHash s_ps_hash[k_ps_slots];

		constexpr size_t ps_hash_slot(uint64_t handle)
		{
			return static_cast<size_t>(((handle >> 4) * 0x9E3779B97F4A7C15ull) >> 40) & k_ps_mask;
		}

		void remember_shader_hash(uint64_t handle, uint32_t crc)
		{
			if (handle == 0)
				return;
			size_t slot = ps_hash_slot(handle);
			for (size_t probe = 0; probe < 32; ++probe, slot = (slot + 1) & k_ps_mask)
			{
				uint64_t expected = 0;
				if (s_ps_hash[slot].pipeline.load(std::memory_order_acquire) == handle ||
				    s_ps_hash[slot].pipeline.compare_exchange_strong(expected, handle))
				{
					s_ps_hash[slot].crc.store(crc, std::memory_order_release);
					return;
				}
			}
			// Table full at this chain: the scanner prints 0x00000000 and the handle instead. A
			// recon aid degrading to a less convenient identifier is not worth a warning path.
		}

		uint32_t shader_hash_of(uint64_t handle)
		{
			if (handle == 0)
				return 0;
			size_t slot = ps_hash_slot(handle);
			for (size_t probe = 0; probe < 32; ++probe, slot = (slot + 1) & k_ps_mask)
			{
				const uint64_t occupant = s_ps_hash[slot].pipeline.load(std::memory_order_acquire);
				if (occupant == handle)
					return s_ps_hash[slot].crc.load(std::memory_order_relaxed);
				if (occupant == 0)
					return 0;
			}
			return 0;
		}

		// Bounded so a mistaken gate cannot turn into a log flood or a per-frame COM storm: at most
		// this many candidate draws are inspected per frame, and the scan stops entirely once it has
		// reported this many distinct scaling passes. There will be one, possibly two.
		constexpr uint32_t k_scan_probes_per_frame = 64;
		constexpr uint32_t k_scan_max_findings     = 8;
		std::atomic<uint32_t> s_scan_probes_this_frame { 0 };
		std::atomic<uint32_t> s_scan_findings          { 0 };
		std::atomic<uint32_t> s_scan_candidates        { 0 };  // draws actually inspected, per interval

		// ---- per-command-list state ----------------------------------------------------------------

		struct __declspec(uuid("6f2a1d74-9c3b-4e05-8a71-2d5c0b93e118")) CommandListData
		{
			shaders::Kind current_pixel_shader = shaders::Kind::none;

			// The bound pixel shader's pipeline handle, for shaders we do NOT match. The Phase 4
			// scanner needs to name an unknown shader by hash, and by the time a draw arrives the
			// only thing linking it back to its bytecode is this handle. Storing it costs one
			// 8-byte store on a path that already writes to this struct.
			uint64_t      current_pixel_pipeline = 0;

			// Same, for compute. A resolution-scale upsample is as likely to be a dispatch as a
			// draw, and without this the scanner could name a draw and only shrug at a dispatch.
			uint64_t      current_compute_pipeline = 0;

			uint32_t      id                  = 0;
			bool          is_deferred         = false;
			bool          context_type_known  = false;

			// Set when a matched draw is RECORDED into this list, and propagated along the
			// execute chain. This is how the TAA and composite draws are correlated with their
			// eventual execution without decoding ReShade's command-list identity semantics -
			// there is no reliable way to tell from the ids alone which side is the container.
			// Flags travel with the content.
			bool          carries_taa       = false;
			bool          carries_composite = false;

			// ---- one capture per frame per list ----------------------------------------------
			//
			// 🔴 THIS FIELD IS A FRAME NUMBER AND NOT A BOOL, AND THAT IS THE PORT'S SINGLE MOST
			// DANGEROUS INHERITED ASSUMPTION.
			//
			// Odyssey carried a plain `bool taa_captured`, released in `reset_command_list` and in
			// `execute_secondary_command_list`. Both of those are DEFERRED-context events, and on
			// Odyssey the TAA is recorded on a deferred context, so the latch was released once per
			// recording and everything worked.
			//
			// WILDLANDS RECORDS ITS TAA ON THE IMMEDIATE CONTEXT (trace i=35649, no `cl` field, and
			// the whole post chain with it). The immediate context is never Reset and is never
			// anybody's secondary, so neither release site would EVER fire: the bool would latch
			// true on the first captured frame and every subsequent TAA draw would be skipped
			// without capturing. The picture would freeze on frame one while the HUD kept moving -
			// the exact symptom the Origins P4-011 freeze produced, arrived at from the other
			// direction, and it would have looked like a delivery bug rather than a latch bug.
			//
			// A frame stamp is correct on both context types: it is still per-list, so the worker
			// threads the engine records on cannot race each other, and it still lets a group of
			// TAA draws inside one recording capture exactly once - but it expires by itself.
			//
			// Wildlands issues exactly ONE TAA draw per frame, so today this only ever guards
			// against a variant we have not seen. It stays because it costs one compare and because
			// discovering the sibling engine's tile-list split arrived in a patch is not something
			// this mod should find out by freezing.
			uint32_t      taa_captured_frame = 0;   // 0 = never; otherwise status::frames + 1
		};

		// ---- frame topology (what Phase 3 has to be built around) --------------------------------
		//
		// We know the TAA draw is RECORDED on a deferred context. What we do not yet know is where
		// its command list is EXECUTED relative to the pass that consumes the TAA output, and that
		// difference decides the whole Phase 3 design:
		//
		//   - if the composite is recorded on a LATER command list, we can snapshot at the TAA draw,
		//     evaluate on the immediate context at execute time, and write the result before anyone
		//     reads it. Workable.
		//   - if the composite is on the SAME list, then by the time that list has executed the
		//     game has already consumed its own TAA output, and writing DLSS's result afterwards is
		//     a frame too late. That needs a different structure entirely.
		//
		// NGX's D3D11 evaluate cannot be recorded into a deferred command list, so "just record it
		// at the draw position" is not on the table. Guessing between these costs a build and a
		// test run each time; logging the order costs neither.
		std::atomic<uint32_t> s_next_cmdlist_id { 1 };
		std::atomic<uint32_t> s_topology_frames { 0 };

		// Trace frames 2-4. Frame 1 is skipped deliberately: run 5 started tracing before the first
		// present and drowned the answer in ~100 startup events, most of them resource setup that
		// happens once and tells us nothing about steady-state frame structure.
		
		
		CommandListData *data_for(command_list *cmd_list)
		{
			auto *data = cmd_list->get_private_data<CommandListData>();
			return data != nullptr ? data : cmd_list->create_private_data<CommandListData>();
		}

		shaders::Kind kind_of(uint64_t handle)
		{
			if (handle == 0)
				return shaders::Kind::none;

			const uint32_t count = s_tracked_count.load(std::memory_order_acquire);
			for (uint32_t i = 0; i < count && i < k_max_tracked; ++i)
			{
				if (s_tracked_handle[i].load(std::memory_order_relaxed) == handle)
					return static_cast<shaders::Kind>(s_tracked_kind[i].load(std::memory_order_relaxed));
			}
			return shaders::Kind::none;
		}

		// ---- pipeline lifecycle ---------------------------------------------------------------------

		// ---- dumping a matched shader's DXBC blob, once per hash --------------------------------
		//
		// OFF by default; `[Debug] DumpShaders=1` turns it on for one run.
		//
		// It exists because the port carries three things across from Origins that a trace CANNOT
		// confirm, only the bytecode can: the motion-vector packing (`mv_decode.hlsl`), the far-depth
		// branch and its constants, and the exact float offsets of the jitter inside the 128-byte
		// TemporalAA cbuffer. Those are transcribed from the ORIGINS TAA disassembly and are a
		// hypothesis here until the Odyssey shader says the same thing.
		//
		// The skill's ground-truth hierarchy puts disassembly above traces above logs, and this is
		// the cheapest way to climb it: we already hold the bytecode - it is the very buffer we
		// CRC-32 - so a dump costs one file write per matched shader, needs no external tool, no
		// frame capture and no swapping the game's mod stack for a different one.
		//
		// The bytecode is the GAME's, not ours. It is read locally for interoperability recon -
		// exactly what the hashes and the slot mapping already are - and never redistributed.
		// `*.cso` is gitignored, so a dump cannot be committed by accident.
		constexpr size_t k_max_dumped = 8;
		std::atomic<uint32_t> s_dumped_hash[k_max_dumped];

		void dump_shader_blob(uint32_t hash, shaders::Kind kind, const void *code, size_t size)
		{
			if (!config::dump_shaders() || code == nullptr || size == 0)
				return;

			// Claim a slot for this hash, or bail if it is already taken by it. Three TAA variants
			// plus the composite is four; eight leaves room for an HDR pair.
			for (size_t i = 0; i < k_max_dumped; ++i)
			{
				uint32_t expected = 0;
				if (s_dumped_hash[i].load(std::memory_order_relaxed) == hash)
					return;
				if (s_dumped_hash[i].compare_exchange_strong(expected, hash))
					break;
				if (i + 1 == k_max_dumped)
					return; // full - every slot holds some other hash
			}

			wchar_t path[MAX_PATH];
			wchar_t kind_w[16] = L"unknown";
			switch (kind)
			{
			case shaders::Kind::taa:           wcscpy_s(kind_w, L"taa");    break;
			case shaders::Kind::composite_sdr: wcscpy_s(kind_w, L"copy");   break;
			case shaders::Kind::upscale_blit:  wcscpy_s(kind_w, L"blit");   break;
			case shaders::Kind::tonemap:       wcscpy_s(kind_w, L"tonemap"); break;
			default: break;
			}
			swprintf_s(path, L"%s\\Wildlands-DLSS.%s.%08X.cso", paths::game_dir(), kind_w, hash);

			const HANDLE file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
				CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (file == INVALID_HANDLE_VALUE)
			{
				log::warn("shader dump: could not create %ls", path);
				return;
			}

			DWORD written = 0;
			const BOOL ok = WriteFile(file, code, static_cast<DWORD>(size), &written, nullptr);
			CloseHandle(file);

			// States its own result either way. A dump that silently wrote nothing is
			// indistinguishable from one that never ran, which is the defect this project has
			// recorded four times.
			if (ok && written == size)
				log::write("shader dump: wrote %zu bytes of %s 0x%08X to %ls",
					size, shaders::kind_name(kind), hash, path);
			else
				log::warn("shader dump: FAILED for %s 0x%08X (wrote %lu of %zu bytes)",
					shaders::kind_name(kind), hash, written, size);
		}

		void on_init_pipeline(device *, pipeline_layout, uint32_t subobject_count,
			const pipeline_subobject *subobjects, pipeline handle)
		{
			DLSS_TRACE("init_pipeline");
			for (uint32_t i = 0; i < subobject_count; ++i)
			{
				// Compute shaders are hashed into the recon table and nothing else - this mod
				// matches no compute pipeline of the game's. It is there so that if the Phase 4
				// scanner finds a DISPATCH doing the scaling, it can name it.
				if (subobjects[i].type == pipeline_subobject_type::compute_shader)
				{
					const auto *cs = static_cast<const shader_desc *>(subobjects[i].data);
					if (cs != nullptr && cs->code != nullptr && cs->code_size != 0)
						remember_shader_hash(handle.handle,
							compute_crc32(static_cast<const uint8_t *>(cs->code), cs->code_size));
					continue;
				}

				if (subobjects[i].type != pipeline_subobject_type::pixel_shader)
					continue;

				const auto *desc = static_cast<const shader_desc *>(subobjects[i].data);
				if (desc == nullptr || desc->code == nullptr || desc->code_size == 0)
					continue;

				const uint32_t hash = compute_crc32(static_cast<const uint8_t *>(desc->code), desc->code_size);
				s_pixel_shaders_hashed.fetch_add(1, std::memory_order_relaxed);

				// Every pixel shader, matched or not - the Phase 4 scanner has to be able to name
				// a shader this mod deliberately does not match. Written once per pipeline; read
				// only when the scanner fires.
				remember_shader_hash(handle.handle, hash);

				// The tonemap: watched, never tracked. It is not a shaders::Kind on purpose - a
				// Kind enters the tracked-handle array and therefore the per-draw path, and this
				// question is answered completely at pipeline creation. One compare per pixel
				// shader created, once, at level load. See shaders::k_hash_tonemap for what it
				// buys and why a hash we never match is worth watching at all.
				if (hash == shaders::k_hash_tonemap)
				{
					s_tonemap_shader_seen.store(true, std::memory_order_relaxed);
					status::game_tonemap_present.store(true, std::memory_order_relaxed);
					log::once("tonemap-seen",
						"shader: the tonemap 0x%08X is the one the recon knows - the TAA colour's "
						"alpha still carries the per-pixel velocity flag mv_compose branches on",
						hash);
				}

				// RenoDX's replacements for the same two passes. Pure measurement - nothing is
				// matched, tracked or refused on either. What they measure is which add-on's
				// create_pipeline handler ran first, which is the fact that decides whether this
				// mod is running on RenoDX's pixels or not running at all. See
				// shaders::k_hash_taa_renodx for the derivation and the decision table.
				else if (hash == shaders::k_hash_taa_renodx)
				{
					s_renodx_taa_seen.store(true, std::memory_order_relaxed);
					log::once("renodx-taa-seen",
						"shader: 0x%08X is RENODX'S REPLACEMENT for the TAA resolve 0x%08X, so it "
						"hooked create_pipeline BEFORE this add-on did. Our TAA gate hashes the "
						"replacement and misses; the mod is doing nothing on this pass",
						hash, shaders::k_hash_taa);
				}
				else if (hash == shaders::k_hash_tonemap_renodx)
				{
					s_renodx_tonemap_seen.store(true, std::memory_order_relaxed);
					log::once("renodx-tonemap-seen",
						"shader: 0x%08X is RENODX'S REPLACEMENT for the tonemap 0x%08X. Its alpha "
						"path is byte-for-byte the game's (t7.yzwx -> r1.w, untouched), so the "
						"velocity flag survives - but the COLOUR it writes is linear, not encoded",
						hash, shaders::k_hash_tonemap);
				}

				const shaders::Kind kind = shaders::kind_for_hash(hash);
				if (kind == shaders::Kind::none)
					continue;

				// Reuse a slot cleared by destroy_pipeline before growing the array.
				uint32_t slot = UINT32_MAX;
				const uint32_t count = s_tracked_count.load(std::memory_order_acquire);
				for (uint32_t j = 0; j < count && j < k_max_tracked; ++j)
				{
					uint64_t expected = 0;
					if (s_tracked_handle[j].compare_exchange_strong(expected, handle.handle))
					{
						slot = j;
						break;
					}
				}

				if (slot == UINT32_MAX)
				{
					slot = s_tracked_count.fetch_add(1, std::memory_order_acq_rel);
					if (slot >= k_max_tracked)
					{
						s_tracked_count.store(k_max_tracked, std::memory_order_release);
						log::once("tracked-overflow",
							"WARNING: more than %zu matched shaders alive at once - not tracking further",
							k_max_tracked);
						continue;
					}
					s_tracked_handle[slot].store(handle.handle, std::memory_order_relaxed);
				}

				s_tracked_kind[slot].store(static_cast<uint8_t>(kind), std::memory_order_release);

				if (kind == shaders::Kind::taa)
					s_taa_shader_seen.store(true, std::memory_order_relaxed);

				log::write("shader: matched %s hash=0x%08X handle=0x%llX (pixel shader #%u)",
					shaders::kind_name(kind), hash,
					static_cast<unsigned long long>(handle.handle),
					s_pixel_shaders_hashed.load());

				dump_shader_blob(hash, kind, desc->code, desc->code_size);
			}
		}

		void on_destroy_pipeline(device *, pipeline handle)
		{
			DLSS_TRACE("destroy_pipeline");

			// Invalidate the recon hash too. A destroyed shader's address can be handed straight
			// back for the next one, and a scanner that named the wrong shader would send the next
			// session to the wrong bytecode. Clearing only the CRC keeps the probe chain intact;
			// a pipeline created at the same address finds this slot and overwrites it correctly.
			{
				size_t slot = ps_hash_slot(handle.handle);
				for (size_t probe = 0; probe < 32; ++probe, slot = (slot + 1) & k_ps_mask)
				{
					const uint64_t occupant = s_ps_hash[slot].pipeline.load(std::memory_order_acquire);
					if (occupant == handle.handle)
					{
						s_ps_hash[slot].crc.store(0, std::memory_order_release);
						break;
					}
					if (occupant == 0)
						break;
				}
			}

			const uint32_t count = s_tracked_count.load(std::memory_order_acquire);
			for (uint32_t i = 0; i < count && i < k_max_tracked; ++i)
			{
				uint64_t expected = handle.handle;
				if (s_tracked_handle[i].compare_exchange_strong(expected, 0))
					s_tracked_kind[i].store(static_cast<uint8_t>(shaders::Kind::none), std::memory_order_release);
			}
		}

		// ---- command list state ----------------------------------------------------------------------

		// True only for a genuine D3D11 device. EVERY reinterpret_cast of a ReShade native handle
		// to a D3D11 interface must be behind this.
		//
		// P2-005 crashed the game at launch and this is the construct that got removed. It called
		// `reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native())->GetType()` on every
		// command list ReShade created, for every graphics API. On a D3D10 or D3D12 command list
		// that is a virtual call through a foreign vtable - undefined behaviour, and the kind that
		// crashes rather than misbehaves.
		//
		// The evidence does not actually prove this was the fault (no non-D3D11 device was logged
		// before the crash), so it is removed on the grounds that it is unsound regardless, and the
		// first-fire logging below is what will name the real culprit if it was something else.
		bool is_d3d11(device *dev)
		{
			return dev != nullptr && dev->get_api() == device_api::d3d11;
		}

		bool is_d3d11(command_list *cmd_list)
		{
			return cmd_list != nullptr && is_d3d11(cmd_list->get_device());
		}

		void on_init_command_list(command_list *cmd_list)
		{
			DLSS_TRACE("init_command_list");
			auto *data = cmd_list->create_private_data<CommandListData>();
			if (data == nullptr)
				return;

			data->id = s_next_cmdlist_id.fetch_add(1, std::memory_order_relaxed);

			// No native cast here any more, and none is needed: deferred-ness is recorded at the
			// draw, where the shader-hash match already proves we are on D3D11.
			log::once("h-init-cmdlist", "handler reached: init_command_list (first fire)");
		}

		void on_destroy_command_list(command_list *cmd_list) { cmd_list->destroy_private_data<CommandListData>(); }

		void on_reset_command_list(command_list *cmd_list)
		{
			DLSS_TRACE("reset_command_list");
			auto *data = data_for(cmd_list);
			if (data == nullptr)
				return;

			// Preserve identity across the reset - only the recorded state is cleared.
			const uint32_t id       = data->id;
			const bool     deferred = data->is_deferred;
			const bool     known    = data->context_type_known;
			*data = {};
			data->id                 = id;
			data->is_deferred        = deferred;
			data->context_type_known = known;
		}

		void on_execute_command_list(command_queue *, command_list *cmd_list)
		{
			DLSS_TRACE("execute_command_list");
			log::once("h-execute", "handler reached: execute_command_list (first fire)");

			if (cmd_list == nullptr)
				return;

			auto *data = cmd_list->get_private_data<CommandListData>();
			if (data == nullptr)
				return;

			data->carries_taa       = false;
			data->carries_composite = false;
		}

		void on_execute_secondary_command_list(command_list *cmd_list, command_list *secondary)
		{
			DLSS_TRACE("execute_secondary_command_list");
			log::once("h-execute-secondary", "handler reached: execute_secondary_command_list (first fire)");

			if (cmd_list == nullptr || secondary == nullptr)
				return;

			auto *primary        = cmd_list->get_private_data<CommandListData>();
			auto *secondary_data = secondary->get_private_data<CommandListData>();
			if (primary == nullptr || secondary_data == nullptr)
				return;

			// Content flags flow from the executed list into the one executing it, so they survive
			// the deferred-context -> finished-command-list -> immediate-context chain.
			const bool taa       = secondary_data->carries_taa;
			const bool composite = secondary_data->carries_composite;
			primary->carries_taa       |= taa;
			primary->carries_composite |= composite;

			// The one-capture-per-frame latch is a frame STAMP now and expires by itself (see
			// CommandListData - on this game the TAA is recorded on the immediate context, where
			// neither this event nor reset_command_list ever fires for it). Clearing it here is
			// belt and braces: a deferred list re-recorded twice inside one frame is a thing an
			// engine may legally do. Deliberately AFTER the propagation above, same struct.
			secondary_data->taa_captured_frame = 0;

			// Advance any pending evaluate along the same chain.
			capture::on_secondary_execute(cmd_list, secondary);

			// The insertion point, measured in run 6: the TAA-carrying list has already been
			// submitted to the immediate context and the composite has not. This event fires BEFORE
			// ExecuteCommandList, so the composite's own work has not started.
			//
			// Deliberately NOT gated on "the TAA execute happened first this frame": that ordering
			// held in every traced frame but the engine owes us nothing. flush_ready() only runs an
			// evaluate whose capture is marked ready, which is the real precondition.
			// The primary is only sometimes a context. This event ALSO fires after
			// FinishCommandList, where the primary is an ID3D11CommandList - and asking that for
			// GetType() through a reinterpret_cast is what killed P3-008 on its first frame, one
			// line after the composite was recorded. ID3D11CommandList has an 8-entry vtable;
			// ID3D11DeviceContext::GetType is far past its end, so the call jumped through whatever
			// happened to follow it in memory. Pointer identity answers the question without
			// touching the object at all.
			if (composite && is_d3d11(cmd_list))
			{
				void *native = reinterpret_cast<void *>(cmd_list->get_native());
				if (capture::is_immediate_context(native))
					capture::flush_ready(static_cast<ID3D11DeviceContext *>(native));
			}

		}

		void on_bind_pipeline(command_list *cmd_list, pipeline_stage stages, pipeline handle)
		{
			DLSS_TRACE("bind_pipeline");
			// This runs for every pipeline bind in the frame. It must stay a mask test, a small
			// scan and a store - nothing else. See §10 rule 3.
			const bool pixel   = (stages & pipeline_stage::pixel_shader)   != 0;
			const bool compute = (stages & pipeline_stage::compute_shader) != 0;
			if (!pixel && !compute)
				return;

			auto *data = data_for(cmd_list);
			if (data == nullptr)
				return;

			if (pixel)
			{
				data->current_pixel_shader   = kind_of(handle.handle);
				data->current_pixel_pipeline = handle.handle;
			}
			if (compute)
				data->current_compute_pipeline = handle.handle;
		}

		// ---- the one draw that matters -----------------------------------------------------------------

		const char *format_name(format value)
		{
			switch (value)
			{
			case format::r8g8b8a8_unorm:     return "R8G8B8A8_UNORM";
			case format::r8g8b8a8_typeless:  return "R8G8B8A8_TYPELESS";
			case format::b8g8r8a8_unorm:     return "B8G8R8A8_UNORM";
			case format::r16g16b16a16_float: return "R16G16B16A16_FLOAT";
			case format::r11g11b10_float:    return "R11G11B10_FLOAT";
			case format::r32_float:          return "R32_FLOAT";
			case format::r8_unorm:           return "R8_UNORM";
			case format::r10g10b10a2_unorm:  return "R10G10B10A2_UNORM";
			default:                         return "other";
			}
		}

		
		// Everything the confirmation run needs, pulled once, on the first TAA draw we ever see.
		// Two COM getters and some logging - this runs exactly once per session.
		
		// ---- delivery-target pairing probe ----------------------------------------------------------
		//
		// Run 8 (P3-009) showed DLSS running perfectly - captured/evaluated/delivered 600/600/600,
		// jitter 100% resolved - and an image the user could barely distinguish from vanilla. The
		// machinery working says nothing about whether our result is the one that reaches the
		// screen. We deliver into the texture the TAA draw wrote; that the composite READS that same
		// texture has never been measured, only assumed.
		//
		// So: log the TAA draw's output resource and the composite draw's input resources for the
		// first few frames, and let the pointers answer it. Several frames rather than one, because
		// an engine that ping-pongs its TAA targets would make a single frame's match a coincidence.

		// Run 9 measured the TAA output PING-PONGING between exactly two textures, alternating every
		// frame. Delivery already handles that correctly - the output identity is captured per draw -
		// but the composite's input must be matched against BOTH, or a correct pairing on the odd
		// frames would read as a mismatch on the even ones.
		std::atomic<uint64_t> s_taa_output_a { 0 };
		std::atomic<uint64_t> s_taa_output_b { 0 };
		std::atomic<uint64_t> s_prev_taa_rtv { 0 };

		void note_taa_output(uint64_t res)
		{
			if (res == 0)
				return;
			uint64_t expected = 0;
			if (s_taa_output_a.load(std::memory_order_relaxed) == res ||
				s_taa_output_b.load(std::memory_order_relaxed) == res)
				return;
			if (s_taa_output_a.compare_exchange_strong(expected, res))
				return;
			expected = 0;
			s_taa_output_b.compare_exchange_strong(expected, res);
		}

		const char *taa_output_tag(uint64_t res)
		{
			if (res != 0 && res == s_taa_output_a.load(std::memory_order_relaxed))
				return "   <== THIS IS A TAA OUTPUT (we deliver here)";
			if (res != 0 && res == s_taa_output_b.load(std::memory_order_relaxed))
				return "   <== THIS IS A TAA OUTPUT (we deliver here)";
			return "";
		}

		// Which slot is the CURRENT colour and which is the HISTORY is the question that cost the
		// Origins integration three runs, because formats and dimensions cannot separate them - both
		// are full-resolution R8G8B8A8_UNORM. For Odyssey the trace answers it outright, by lineage
		// rather than by shape:
		//
		//   t85 is written by the tonemap pass earlier in the same frame (FP16 scene -> LDR colour
		//       + the responsive-AA mask it also writes to t88). It is this frame's colour.
		//   t89/t90 have NO writer anywhere in the frame - they are the previous frame's outputs,
		//       ping-ponged against RTV1/RTV2, which is what a history pair looks like.
		//
		// Recorded here because it is the fact the colour input rests on, and a later reader will
		// otherwise re-derive it the expensive way.

		int watched_slot(uint64_t handle);
		int watched_slot_insert(uint64_t handle, uint32_t byte_width);

		// Resolves the constant buffer this TAA draw will actually read, adds it to the watch set
		// if it is new, and copies ITS shadow - not whichever buffer was written most recently.
		// Runs once per frame, on the one draw that matters.
		// ---- SCENE-CUT DETECTION (dlss-modding B34, methodology §25) -------------------------------
		//
		// DLSS accumulates history across frames and reprojects it with the motion vectors. At a cut
		// - a loading screen ending, an area change - there IS no meaningful previous frame, so the
		// vectors point at content that has nothing to do with what is on screen now. NVIDIA's answer
		// is `InReset`, which `EvaluateParams` has carried since this project was written, with the
		// comment "history discard (resolution change, cut)", and which NOTHING HAS EVER SET.
		//
		// Found 2026-09-03 on the Origins FSR-FG sibling and confirmed present in FOUR projects at
		// once. It is B23's shape exactly: a stub that is safe when empty is a stub nobody notices is
		// empty. The symptom is a one-frame ghost at every transition, which reads as the upscaler
		// being flaky and gets blamed on the preset.
		//
		// ⚠ THIS SETS A PER-EVALUATE FLAG ON AN EXISTING FEATURE. It never creates or destroys one -
		// a distinction that matters wherever the enable/disable path (which IS feature
		// create/destroy) has been the unstable one.
		//
		// The signal is free and lands on the RIGHT FRAME: `s_resolved_shadow` already holds this
		// draw's whole TAA constant buffer, so there is no readback, no latency and no new GPU work.
		// A cut detector even one frame late has missed the only frame it was for.
		//
		// 🔴 THE DETECTOR IS DELIBERATELY INERT ON THIS GAME, AND THAT IS NOT AN OVERSIGHT.
		//
		// The Assassin's Creed siblings key on f[28..31] = MaxViewDepthParams, confirmed there from
		// each game's own shader disassembly. Wildlands is a DIFFERENT ENGINE with a DIFFERENT
		// cbuffer: 80 floats rather than 32, jitter at [48..49] rather than [12..13], and no field
		// yet known to be a per-scene constant. Porting the AC indices here would be exactly the
		// mistake methodology §21 is about - inheriting a constant instead of the method that
		// produced it - and it would fire on whatever those floats happen to mean in this engine.
		//
		// So this ships as the CHURN PROFILE ONLY: it measures, reports, and changes nothing. One
		// session of the `SCENE CUTS 0 | cb churn: fN=...` line names the right floats here, and then
		// k_cut_first/k_cut_count below can be filled in and the fix switches on. Look for fields that
		// change 1-2 times at a transition and ZERO times otherwise; on the AC sibling two floats out
		// of thirty-two qualified, two changed every frame, and four were motion-correlated.
		//
		// f[48..49] is SubPixelJitter and f[50..51] the previous frame's bias; both change every frame
		// by design and are excluded.
		// ═══════════════════════════════════════════════════════════════════════════════════════
		// ARMED 2026-09-07, AND NOT BY THE ROUTE THE COMMENT ABOVE PLANNED. Read that first, then
		// this: the churn profile ran, and its answer was that THE PLAN CANNOT WORK ON THIS GAME.
		//
		// Run 5's profile: `SCENE CUTS 0 | cb churn: f52=1 f57=1 f62=3 f63=3`. Four floats, and the
		// TAA's own disassembly says what all four are:
		//
		//     44..47   1/renderSize, renderSize
		//     48..51   sub-pixel jitter, previous-frame UV bias        (excluded by design)
		//     52..67   cb5[13],[14],[15],[16] = THE PREVIOUS VIEW-PROJECTION MATRIX
		//     68       previous-frame horizontal UV scale
		//     72,73    the game's own blend weights
		//
		// f52, f57, f62 and f63 are all MATRIX ELEMENTS - camera state, changing whenever the view
		// moves. **This cbuffer contains no per-scene constant at all**, so the AC siblings'
		// f[28..31] MaxViewDepthParams has no analogue here and no index range can be filled in.
		// ARCHITECTURE question 10 closes NO, with a reason rather than a shrug.
		//
		// 🔴 BUT THE MATRIX IS ITSELF THE SIGNAL, AND A BETTER ONE THAN AN INDEX WOULD HAVE BEEN.
		//
		// A scene cut is a camera DISCONTINUITY. Normal motion moves the view a little per frame;
		// a fast travel or a menu->gameplay transition moves it arbitrarily far. So instead of
		// asking WHICH float changed, ask HOW FAR the reprojection moved - which is a question
		// about the matrix as a whole and is meaningful in any engine that has one.
		//
		// The predicate is deliberately the SAME ONE mv_compose.hlsl already applies per pixel:
		//
		//     if (any(abs(mv_out) > 1.0))   // one full screen of motion in a frame is not motion
		//
		// applied CPU-side to one representative point. If the screen centre at mid-depth would
		// reproject more than a full screen away, every pixel's history is meaningless and NGX
		// should be told to discard it. One constant, and it means the same thing on both sides of
		// the CPU/GPU boundary - which is the property the AC indices did not have.
		//
		// ⚠ Uses the SAME rows the shader uses (13, 14, 16 -> prev clip x, y, w) and the same dot
		// products, so if this is wrong the shader is wrong too and the picture would already say
		// so. Row 15 is the Z row: the engine fills it, this TAA never reads it, and neither do we.
		constexpr size_t k_row_x = 13, k_row_y = 14, k_row_w = 16;

		// One full screen, matching mv_compose's backstop exactly. Not tuned - derived.
		constexpr float k_cut_uv_threshold = 1.0f;

		// A cut reset costs one frame of accumulated history. Firing it wrongly during gameplay is
		// a visible quality drop, so the detector is rate-limited: whatever it thinks, at most one
		// reset per this many frames. At a real transition one reset is all that is wanted anyway,
		// and the limiter turns "the threshold is slightly wrong" from a stutter into a log line.
		constexpr uint32_t k_cut_min_frame_gap = 30;
		uint32_t              s_last_cut_frame = 0;
		std::atomic<uint32_t> s_cuts_suppressed { 0 };
		float                 s_prev_shadow[shaders::k_taa_cb_floats] = {};
		bool                  s_prev_shadow_valid = false;
		std::atomic<uint32_t> s_scene_cuts { 0 };

		// Per-float tally of "changed materially this frame", reported periodically. This is what
		// makes the detector PORTABLE: the indices above are this game's, and on the next title they
		// will be different (methodology §21). One session of this profile names the right floats
		// instead of an argument doing it - measured on the Origins sibling, two floats of
		// thirty-two were clean, two changed every single frame, and four were motion-correlated.
		std::atomic<uint32_t> s_float_changes[shaders::k_taa_cb_floats] = {};

		bool materially_different(float a, float b)
		{
			const float d = fabsf(a - b);
			const float ma = fabsf(a), mb = fabsf(b);
			const float m = ma > mb ? ma : mb;
			return d > 1e-3f && d > m * 1e-3f;  // an absolute floor AND a relative test
		}

		// Render/recording thread only, exactly like the `s_resolved_shadow` it reads - so it
		// inherits that shadow's threading assumption and needs no synchronisation of its own.
		bool detect_scene_cut(const float *shadow)
		{
			if (!s_prev_shadow_valid)
			{
				std::memcpy(s_prev_shadow, shadow, sizeof(s_prev_shadow));
				s_prev_shadow_valid = true;
				return false;  // nothing to compare against; the first frame is not a cut
			}

			// The churn profile STAYS. It is what proved the index approach impossible here, and on
			// the next title it is the first thing anyone will want. It measures and gates nothing.
			for (size_t i = 0; i < shaders::k_taa_cb_floats; ++i)
			{
				if (i == shaders::k_jitter_float_x || i == shaders::k_jitter_float_y || i == 50 || i == 51)
					continue;
				if (materially_different(shadow[i], s_prev_shadow[i]))
					s_float_changes[i].fetch_add(1, std::memory_order_relaxed);
			}

			// ---- the cut test: how far did the reprojection move, not which float changed -------
			//
			// The screen centre at mid-depth. ndc.xy = 0 is the centre; z = 0.5 is mid-range under
			// this game's reversed-Z (the value only has to be the SAME on both sides - it is a
			// probe point, not a measurement of the scene), w = 1 so the rows' .w terms contribute
			// their translation exactly as they do in the shader.
			const float ndc[4] = { 0.0f, 0.0f, 0.5f, 1.0f };

			const auto reproject = [&ndc](const float *m, float &u, float &v) -> bool
			{
				const auto dot4 = [&ndc](const float *row)
				{
					return ndc[0] * row[0] + ndc[1] * row[1] + ndc[2] * row[2] + ndc[3] * row[3];
				};
				const float px = dot4(m + k_row_x * 4);
				const float py = dot4(m + k_row_y * 4);
				const float pw = dot4(m + k_row_w * 4);
				// The same guard WL-011 put in the shader, for the same reason: a non-positive w is
				// behind the camera and the divide is meaningless. "Cannot be evaluated" is not the
				// same as "no cut", so it is reported separately rather than folded into false.
				if (pw <= 0.0f)
					return false;
				u = px / pw;
				v = py / pw;
				return true;
			};

			float u_now = 0.0f, v_now = 0.0f, u_prev = 0.0f, v_prev = 0.0f;
			const bool ok_now  = reproject(shadow, u_now, v_now);
			const bool ok_prev = reproject(s_prev_shadow, u_prev, v_prev);

			bool  cut  = false;
			float moved = 0.0f;
			if (ok_now && ok_prev)
			{
				const float du = fabsf(u_now - u_prev);
				const float dv = fabsf(v_now - v_prev);
				moved = du > dv ? du : dv;
				cut   = moved > k_cut_uv_threshold;
			}
			else
			{
				// A w that flipped sign IS a discontinuity - the camera crossed its own near plane
				// between two frames, which no continuous motion does at any plausible frame rate.
				cut   = (ok_now != ok_prev);
				moved = -1.0f;  // "not measurable", distinguishable from a measured 0
			}

			// Rate limit, and say so when it bites. A suppressed cut is not a non-cut: if this
			// counter is ever large, the threshold is wrong and the log says which way.
			const uint32_t frame = status::frames.load(std::memory_order_relaxed);
			if (cut && s_last_cut_frame != 0 && frame - s_last_cut_frame < k_cut_min_frame_gap)
			{
				cut = false;
				s_cuts_suppressed.fetch_add(1, std::memory_order_relaxed);
			}
			if (cut)
			{
				s_last_cut_frame = frame;
				// Always-on and one line per cut. At a transition this should appear ONCE; if it
				// appears while walking, the threshold is wrong and this is the evidence.
				log::write("dlss: SCENE CUT at frame %u - the view centre reprojects %.2f screens "
				           "away (threshold %.2f). Telling NGX to discard its history.",
					frame, moved, k_cut_uv_threshold);
			}

			std::memcpy(s_prev_shadow, shadow, sizeof(s_prev_shadow));
			if (cut)
				s_scene_cuts.fetch_add(1, std::memory_order_relaxed);
			return cut;
		}

		// Resolves the jitter this TAA draw will actually be rendered with. Returns true when it
		// came from the bound buffer's own shadow, false when it fell back to the newest validated
		// value from any object (which is one frame's worth of error, not garbage).
		bool resolve_jitter(command_list *cmd_list, float &out_x, float &out_y, bool &out_scene_cut)
		{
			out_scene_cut = false;
			out_x = s_global_jitter_x.load(std::memory_order_relaxed);
			out_y = s_global_jitter_y.load(std::memory_order_relaxed);

			if (!is_d3d11(cmd_list))
				return false;

			auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native());
			if (ctx == nullptr)
				return false;

			ID3D11Buffer *cb = nullptr;
			ctx->PSGetConstantBuffers(shaders::k_taa_cb_temporal, 1, &cb);
			if (cb == nullptr)
			{
				s_jitter_unresolved.fetch_add(1, std::memory_order_relaxed);
				return false;
			}

			const uint64_t handle = reinterpret_cast<uint64_t>(cb);
			D3D11_BUFFER_DESC desc = {};
			cb->GetDesc(&desc);
			cb->Release(); // the value is an identity token from here on, never dereferenced

			// Teach the Map hook what a TAA cbuffer looks like. Until this fires, adoption is off
			// and nothing is shadowed - which is why the very first capture always falls back.
			s_taa_cb_bytewidth.store(desc.ByteWidth, std::memory_order_relaxed);

			const int slot = watched_slot_insert(handle, desc.ByteWidth);

			// Liveness proof: a diagnostic must be able to tell "never written" apart from
			// "written, and the value really is zero".
			if (slot < 0 || s_watched[slot].generation.load(std::memory_order_acquire) == 0)
			{
				s_jitter_unresolved.fetch_add(1, std::memory_order_relaxed);
				return false;
			}

			std::memcpy(s_resolved_shadow, s_watched[slot].shadow, sizeof(s_resolved_shadow));

			// Same shadow, same frame, no extra cost - see the note above detect_scene_cut.
			out_scene_cut = detect_scene_cut(s_resolved_shadow);

			// cb5[12].xy = floats [48][49] = SubPixelJitter, ALREADY IN PIXELS. Read off the game's
			// own TAA disassembly, whose first instruction is
			//
			//   mad r0.yz, cb5[11].zzwz, v1.xxyx, -cb5[12].xxyx      // pixel = uv * size - jitter
			//
			// so the units are pixels and the sign is DLSS's. Do NOT apply a UV->pixel conversion
			// here; doing so was a real shipped bug on the Origins project, and the shape of that
			// one instruction is exactly what rules it out.
			//
			// looks_like_taa_cbuffer() has already validated the surrounding layout - the two
			// dimensions and both reciprocals - before any value reaches here, so a cbuffer that
			// had moved would fall back rather than feed garbage. The `jitter own=/fallback=`
			// counters in the periodic report are what confirm it in the field.
			out_x = s_resolved_shadow[shaders::k_jitter_float_x];
			out_y = s_resolved_shadow[shaders::k_jitter_float_y];

			// What the value IS, not only that we got one. See s_jitter_absmax: `own=N` with a flat
			// 0.000 magnitude is a measurement that this game does not jitter, and that is a finding
			// rather than a null - it would mean DLSS has no sub-pixel pattern to reconstruct from and
			// the mod is a temporal denoiser. Reporting the count without the value cannot say which.
			s_jitter_last_x.store(out_x, std::memory_order_relaxed);
			s_jitter_last_y.store(out_y, std::memory_order_relaxed);
			const float mag = (out_x < 0.0f ? -out_x : out_x) > (out_y < 0.0f ? -out_y : out_y)
				? (out_x < 0.0f ? -out_x : out_x) : (out_y < 0.0f ? -out_y : out_y);
			if (mag > s_jitter_absmax.load(std::memory_order_relaxed))
				s_jitter_absmax.store(mag, std::memory_order_relaxed);
			{
				const uint32_t at = s_jitter_ring_count.fetch_add(1, std::memory_order_relaxed) % k_jitter_ring;
				s_jitter_ring_x[at].store(out_x, std::memory_order_relaxed);
				s_jitter_ring_y[at].store(out_y, std::memory_order_relaxed);
			}
			s_prev_bias_x.store(s_resolved_shadow[50], std::memory_order_relaxed);
			s_prev_bias_y.store(s_resolved_shadow[51], std::memory_order_relaxed);
			s_prev_bias_valid.store(true, std::memory_order_release);
			s_jitter_x.store(out_x, std::memory_order_relaxed);
			s_jitter_y.store(out_y, std::memory_order_relaxed);
			s_jitter_resolved.fetch_add(1, std::memory_order_relaxed);

			// ---- [Debug] DumpCBuffers=N: print the resolved buffer, N times ------------------
			//
			// The instrument that would have found the jitter offset if the bytecode had not been
			// available, and the instrument that CHECKS it now that it is. It costs nothing when
			// the key is 0, which is what ships.
			//
			// Print the whole 320 bytes rather than the six floats we read: a diagnostic that only
			// shows the field you already believe in cannot tell you that you are reading the wrong
			// one. Across consecutive frames the jitter pair is identifiable by inspection - it is
			// the only sub-pixel value that MOVES every frame - so this closes the question from a
			// log even on a future patch that shifts the layout.
			if (const int want = config::dump_cbuffers(); want > 0)
			{
				const uint32_t n = s_cbuffer_dumps.fetch_add(1, std::memory_order_relaxed);
				if (n < static_cast<uint32_t>(want))
				{
					log::write("cbdump: TAA b%u frame %u  size=%.0fx%.0f inv=%.6f/%.6f  JITTER=%.5f/%.5f  prevBias=%.6f/%.6f",
						shaders::k_taa_cb_temporal, n,
						static_cast<double>(s_resolved_shadow[shaders::k_render_size_float]),
						static_cast<double>(s_resolved_shadow[shaders::k_render_size_float + 1]),
						static_cast<double>(s_resolved_shadow[shaders::k_render_inv_float]),
						static_cast<double>(s_resolved_shadow[shaders::k_render_inv_float + 1]),
						static_cast<double>(out_x), static_cast<double>(out_y),
						static_cast<double>(s_resolved_shadow[50]),
						static_cast<double>(s_resolved_shadow[51]));

					for (uint32_t base = 0; base < k_taa_cb_floats; base += 4)
						log::write("cbdump:   cb5[%2u] = % .6f % .6f % .6f % .6f", base / 4,
							static_cast<double>(s_resolved_shadow[base + 0]),
							static_cast<double>(s_resolved_shadow[base + 1]),
							static_cast<double>(s_resolved_shadow[base + 2]),
							static_cast<double>(s_resolved_shadow[base + 3]));
				}
			}

			return true;
		}

		// ---- the TAA draw, described once, from the bindings themselves --------------------------
		//
		// Everything in shaders.h came out of `recon/shader_B7909055.asm` and a trace of ONE frame
		// on ONE machine at ONE resolution. This prints what is actually bound on the user's
		// machine, once, so that a mismatch is a line in the log rather than an image artifact
		// nobody can attribute. It is the cheapest possible check on the entire recon and it runs
		// whether DLSS is enabled or not.
		void log_taa_topology_once(ID3D11DeviceContext *ctx)
		{
			static std::atomic<bool> done { false };
			bool expected = false;
			if (ctx == nullptr || !done.compare_exchange_strong(expected, true))
				return;

			log::write("taa: first draw seen - describing what the game has bound");
			log::write("taa:   context is %s",
				ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? "IMMEDIATE (evaluate runs inline)"
				                                                 : "DEFERRED (evaluate is displaced)");

			ID3D11ShaderResourceView *srv[shaders::k_taa_srv_count] = {};
			ctx->PSGetShaderResources(0, shaders::k_taa_srv_count, srv);
			static const char *const role[shaders::k_taa_srv_count] =
				{ "colour (+alpha = velocity flag)", "prev colour", "DEPTH (reversed-Z)",
				  "history", "prev pre-TAA colour", "MOTION (dynamic objects only)" };
			for (uint32_t i = 0; i < shaders::k_taa_srv_count; ++i)
			{
				if (srv[i] == nullptr) { log::write("taa:   t%u = <nothing bound>  %s", i, role[i]); continue; }
				ComPtr<ID3D11Resource>  res;
				ComPtr<ID3D11Texture2D> tex;
				srv[i]->GetResource(&res);
				D3D11_TEXTURE2D_DESC d = {};
				if (res && SUCCEEDED(res.As(&tex)) && tex) tex->GetDesc(&d);
				log::write("taa:   t%u = %ux%u fmt=%u  %s", i, d.Width, d.Height,
					static_cast<uint32_t>(d.Format), role[i]);
				srv[i]->Release();
			}

			ID3D11RenderTargetView *rtv[2] = {};
			ctx->OMGetRenderTargets(2, rtv, nullptr);
			for (uint32_t i = 0; i < 2; ++i)
			{
				if (rtv[i] == nullptr) { log::write("taa:   RTV%u = <nothing bound>", i); continue; }
				ComPtr<ID3D11Resource>  res;
				ComPtr<ID3D11Texture2D> tex;
				rtv[i]->GetResource(&res);
				D3D11_TEXTURE2D_DESC d = {};
				if (res && SUCCEEDED(res.As(&tex)) && tex) tex->GetDesc(&d);
				log::write("taa:   RTV%u = %ux%u fmt=%u  (the shader writes both identically)",
					i, d.Width, d.Height, static_cast<uint32_t>(d.Format));
				rtv[i]->Release();
			}

			ID3D11Buffer *cb[2] = {};
			ctx->PSGetConstantBuffers(shaders::k_taa_cb_global, 1, &cb[0]);
			ctx->PSGetConstantBuffers(shaders::k_taa_cb_temporal, 1, &cb[1]);
			const uint32_t slot_of[2] = { shaders::k_taa_cb_global, shaders::k_taa_cb_temporal };
			const char *const cb_role[2] = { "engine globals (cb1[160].x = U scale)",
			                                 "TemporalAA (sizes, JITTER, reprojection matrix)" };
			for (uint32_t i = 0; i < 2; ++i)
			{
				if (cb[i] == nullptr) { log::write("taa:   b%u = <nothing bound>  %s", slot_of[i], cb_role[i]); continue; }
				D3D11_BUFFER_DESC bd = {};
				cb[i]->GetDesc(&bd);
				log::write("taa:   b%u = %u bytes  %s  (recon expected %s)", slot_of[i], bd.ByteWidth, cb_role[i],
					i == 0 ? "3008" : "320");
				cb[i]->Release();
			}
		}

		bool on_draw_common(command_list *cmd_list, const vignette::DrawArgs &args)
		{
			DLSS_TRACE("draw");
			s_draw_events[volume_lane()].fetch_add(1, std::memory_order_relaxed);
			// P4-016: how much of the game's own recording overlaps a Reflex sleep. One relaxed
			// load; see reflex.h for what the number answers.
			reflex::note_event();
			// The hot path, in full. Everything else in this file hangs off this one compare.
			auto *data = cmd_list->get_private_data<CommandListData>();
			if (data == nullptr || data->current_pixel_shader == shaders::Kind::none)
				return false;

			// The vignette fix: the tonemap that bakes the vignette into the TAA input is issued by us with the
			// exponent zeroed while DLSS runs; the caller skips the original. Never reaches the code below.
			if (data->current_pixel_shader == shaders::Kind::tonemap)
			{
				if (!is_d3d11(cmd_list))
					return false;
				return vignette::on_draw(reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native()), args);
			}

			// Deferred-ness is measured HERE for EVERY matched draw, not just the TAA one. In run 5
			// it was only measured on the TAA branch, so composite lines printed the struct's
			// default and read as "(immediate)" when nothing had been measured at all - a
			// diagnostic reporting a value it never took.
			if (!data->context_type_known && is_d3d11(cmd_list))
			{
				if (auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native()); ctx != nullptr)
				{
					data->is_deferred        = (ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);
					data->context_type_known = true;
				}
			}

			if (data->current_pixel_shader == shaders::Kind::taa)
			{
				s_taa_draws_this_frame.fetch_add(1, std::memory_order_relaxed);
				s_taa_draws_total.fetch_add(1, std::memory_order_relaxed);
				data->carries_taa = true;

				// ONE CAPTURE PER FRAME, PER LIST. See CommandListData::taa_captured_frame for why
				// this is a frame stamp and not the bool the Odyssey source had.
				//
				// Wildlands issues one TAA draw a frame, so in practice this never fires. If a
				// variant set ever does appear, the later draws are skipped without capturing
				// again: they would resolve the game's own TAA over the target we are about to
				// deliver into, and capturing again would drive the DLSS history more than once
				// per frame.
				const uint32_t frame_stamp = status::frames.load(std::memory_order_relaxed) + 1;
				if (data->taa_captured_frame == frame_stamp)
				{
					s_taa_draws_skipped.fetch_add(1, std::memory_order_relaxed);
					return true;
				}

				if (is_d3d11(cmd_list))
					log_taa_topology_once(reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native()));

				float jitter_x = 0.0f, jitter_y = 0.0f;
				bool scene_cut = false;
				const bool jitter_valid = resolve_jitter(cmd_list, jitter_x, jitter_y, scene_cut);

				if (is_d3d11(cmd_list))
				{
					auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native());
					const bool captured = capture::capture_taa_draw(cmd_list, ctx, jitter_x, jitter_y, jitter_valid, scene_cut);

					// Skip the game's own TAA resolve once we have captured its inputs. DLSS is
					// replacing that pass, so running it too is a whole full-screen temporal
					// resolve per frame whose result we then overwrite.
					//
					// It was deliberately left running through P3-018 because delivery was
					// unproven, and a skipped draw with a failed delivery leaves the previous
					// frame's content in the target. Delivery is now proven on runs 12, 13 and 14
					// - captured == evaluated == delivered at every interval, with the composite
					// confirmed to sample the texture we wrote.
					//
					// The gate stays positive and per-draw: skip ONLY when this specific capture
					// returned true. Every failure path inside capture_taa_draw returns false and
					// the game renders its own frame, which is the whole fail-toward-vanilla
					// contract.
					//
					// On Wildlands the skip is load-bearing rather than an optimisation. The
					// evaluate runs INLINE, on this same immediate context, immediately after the
					// capture, and delivers into the two render targets this draw was about to
					// write. Letting the game's resolve run as well would simply overwrite our
					// result with its own.
					if (captured)
					{
						data->taa_captured_frame = frame_stamp;
						s_taa_draws_skipped.fetch_add(1, std::memory_order_relaxed);
						return true;
					}
				}
			}
			else
			{
				s_composite_draws_this_frame.fetch_add(1, std::memory_order_relaxed);
				if (data->current_pixel_shader == shaders::Kind::upscale_blit)
					s_blit_draws_this_frame.fetch_add(1, std::memory_order_relaxed);
				data->carries_composite = true;
				// Phase 4 recon. The scene this draw samples and the target it writes are both final
				// at draw time, which is the only moment they can be read - by the time the list
				// executes, the bindings live inside it and nothing can be queried.
				//
				// t0 is the only SRV 0x4671BB12 has: its entire body is one `sample`. The engine
				// runs it several times a frame for unrelated jobs (post output -> UI layer, UI
				// layer -> swapchain, a 256x256 render-to-texture on a deferred list), so the hash
				// alone identifies nothing. note_composite_draw does the identification, from what
				// is sampled and what is drawn into; every other instance falls through it as "no
				// usable relationship" and is left completely alone.
				if (is_d3d11(cmd_list))
				{
					auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native());
					if (ctx != nullptr)
					{
						ComPtr<ID3D11ShaderResourceView> srv_scene;
						ComPtr<ID3D11RenderTargetView>   rtv;
						ctx->PSGetShaderResources(shaders::k_composite_srv_scene, 1, srv_scene.GetAddressOf());
						ctx->OMGetRenderTargets(1, rtv.GetAddressOf(), nullptr);

						if (srv_scene && rtv)
						{
							ComPtr<ID3D11Resource> scene_res, rt_res;
							srv_scene->GetResource(&scene_res);
							rtv->GetResource(&rt_res);

							ComPtr<ID3D11Texture2D> rt_tex;
							if (rt_res && SUCCEEDED(rt_res.As(&rt_tex)) && rt_tex && scene_res)
							{
								D3D11_TEXTURE2D_DESC rd = {};
								rt_tex->GetDesc(&rd);

								// 🔴 THE REDIRECT, AND WHICH PASS GETS IT IS THE WHOLE OF PHASE 4.
								//
								// Two shaders reach this branch and they are not interchangeable:
								//
								//   0xC07F32E0  the pass that STRETCHES the frame. Its t0 is what
								//              Phase 4 replaces with a display-resolution DLSS
								//              result, so the sampler's blow-up collapses to a 1:1
								//              sample. upscale_at_blit does the identification on
								//              seven positive conditions and runs the evaluate right
								//              here, because this is the only site where the
								//              finished render-res frame exists.
								//
								//   0x4671BB12  a one-instruction copy the engine reuses for
								//              several unrelated jobs, one of which is the final
								//              blit of the UI-composited image into the swapchain.
								//              Runs 1 and 3 proved it never scales on this game
								//              (`larger=0` all session). It stays matched purely so
								//              note_composite_draw's counters keep watching the
								//              pipeline's shape, and it is never redirected.
								//
								// Null from either means "leave this draw completely alone", which
								// is every failure path and therefore the fail-toward-vanilla one.
								ID3D11ShaderResourceView *upscaled = nullptr;
								if (data->current_pixel_shader == shaders::Kind::upscale_blit)
									upscaled = capture::upscale_at_blit(ctx, scene_res.Get(), rd.Width, rd.Height);
								else
									upscaled = capture::note_composite_draw(scene_res.Get(), rd.Width, rd.Height);

								if (upscaled != nullptr)
								{
									ctx->PSSetShaderResources(shaders::k_composite_srv_scene, 1, &upscaled);
									s_composite_redirected.fetch_add(1, std::memory_order_relaxed);
								}
							}
						}
					}
				}
			}

			// Phase 1 changes nothing. Returning false lets the game's own draw proceed.
			return false;
		}

		// ---- which ReShade event the TAA actually arrives on --------------------------------------
		//
		// Odyssey's TAA is a DrawInstancedIndirect and reaches an add-on ONLY through
		// `draw_or_dispatch_indirect`; Wildlands' is a plain non-indexed Draw(6) and reaches it
		// through `draw`. Subscribing to the wrong one makes the frame's most important draw
		// INVISIBLE, and an invisible draw is indistinguishable in a log from a wrong shader hash,
		// from DLSS being switched off, and from the game not having TAA enabled at all.
		//
		// So all three routes stay subscribed and each one COUNTS its TAA hits separately. That
		// turns the ambiguous "TAA draws/frame = 0.00" into a statement about which of those four
		// things happened, for the price of one relaxed increment on the ~1 draw a frame that
		// matches. Once the field data says `via draw` is the only non-zero column - and it will,
		// because the disassembly says so - dropping the other two subscriptions becomes a change
		// with a measurement behind it rather than a guess. (`draw_indexed` alone is ~7 900 events
		// a frame here and `draw_or_dispatch_indirect` ~2 400, so it is worth doing eventually.)
		std::atomic<uint32_t> s_taa_via_draw     { 0 };
		std::atomic<uint32_t> s_taa_via_indexed  { 0 };
		std::atomic<uint32_t> s_taa_via_indirect { 0 };

		// Which route each MATCHED draw arrives on, for the TAA and for the upscale blit alike.
		//
		// The blit's half of this is Phase 5's safety catch. Run 1 settled that the TAA is a plain
		// non-indexed Draw - `TAA via draw=120 indexed=0 indirect=0`, twice over now - which makes
		// dropping the `draw_indexed` subscription this add-on's single largest available saving:
		// the game issues ~8 900 draws a frame and essentially all of them are indexed, and
		// subscribing to an event is what makes ReShade intercept it process-wide.
		//
		// But Phase 4's consumer is a DIFFERENT draw, and nothing has ever measured which route IT
		// arrives on. Dropping `draw_indexed` while 0xC07F32E0 comes through it would make the
		// upscaling pass invisible - silently, and only once Phase 4 was built, which is the worst
		// possible moment to find out. One counter now answers it for free.
		shaders::Kind bound_kind(command_list *cmd_list)
		{
			auto *data = cmd_list->get_private_data<CommandListData>();
			return data != nullptr ? data->current_pixel_shader : shaders::Kind::none;
		}

		std::atomic<uint32_t> s_blit_via_draw     { 0 };
		std::atomic<uint32_t> s_blit_via_indexed  { 0 };
		std::atomic<uint32_t> s_blit_via_indirect { 0 };

		void note_route(command_list *cmd_list, std::atomic<uint32_t> &taa_route,
			std::atomic<uint32_t> &blit_route)
		{
			switch (bound_kind(cmd_list))
			{
			case shaders::Kind::taa:          taa_route.fetch_add(1, std::memory_order_relaxed);  break;
			case shaders::Kind::upscale_blit: blit_route.fetch_add(1, std::memory_order_relaxed); break;
			default: break;
			}
		}

		// ---- PHASE 4 RECON: the scan --------------------------------------------------------------
		//
		// OFF unless `[Debug] ScanScaling=1`, and inert even then until the game is actually
		// rendering below its display resolution. Reports and changes nothing.
		//
		// The test is the one property an upscaling pass cannot hide: it writes a target strictly
		// bigger than something it reads. Stated that way it needs no knowledge of the engine, no
		// shader hash and no guess about which slot the scene arrives on.
		//
		// Order matters for cost. The render-target query runs first and rejects almost everything -
		// in a reduced-resolution frame nearly every draw writes a render-res target - so the eight
		// shader-resource queries only happen for draws that already write display-res.
		bool scan_upscaling_enabled()
		{
			if (!config::scan_scaling())
				return false;
			if (s_scan_findings.load(std::memory_order_relaxed) >= k_scan_max_findings)
				return false;

			const uint32_t rw = status::render_width.load(std::memory_order_relaxed);
			const uint32_t dw = status::display_width.load(std::memory_order_relaxed);
			const uint32_t rh = status::render_height.load(std::memory_order_relaxed);
			const uint32_t dh = status::display_height.load(std::memory_order_relaxed);
			if (rw == 0 || dw == 0 || (rw >= dw && rh >= dh))
				return false;   // Resolution Scale is 1.0 - there is no such pass to find

			// Per-frame budget, reset by observing the frame counter move. A mistaken gate costs a
			// bounded number of COM calls rather than an unbounded one.
			static std::atomic<uint32_t> s_scan_frame { 0 };
			const uint32_t frame = status::frames.load(std::memory_order_relaxed);
			if (s_scan_frame.exchange(frame, std::memory_order_relaxed) != frame)
				s_scan_probes_this_frame.store(0, std::memory_order_relaxed);

			return s_scan_probes_this_frame.fetch_add(1, std::memory_order_relaxed)
			       < k_scan_probes_per_frame;
		}

		// log::once keys on a string and returns nothing, so the findings budget needs its own
		// record of what has already been reported - otherwise every frame would count the same
		// pass again and the scan would switch itself off after eight frames.
		std::atomic<uint64_t> s_scan_reported[k_scan_max_findings] = {};

		// "Strictly smaller in both axes" is a necessary condition for an upscaling source and
		// nowhere near a sufficient one: a 4x4 colour-grading LUT and a 64x64 noise texture are
		// both strictly smaller than a 3440x1440 target, and a draw's SRV slots keep whatever the
		// PREVIOUS draw left bound whether this shader reads them or not. Run 2 spent 8 of its 10
		// finding slots on exactly that, in the first two seconds, and then stopped looking.
		//
		// So bound the RATIO as well. Nothing upscales by more than 4x per axis - DLSS's own most
		// aggressive mode is 3x, and a game's resolution slider bottoms out well above that - while
		// every stale-binding false positive in run 2 was smaller than 1/25th. One multiply.
		constexpr uint32_t k_scan_max_ratio = 4;

		bool plausible_scaling_source(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h)
		{
			if (src_w == 0 || src_h == 0)                     return false;
			if (dst_w <= src_w || dst_h <= src_h)             return false;
			if (src_w * k_scan_max_ratio < dst_w)             return false;
			if (src_h * k_scan_max_ratio < dst_h)             return false;
			return true;
		}

		void report_scaling_pass(const char *stage, uint32_t crc, uint64_t handle, uint32_t slot,
			uint32_t src_w, uint32_t src_h, uint32_t src_fmt,
			uint32_t dst_w, uint32_t dst_h, uint32_t dst_fmt)
		{
			char key[96];
			std::snprintf(key, sizeof(key), "scale-%s-%08X-%u-%ux%u-%ux%u",
				stage, crc, slot, src_w, src_h, dst_w, dst_h);

			// FNV-1a over the same string the log is keyed on, so the two agree by construction.
			uint64_t fingerprint = 1469598103934665603ull;
			for (const char *c = key; *c != 0; ++c)
				fingerprint = (fingerprint ^ static_cast<uint8_t>(*c)) * 1099511628211ull;
			if (fingerprint == 0)
				fingerprint = 1;

			for (auto &seen : s_scan_reported)
			{
				uint64_t expected = 0;
				if (seen.load(std::memory_order_acquire) == fingerprint)
					return;                                   // already reported
				if (seen.compare_exchange_strong(expected, fingerprint))
					break;                                    // claimed an empty slot: report it
			}

			s_scan_findings.fetch_add(1, std::memory_order_relaxed);

			log::once(key,
				"SCALING %s: shader 0x%08X (handle 0x%llX) reads slot %u %ux%u fmt=%u"
				" -> writes %ux%u fmt=%u   <== py -3 tools/extract-shaders.py 0x%08X",
				stage, crc, static_cast<unsigned long long>(handle), slot,
				src_w, src_h, src_fmt, dst_w, dst_h, dst_fmt, crc);
		}

		void scan_draw_for_scaling(command_list *cmd_list, CommandListData *data)
		{
			if (!is_d3d11(cmd_list))
				return;
			auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native());
			if (ctx == nullptr)
				return;

			ComPtr<ID3D11RenderTargetView> rtv;
			ctx->OMGetRenderTargets(1, rtv.GetAddressOf(), nullptr);
			if (!rtv)
				return;

			ComPtr<ID3D11Resource>  rt_res;
			ComPtr<ID3D11Texture2D> rt_tex;
			rtv->GetResource(&rt_res);
			if (!rt_res || FAILED(rt_res.As(&rt_tex)) || !rt_tex)
				return;

			D3D11_TEXTURE2D_DESC rd = {};
			rt_tex->GetDesc(&rd);

			// The cheap rejection. Anything not writing at least as wide as the display cannot be the
			// pass that brings the frame back up to it.
			const uint32_t dw = status::display_width.load(std::memory_order_relaxed);
			const uint32_t dh = status::display_height.load(std::memory_order_relaxed);
			if (rd.Width < dw || rd.Height < dh)
				return;

			s_scan_candidates.fetch_add(1, std::memory_order_relaxed);

			ID3D11ShaderResourceView *srvs[8] = {};
			ctx->PSGetShaderResources(0, 8, srvs);

			const uint32_t crc = shader_hash_of(data->current_pixel_pipeline);

			for (uint32_t i = 0; i < 8; ++i)
			{
				if (srvs[i] == nullptr)
					continue;

				ComPtr<ID3D11Resource>  src_res;
				ComPtr<ID3D11Texture2D> src_tex;
				srvs[i]->GetResource(&src_res);
				if (src_res && SUCCEEDED(src_res.As(&src_tex)) && src_tex)
				{
					D3D11_TEXTURE2D_DESC sd = {};
					src_tex->GetDesc(&sd);
					if (plausible_scaling_source(sd.Width, sd.Height, rd.Width, rd.Height))
						report_scaling_pass("DRAW", crc, data->current_pixel_pipeline, i,
							sd.Width, sd.Height, static_cast<uint32_t>(sd.Format),
							rd.Width, rd.Height, static_cast<uint32_t>(rd.Format));
				}
				srvs[i]->Release();
			}
		}

		// The same question asked of compute. A resolution-scale upsample is as likely to be a
		// dispatch as a draw on an engine of this generation, and `dispatch` is not a route this mod
		// otherwise subscribes to - so without this the scan could come back empty and mean nothing.
		bool on_dispatch(command_list *cmd_list, uint32_t, uint32_t, uint32_t)
		{
			if (!scan_upscaling_enabled() || !is_d3d11(cmd_list))
				return false;

			auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native());
			if (ctx == nullptr)
				return false;

			ID3D11UnorderedAccessView *uav = nullptr;
			ctx->CSGetUnorderedAccessViews(0, 1, &uav);
			if (uav == nullptr)
				return false;

			D3D11_TEXTURE2D_DESC rd = {};
			{
				ComPtr<ID3D11Resource>  res;
				ComPtr<ID3D11Texture2D> tex;
				uav->GetResource(&res);
				uav->Release();
				if (!res || FAILED(res.As(&tex)) || !tex)
					return false;
				tex->GetDesc(&rd);
			}

			const uint32_t dw = status::display_width.load(std::memory_order_relaxed);
			const uint32_t dh = status::display_height.load(std::memory_order_relaxed);
			if (rd.Width < dw || rd.Height < dh)
				return false;

			s_scan_candidates.fetch_add(1, std::memory_order_relaxed);

			auto *data = cmd_list->get_private_data<CommandListData>();
			const uint64_t cs_handle = data != nullptr ? data->current_compute_pipeline : 0;
			const uint32_t cs_crc    = shader_hash_of(cs_handle);

			ID3D11ShaderResourceView *srvs[8] = {};
			ctx->CSGetShaderResources(0, 8, srvs);
			for (uint32_t i = 0; i < 8; ++i)
			{
				if (srvs[i] == nullptr)
					continue;
				ComPtr<ID3D11Resource>  src_res;
				ComPtr<ID3D11Texture2D> src_tex;
				srvs[i]->GetResource(&src_res);
				if (src_res && SUCCEEDED(src_res.As(&src_tex)) && src_tex)
				{
					D3D11_TEXTURE2D_DESC sd = {};
					src_tex->GetDesc(&sd);
					if (plausible_scaling_source(sd.Width, sd.Height, rd.Width, rd.Height))
						report_scaling_pass("DISPATCH", cs_crc, cs_handle, i,
							sd.Width, sd.Height, static_cast<uint32_t>(sd.Format),
							rd.Width, rd.Height, static_cast<uint32_t>(rd.Format));
				}
				srvs[i]->Release();
			}
			return false;
		}

		// A full-screen pass is a handful of vertices and one instance - the game's own TAA is a
		// plain Draw(6). Testing that before anything else keeps the Phase 4 scanner off the ~9 600
		// geometry draws a frame this game issues, and it is the reason the scan can afford to ask
		// D3D11 questions at all.
		inline void maybe_scan(command_list *cmd_list, uint32_t vertices, uint32_t instances)
		{
			if (vertices > 6 || instances != 1)
				return;
			if (!scan_upscaling_enabled())
				return;
			if (auto *data = cmd_list->get_private_data<CommandListData>(); data != nullptr)
				scan_draw_for_scaling(cmd_list, data);
		}

		bool on_draw(command_list *cmd_list, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex,
			uint32_t first_instance)
		{
			note_route(cmd_list, s_taa_via_draw, s_blit_via_draw);
			maybe_scan(cmd_list, vertex_count, instance_count);
			vignette::DrawArgs args;
			args.indexed        = false;
			args.count          = vertex_count;
			args.instances      = instance_count;
			args.start          = first_vertex;
			args.first_instance = first_instance;
			return on_draw_common(cmd_list, args);
		}

		bool on_draw_indexed(command_list *cmd_list, uint32_t index_count, uint32_t instance_count, uint32_t first_index,
			int32_t vertex_offset, uint32_t first_instance)
		{
			note_route(cmd_list, s_taa_via_indexed, s_blit_via_indexed);
			maybe_scan(cmd_list, index_count, instance_count);
			vignette::DrawArgs args;
			args.indexed        = true;
			args.count          = index_count;
			args.instances      = instance_count;
			args.start          = first_index;
			args.base_vertex    = vertex_offset;
			args.first_instance = first_instance;
			return on_draw_common(cmd_list, args);
		}

		// ---- WILDLANDS' TAA DOES NOT ARRIVE HERE, AND ODYSSEY'S ONLY ARRIVED HERE ---------------
		//
		// Odyssey issued its three TAA variants as `DrawInstancedIndirect` off a GPU-built tile
		// list. ReShade routes those to `draw_or_dispatch_indirect` and never to `draw` /
		// `draw_indexed` (d3d11_device_context.cpp: DrawInstancedIndirect -> indirect_command::draw),
		// so an add-on subscribed only to the latter two saw the frame's most important draw not at
		// all - and saw it as an ABSENCE, which reads exactly like a wrong shader hash.
		//
		// Wildlands is the other way round: `0xB7909055` is a plain non-indexed `Draw(6)` of a
		// two-triangle full-screen quad on the immediate context. `recon/shader_B7909055.asm` and
		// the trace's own `"indexed": false, "verts": 6` both say so.
		//
		// This subscription is therefore expected to fire for the TAA exactly zero times, and it is
		// kept only until one run's `taa via` counters say so out loud. That is roughly 2 400
		// ReShade event dispatches a frame spent buying a negative result, which is a fair price
		// once and a bad price forever.
		//
		// The type test is POSITIVE - only the two graphics kinds are forwarded. A compute dispatch
		// has no pixel shader of its own and could only ever match through a stale
		// `current_pixel_shader` left by an earlier graphics bind, and ReShade's own API allows an
		// `unknown` type; neither should reach the capture.
		bool on_draw_or_dispatch_indirect(command_list *cmd_list, indirect_command type, resource,
			uint64_t, uint32_t, uint32_t)
		{
			if (type != indirect_command::draw && type != indirect_command::draw_indexed)
				return false;

			note_route(cmd_list, s_taa_via_indirect, s_blit_via_indirect);

			// An indirect draw's arguments live in a GPU buffer we cannot reissue from, so the tonemap is never
			// patched on this route (it is a plain Draw(6), like the TAA): Kind::tonemap returns false here.
			if (auto *data = cmd_list->get_private_data<CommandListData>();
				data != nullptr && data->current_pixel_shader == shaders::Kind::tonemap)
				return false;
			return on_draw_common(cmd_list, vignette::DrawArgs{});
		}

		// ---- the jitter shadow ------------------------------------------------------------------------

		// Find only. Linear probing, bounded so a pathological table can never spin.
		int watched_slot(uint64_t handle)
		{
			size_t slot = watch_hash(handle);
			for (size_t probe = 0; probe < 16; ++probe, slot = (slot + 1) & k_watch_mask)
			{
				const uint64_t occupant = s_watched[slot].buffer.load(std::memory_order_acquire);
				if (occupant == handle)
					return static_cast<int>(slot);
				if (occupant == 0)
					return -1; // never-used slot ends the probe chain
				// A tombstone does NOT end it: the key we want may have been inserted past this
				// slot back when it was occupied. Stopping here would lose live entries.
			}
			return -1;
		}

		// Find or insert. Only ever called from the TAA draw, where b5 has just told us this
		// buffer genuinely feeds the pass - so the table only ever holds buffers we care about.
		int watched_slot_insert(uint64_t handle, uint32_t byte_width)
		{
			// Claim `slot` for `handle`, expecting it to currently hold `expected`. Returns false if
			// another thread got there first, in which case the caller keeps probing.
			const auto claim = [&](size_t slot, uint64_t expected) -> bool {
				if (!s_watched[slot].buffer.compare_exchange_strong(expected, handle))
					return false;
				s_watched[slot].byte_width = byte_width;
				s_watched[slot].mapped_ptr.store(nullptr, std::memory_order_release);
				s_watched[slot].generation.store(0, std::memory_order_release);
				const uint32_t n = s_watched_count.fetch_add(1, std::memory_order_acq_rel) + 1;
				if (n <= 8 || (n % 32) == 0)
					log::write("jitter: watching TAA cbuffer #%u (0x%llX, ByteWidth=%u)",
						n, static_cast<unsigned long long>(handle), byte_width);
				return true;
			};

			size_t slot = watch_hash(handle);
			// The first reclaimable slot seen on the way. It can only be taken once the whole chain
			// has been walked without finding `handle` already present - inserting a duplicate would
			// leave two entries for one buffer and a stale shadow reachable behind the fresh one.
			bool   have_tomb = false;
			size_t tomb_slot = 0;

			for (size_t probe = 0; probe < 16; ++probe, slot = (slot + 1) & k_watch_mask)
			{
				const uint64_t occupant = s_watched[slot].buffer.load(std::memory_order_acquire);

				if (occupant == handle)
					return static_cast<int>(slot);

				if (occupant == k_watch_tombstone && !have_tomb)
				{
					have_tomb = true;
					tomb_slot = slot;
					continue;
				}

				if (occupant == 0)
				{
					// Chain end: `handle` is definitely not in the table. Prefer the tombstone we
					// passed, so freed slots are reused and the chain stays short.
					if (have_tomb && claim(tomb_slot, k_watch_tombstone))
						return static_cast<int>(tomb_slot);
					if (claim(slot, 0))
						return static_cast<int>(slot);
					return -1; // lost both races; the next map on this buffer will retry
				}
			}

			// Walked the whole probe window without an empty slot. A tombstone is still a win.
			if (have_tomb && claim(tomb_slot, k_watch_tombstone))
				return static_cast<int>(tomb_slot);

			log::once("watch-probe-fail", "WARNING: TAA cbuffer watch table probe chain full - jitter may be missed");
			return -1;
		}

		// A freed buffer's address can be handed straight back to the next allocation, exactly as
		// with pipeline handles. Without this, a stale shadow would be served for an unrelated
		// buffer - the same class of bug the pipeline table already guards against.
		void on_destroy_resource(device *, resource res)
		{
			DLSS_TRACE("destroy_resource");
			log::once("h-destroy-resource", "handler reached: destroy_resource (first fire)");
			projcheck::forget(res.handle);   // WL-023: a recycled address must re-query its width

			const int slot = watched_slot(res.handle);
			if (slot < 0)
				return;

			// Order matters: retire the contents BEFORE the key, so the slot is never advertised as
			// reusable while a stale shadow or mapped pointer is still reachable through it.
			s_watched[slot].mapped_ptr.store(nullptr, std::memory_order_release);
			s_watched[slot].generation.store(0, std::memory_order_release);

			// Tombstone rather than zero. Zeroing would truncate any probe chain passing through
			// this slot and orphan the live entries behind it; leaving the key in place (as this
			// did until run 12) leaks the slot forever. The tombstone does neither: lookups probe
			// through it, insertions may take it back.
			uint64_t expected = res.handle;
			if (s_watched[slot].buffer.compare_exchange_strong(expected, k_watch_tombstone))
			{
				s_watched_count.fetch_sub(1, std::memory_order_acq_rel);
				s_watched_reclaimed.fetch_add(1, std::memory_order_relaxed);
			}
		}

		// The last byte the fingerprint and the prevBias probe read: cb5[12].zw ends at float 52.
		// A write that stops before it cannot be the TAA constants and is never copied.
		constexpr uint32_t k_fingerprint_reach_bytes = (shaders::k_jitter_float_y + 3) * sizeof(float);
		static_assert(k_fingerprint_reach_bytes == 208, "cb5[12] is bytes 192..208 in this layout");
		static_assert(k_fingerprint_reach_bytes <= k_taa_cb_floats * sizeof(float), "reach inside the shadow");

		// The one memcpy this add-on makes from a pointer the GAME owns, under a structured-
		// exception guard. Table-based SEH costs nothing on the path that does not fault; on the
		// path that does, the read is abandoned and counted, and the driver - which reads the same
		// bytes a few instructions later - gets to be the one that crashes, exactly as it would
		// have without this add-on installed. Fail toward vanilla. No C++ objects in here: MSVC
		// will not unwind them through __try.
		bool copy_from_game(void *dst, const void *src, size_t bytes) noexcept
		{
			__try
			{
				std::memcpy(dst, src, bytes);
				return true;
			}
			__except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
				? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
			{
				return false;
			}
		}

		// The one place a new set of TAA constants is taken in, whichever API delivered it.
		//
		// Called from the Unmap path with a still-live mapped pointer spanning the whole buffer,
		// and from the update paths with the caller's own staging memory. `avail` is the number of
		// bytes the CALLER guarantees are readable at `src` - the buffer's width for a map, the
		// write's own length for an update - and nothing here reads past it (WL-019).
		void absorb_taa_cbuffer_write(int slot, const void *src, uint32_t avail,
			std::atomic<uint32_t> &route, const char *via)
		{
			if (slot < 0 || src == nullptr)
				return;

			// Each buffer gets its OWN shadow: the engine reuses one cbuffer object for unrelated
			// data, so a single shared shadow captures whichever write happened last rather than the
			// one this frame's TAA draw will read.
			const size_t bytes = avail != 0
				? (avail < sizeof(s_watched[slot].shadow) ? avail : sizeof(s_watched[slot].shadow))
				: sizeof(s_watched[slot].shadow);

			// Too short to hold the fields the fingerprint reads: not this frame's constants,
			// whatever else it is, and not worth touching the game's memory for.
			if (bytes < k_fingerprint_reach_bytes)
			{
				s_cb_short_writes.fetch_add(1, std::memory_order_relaxed);
				log::once("cb-short-write",
					"jitter: a %u-byte write into a tracked cbuffer is shorter than the %u bytes the"
					" fingerprint reads - counted as `short`, never copied",
					static_cast<uint32_t>(bytes), k_fingerprint_reach_bytes);
				return;
			}

			// Write-combined memory: reads from a mapped pointer are uncached, so copy once, into a
			// local, and validate from there rather than reading it field by field.
			float candidate[k_taa_cb_floats] = {};
			if (!copy_from_game(candidate, src, bytes))
			{
				s_cb_copy_faults.fetch_add(1, std::memory_order_relaxed);
				log::warn("jitter: reading %u bytes of a %s write at %p FAULTED and was abandoned"
				          " - the game handed the driver a source shorter than its own write, or a"
				          " dead pointer; the game's own copy of it comes next",
					static_cast<uint32_t>(bytes), via, src);
				return;
			}

			// The fingerprint is what makes identity safe. Without it, a same-size buffer carrying
			// unrelated data contributes garbage as jitter.
			if (!looks_like_taa_cbuffer(candidate))
			{
				s_cb_fingerprint_rejected.fetch_add(1, std::memory_order_relaxed);

				// The first one, in full. A fingerprint that is subtly wrong - a field that moved
				// by one float in this game's layout - would otherwise present as a silent zero
				// jitter for the second run running, and the values are what say which field.
				log::once("cb-fingerprint-reject",
					"jitter: a %u-byte write was REJECTED by the fingerprint."
					" size=(%.1f,%.1f) inv=(%.6f,%.6f) jitter=(%.4f,%.4f)"
					" - expected size x inv == 1 and |jitter| < 2",
					static_cast<uint32_t>(bytes),
					static_cast<double>(candidate[shaders::k_render_size_float]),
					static_cast<double>(candidate[shaders::k_render_size_float + 1]),
					static_cast<double>(candidate[shaders::k_render_inv_float]),
					static_cast<double>(candidate[shaders::k_render_inv_float + 1]),
					static_cast<double>(candidate[shaders::k_jitter_float_x]),
					static_cast<double>(candidate[shaders::k_jitter_float_y]));
				return;
			}

			// Only the bytes the game wrote. A box leaves the rest of the buffer as it was, and so
			// does the shadow - a dump of it then shows the buffer's state, not zeros of ours.
			std::memcpy(s_watched[slot].shadow, candidate, bytes);
			s_watched[slot].generation.fetch_add(1, std::memory_order_release);
			s_map_writes.fetch_add(1, std::memory_order_relaxed);
			route.fetch_add(1, std::memory_order_relaxed);
			if (bytes < sizeof(s_watched[slot].shadow) && bytes < s_watched[slot].byte_width)
			{
				s_cb_partial_accepted.fetch_add(1, std::memory_order_relaxed);
				log::once("cb-partial-accept",
					"jitter: the TAA constants arrive as a %u-byte box into a %u-byte buffer - every"
					" build before release 1.1.1 read %u bytes past the end of that write, every frame",
					static_cast<uint32_t>(bytes), s_watched[slot].byte_width,
					s_watched[slot].byte_width - static_cast<uint32_t>(bytes));
			}

			// Name the route the FIRST time one of them lands. Run 1 had three plausible reasons for
			// a zero jitter and no way to tell them apart from the log; this makes the answer one
			// line, and a session where no route ever fires prints no line at all - which is itself
			// the finding.
			log::once("cb-write-route", "jitter: the game writes the TAA cbuffer via %s", via);

			s_global_jitter_x.store(candidate[shaders::k_jitter_float_x], std::memory_order_relaxed);
			s_global_jitter_y.store(candidate[shaders::k_jitter_float_y], std::memory_order_relaxed);
			s_global_jitter_valid.store(true, std::memory_order_release);
		}

		void on_map_buffer_region(device *dev, resource res, uint64_t offset, uint64_t, map_access access, void **data)
		{
			DLSS_TRACE("map_buffer_region");
			s_map_events[volume_lane()].fetch_add(1, std::memory_order_relaxed);
			reflex::note_event();

			if (data == nullptr || *data == nullptr || offset != 0)
				return;
			if (access != map_access::write_discard && access != map_access::write_only)
				return;

			int slot = watched_slot(res.handle);

			if (slot < 0)
			{
				// Adoption. Until the first TAA capture has told us the size, do nothing at all -
				// we would otherwise shadow every constant buffer in the game.
				const uint32_t want = s_taa_cb_bytewidth.load(std::memory_order_relaxed);
				if (want == 0 || dev == nullptr)
					return;

				const size_t reject = static_cast<size_t>((res.handle >> 4)) & (k_reject_slots - 1);
				if (s_reject_cache[reject] == res.handle)
					return; // already size-checked and rejected

				const resource_desc desc = dev->get_resource_desc(res);
				if (desc.buffer.size != want)
				{
					s_reject_cache[reject] = res.handle;
					note_size_rejected();
					return;
				}

				slot = watched_slot_insert(res.handle, want);
				if (slot < 0)
					return;
			}

			s_watched[slot].mapped_ptr.store(*data, std::memory_order_release);
		}

		void on_unmap_buffer_region(device *, resource res)
		{
			DLSS_TRACE("unmap_buffer_region");
			s_unmap_events[volume_lane()].fetch_add(1, std::memory_order_relaxed);
			reflex::note_event();
			const int slot = watched_slot(res.handle);
			if (slot < 0)
				return;

			void *ptr = s_watched[slot].mapped_ptr.exchange(nullptr, std::memory_order_acq_rel);
			if (ptr == nullptr)
				return;

			absorb_taa_cbuffer_write(slot, ptr, s_watched[slot].byte_width, s_cb_write_map, "Map/Unmap");
		}

		// ---- the game writes that buffer with UpdateSubresource, not Map ------------------------
		//
		// `update_buffer_region` is the device-level event ReShade raises for
		// ID3D11DeviceContext::UpdateSubresource on a buffer. It hands over the source pointer
		// directly, which makes this simpler than the Map path in two ways: the write is a single
		// atomic event rather than a map/unmap pair, so there is no live-pointer bookkeeping and
		// no unmatched-unmap hazard; and `size` is the write's own length, so adoption needs no
		// get_resource_desc call and no negative cache to make it affordable.
		//
		// The event is skippable - it returns bool - and this handler ALWAYS returns false. We are
		// reading the game's constants, never editing them.
		//
		// `size` is ReShade's contract, read out of its D3D11 hook: the D3D11_BOX extent when the
		// game passed a box, UINT64_MAX when it passed none (a whole-buffer update, whose source
		// is then exactly ByteWidth bytes). Either way it is the number of bytes the game
		// guarantees at `data`, and it - not the buffer's width - bounds every read we make.
		bool absorb_update(device *, const void *data, resource dest, uint64_t dest_offset,
			uint64_t size, std::atomic<uint32_t> &route, const char *via)
		{
			if (data == nullptr || dest.handle == 0)
				return false;

			const bool whole_buffer = (size == UINT64_MAX);

			int slot = watched_slot(dest.handle);

			if (slot < 0)
			{
				// Adoption, same contract as the Map path: do nothing at all until the first TAA
				// capture has told us what size to look for, or we would shadow every constant
				// buffer in the game.
				const uint32_t want = s_taa_cb_bytewidth.load(std::memory_order_relaxed);
				if (want == 0)
					return false;

				// A partial update cannot be a whole-cbuffer write, and the jitter lives at byte
				// 192. Both are rejected by requiring the write to start at 0 and to be exactly
				// the size we are looking for. A whole-buffer update is rejected here too: its
				// length is the buffer's, which this path has no way to know without a desc query
				// per call, and guessing 320 is precisely the overrun WL-019 removed. The TAA draw
				// adopts the buffer it binds, with the width read from its desc, one frame later.
				if (dest_offset != 0 || size != static_cast<uint64_t>(want))
				{
					note_size_rejected();
					return false;
				}

				slot = watched_slot_insert(dest.handle, want);
				if (slot < 0)
					return false;
			}
			else if (dest_offset != 0)
			{
				return false; // a partial write into a buffer we do track: not the frame's constants
			}

			// 🔴 WL-019: the write's own length bounds the copy - never the buffer's width. The
			// engine reuses this object for other constants and writes them as smaller boxes, and
			// the width is only the readable span when the game wrote the whole buffer.
			const uint32_t width = s_watched[slot].byte_width;
			uint32_t avail = width != 0 ? width : static_cast<uint32_t>(size);
			if (!whole_buffer && size < static_cast<uint64_t>(avail))
				avail = static_cast<uint32_t>(size);
			note_tracked_write_length(whole_buffer ? width : static_cast<uint32_t>(size), whole_buffer, width);

			absorb_taa_cbuffer_write(slot, data, avail, route, via);
			return false;
		}

		bool on_update_buffer_region(device *dev, const void *data, resource dest,
			uint64_t dest_offset, uint64_t size)
		{
			DLSS_TRACE("update_buffer_region");
			projcheck::observe(dev, data, dest.handle, dest_offset, size);   // WL-023 instrument
			return absorb_update(dev, data, dest, dest_offset, size,
				s_cb_write_update, "UpdateSubresource");
		}

		// The command-list variant, for a host that routes recorded updates separately. On this
		// stack it may never fire; registering it anyway is what turns "the game does not use
		// UpdateSubresource" into a statement the log can make, rather than a gap in what we
		// subscribed to. A route that never fires prints 0 next to one that does.
		bool on_update_buffer_region_command(command_list *cmd_list, const void *data, resource dest,
			uint64_t dest_offset, uint64_t size)
		{
			DLSS_TRACE("update_buffer_region_command");
			device *dev = cmd_list != nullptr ? cmd_list->get_device() : nullptr;
			projcheck::observe(dev, data, dest.handle, dest_offset, size);   // WL-023 instrument
			return absorb_update(dev, data, dest, dest_offset, size,
				s_cb_write_updcmd, "UpdateSubresource (recorded)");
		}
	}

	namespace
	{
		// ---- the periodic diagnostic block ---------------------------------------------------
		//
		// OFF at the default LogLevel=1, which is what ships. At that level this mod writes
		// lifecycle facts, first-occurrence facts and warnings, and nothing per frame.
		//
		// LogLevel=2 turns it on, and it is the only support instrument the shipping build has.
		// That matters more than it sounds. The failure classes an acceptance run CANNOT reach are
		// the slow ones - a hash table filling over an hour of play, a pending queue that stops
		// draining, jitter quietly falling back to zero, sampler clones accumulating. Every one of
		// them degrades the image with no error anywhere, and without these counters a report of
		// "it started looking wrong after a while" has nothing to read.
		//
		// P4-010 stripped this block for shipping and left LogLevel and LogIntervalFrames in the
		// ini being read, clamped, echoed into the log - and consumed by nothing. This makes both
		// settings real again, for the price of one integer compare per present while they are off.
		void write_periodic_report()
		{
			const capture::Stats   cap = capture::stats_snapshot_and_reset();
			const dlss::EvalTiming ngx = dlss::timing_snapshot_and_reset();
			const samplers::Stats  smp = samplers::stats_snapshot_and_reset();
			const reflex::Stats    rfx = reflex::stats_snapshot_and_reset();

			const uint32_t draws  = drain_volume(s_draw_events);
			const uint32_t maps   = drain_volume(s_map_events);
			const uint32_t unmaps = drain_volume(s_unmap_events);

			const int64_t  ft_total = s_frame_qpc_total.exchange(0, std::memory_order_relaxed);
			const int64_t  ft_worst = s_frame_qpc_worst.exchange(0, std::memory_order_relaxed);
			const uint32_t ft_count = s_frame_qpc_count.exchange(0, std::memory_order_relaxed);

			LARGE_INTEGER freq = {};
			QueryPerformanceFrequency(&freq);
			const double to_ms  = freq.QuadPart != 0 ? 1000.0 / static_cast<double>(freq.QuadPart) : 0.0;
			const double per_fr = ft_count != 0 ? 1.0 / static_cast<double>(ft_count) : 0.0;

			log::write("--- %s", dlss::status_text());
			log::write("  captured=%u evaluated=%u delivered=%u | motion dispatched=%u decoded=%u"
			           " | dropped aged=%u full=%u | pending=%u",
				cap.captured, cap.evaluated, cap.delivered,
				cap.motion_dispatched, cap.motion_decoded,
				cap.dropped_aged, cap.dropped_full, cap.pending_now);

			// Scene cuts, and the churn profile. ON THIS GAME THE CUT COUNT IS ALWAYS 0 BY DESIGN -
			//
			// `cuts` counts frames where the TAA depth constants moved - the signal wired to
			// NGX's InReset. `cb churn` lists every OTHER float in that buffer that changed
			// materially, with its count, so one session names the right floats on the NEXT game
			// instead of an argument doing it. Measured on the Origins FSR-FG sibling: two floats
			// changed every single frame, four were motion-correlated, two never moved, and two
			// were the clean signal.
			{
				const uint32_t cuts = s_scene_cuts.exchange(0, std::memory_order_relaxed);
				char churn[320];
				int  used = 0;
				churn[0] = '\0';
				for (size_t i = 0; i < shaders::k_taa_cb_floats && used < static_cast<int>(sizeof(churn)) - 16; ++i)
				{
					const uint32_t c = s_float_changes[i].exchange(0, std::memory_order_relaxed);
					if (c == 0)
						continue;
					used += snprintf(churn + used, sizeof(churn) - used, " f%zu=%u", i, c);
				}
				// `suppressed` is the health check on the threshold, and it is why this reads as
				// two numbers rather than one. Cuts firing at transitions only is the design;
				// a large suppressed count means the detector is trying to fire continuously and
				// the rate limiter is the only thing hiding it - which would look like success
				// from the cuts column alone.
				log::write("  SCENE CUTS %u fired, %u suppressed by the %u-frame limiter | cb churn:%s",
					cuts, s_cuts_suppressed.exchange(0, std::memory_order_relaxed),
					k_cut_min_frame_gap, churn[0] != '\0' ? churn : " none");
			}
			// `TAA draws/frame` is the line that separates "the pass is not reaching us" from
			// everything else, and the `via` breakdown beside it separates the two reasons it
			// might not: a wrong shader hash (all three zero AND `shaders matched` never logged)
			// against a missing event route (all three zero but the hash matched at pipeline
			// creation). On Wildlands, expect draws=1.00/frame, skipped=captured, and the whole
			// count in the `draw` column - the resolve is a plain non-indexed Draw(6).
			// 🔴 A COLUMN NOBODY IS WATCHING MUST NOT PRINT A NUMBER. From WL-007 the other two
			// routes are unsubscribed by default, which makes their counters structurally zero -
			// and a structural zero here reads exactly like the measurement that justified dropping
			// them. That is the "diagnostic that can report a value it never measured" trap, one
			// level up: the evidence would appear to renew itself forever.
			{
				const bool all = s_all_draw_routes_subscribed.load(std::memory_order_relaxed);
				const uint32_t td = s_taa_via_draw.exchange(0, std::memory_order_relaxed);
				const uint32_t ti = s_taa_via_indexed.exchange(0, std::memory_order_relaxed);
				const uint32_t tr = s_taa_via_indirect.exchange(0, std::memory_order_relaxed);
				const uint32_t bd = s_blit_via_draw.exchange(0, std::memory_order_relaxed);
				const uint32_t bi = s_blit_via_indexed.exchange(0, std::memory_order_relaxed);
				const uint32_t br = s_blit_via_indirect.exchange(0, std::memory_order_relaxed);
				if (all)
				{
					log::write("  TAA via draw=%u indexed=%u indirect=%u   <-- expect all of it in `draw`",
						td, ti, tr);
					log::write("  upscale-blit via draw=%u indexed=%u indirect=%u   <-- both lines"
					           " zero outside `draw` is what cleared Phase 5", bd, bi, br);
				}
				else
				{
					log::write("  TAA via draw=%u | indexed and indirect NOT SUBSCRIBED"
					           " (SubscribeAllDrawRoutes=0) - those routes are not being watched,"
					           " which is not the same as measuring zero on them", td);
					log::write("  upscale-blit via draw=%u | indexed and indirect NOT SUBSCRIBED", bd);
				}
			}
			log::write("  TAA draws=%.2f/frame skipped=%u | composite draws=%.2f/frame (of which"
			           " upscale-blit %.2f) known=%u unknown=%u larger=%u redirected=%u | upscale delivered=%u",
				static_cast<double>(s_taa_draws_this_frame.exchange(0, std::memory_order_relaxed)) * per_fr,
				s_taa_draws_skipped.exchange(0, std::memory_order_relaxed),
				static_cast<double>(s_composite_draws_this_frame.exchange(0, std::memory_order_relaxed)) * per_fr,
				static_cast<double>(s_blit_draws_this_frame.exchange(0, std::memory_order_relaxed)) * per_fr,
				cap.comp_scene_known, cap.comp_scene_unknown, cap.comp_rt_larger,
				s_composite_redirected.exchange(0, std::memory_order_relaxed),
				cap.upscale_delivered);
			// PHASE 4, and the four gaps in this line are four different failures. seen -> matched
			// is the seven-part key rejecting the draw (the `upscale blit:` line above names which
			// condition). matched -> ok is NGX. ok -> redirected is the delivery texture. And
			// `no-entry` is the blit arriving in a frame where the TAA draw did not capture, which
			// is the harmless one: the game's own resolve ran, so its own frame is what shows.
			log::write("  upscale: mode=%s | blit inspected=%u matched=%u redirected=%u | evaluate ok=%u"
			           " failed=%u | no-entry=%u",
				capture::upscale_engaged() ? "ENGAGED" : "off (DLAA at render res)",
				cap.blit_seen, cap.blit_matched, cap.blit_redirected,
				cap.upscale_eval_ok, cap.upscale_eval_failed, cap.upscale_no_entry);
			// The colour chain, in one line, always printed. Both halves of it are the things an
			// HDR add-on changes, and both are silent: the tonemap is where the TAA colour's alpha
			// comes from (mv_compose branches on it), and the format is what the `hdr` flag handed
			// to NGX is derived from. A probe that prints nothing when it found nothing cannot be
			// told from one that never ran, so this states both sides every interval.
			{
				const uint32_t fmt = status::taa_colour_format.load(std::memory_order_relaxed);
				log::write("  chain: tonemap 0x%08X %s | TAA colour fmt=%u (%s)",
					shaders::k_hash_tonemap,
					s_tonemap_shader_seen.load(std::memory_order_relaxed)
						? "found - alpha is the game's own"
						: "NOT FOUND - something may have replaced it",
					fmt,
					fmt == 0 ? "no capture yet"
					         : (fmt == shaders::k_taa_colour_format_expected
					                ? "as the recon measured"
					                : "UPGRADED - an HDR add-on is the usual cause"));

				// The RenoDX line, and it is deliberately a SEPARATE line from `chain:` above.
				// `chain:` reports what we hashed; this reports who else is in the process and who
				// got there first. Printed every interval whether or not anything was found,
				// because "no HDR add-on" and "an HDR add-on we failed to notice" are the two
				// answers this exists to tell apart, and a silent probe cannot.
				const bool mod_loaded  = GetModuleHandleW(shaders::k_renodx_module) != nullptr;
				const bool saw_orig    = s_tonemap_shader_seen.load(std::memory_order_relaxed)
				                      || s_taa_shader_seen.load(std::memory_order_relaxed);
				const bool saw_replace = s_renodx_taa_seen.load(std::memory_order_relaxed)
				                      || s_renodx_tonemap_seen.load(std::memory_order_relaxed);

				// ⚠ ORDER CORRECTED IN WL-016. The "neither replacement seen" arm was tested
				// BEFORE the "we saw the originals" arm, so the one state this instrument was
				// built to detect got reported as the catch-all for a foreign RenoDX build:
				//
				//   renodx: module=LOADED | taa-repl not seen | tonemap-repl not seen
				//           | module loaded but NEITHER replacement hash seen ...
				//
				// while `matched TAA hash=0xB7909055` sat twenty lines above it. Seeing the
				// ORIGINALS is the positive evidence that we hashed first; not seeing the
                                // replacements is the same fact stated as an absence, and an absence must
				// never outrank a presence in a decision table. Only when we have seen NEITHER
				// is "a build whose profile is not this one" the right reading.
				const char *verdict;
				if (!mod_loaded && !saw_replace && !saw_orig)
					verdict = "absent - this is the clean baseline";
				else if (saw_replace && saw_orig)
					verdict = "BOTH ORDERS SEEN - order is per-pipeline, not global; treat every "
					          "hash-derived conclusion below as unsafe";
				else if (saw_replace)
					verdict = "RENODX HASHED FIRST - our gate sees replacements only and matches "
					          "nothing; the mod is inert";
				else if (saw_orig)
					verdict = mod_loaded
						? "WE HASHED FIRST - we matched the originals before RenoDX substituted "
						  "its bytecode, so DLSS is running on pixels it has already made linear"
						: "no HDR add-on loaded - we matched the game's own shaders";
				else
					verdict = "module loaded and we have matched NOTHING - neither an original nor "
					          "a replacement. A RenoDX build whose profile is not the AnvilNext2 "
					          "one, or no pixel shader has been hashed yet";

				log::write("  hdr: colour space=%u%s | delivery=%s",
					status::swapchain_colour_space.load(std::memory_order_relaxed),
					status::swapchain_colour_space_seen.load(std::memory_order_relaxed)
						? "" : " (NEVER RECORDED - the flag fell back to SDR)",
					status::delivery_partial.load(std::memory_order_relaxed)
						? "PARTIAL - one render target skipped on a format mismatch, see the "
						  "delivery-rtv line above"
						: "both render targets");

				log::write("  renodx: module=%s | taa-repl 0x%08X %s | tonemap-repl 0x%08X %s | %s",
					mod_loaded ? "LOADED" : "not loaded",
					shaders::k_hash_taa_renodx,
					s_renodx_taa_seen.load(std::memory_order_relaxed) ? "SEEN" : "not seen",
					shaders::k_hash_tonemap_renodx,
					s_renodx_tonemap_seen.load(std::memory_order_relaxed) ? "SEEN" : "not seen",
					verdict);
			}

			// The saturation canary. `objects` climbing with `reclaimed` flat is the tombstone
			// broken, and it presents as jitter silently degrading - never as an error.
			uint32_t size_rejected = 0;
			for (auto &lane : s_size_rejected)
				size_rejected += lane.exchange(0, std::memory_order_relaxed);

			// `short` / `partial` / `faults` are WL-019's: the writes into tracked objects that are
			// too short to be the constants, the TAA write arriving as a box smaller than its
			// buffer, and guarded copies that hit unreadable memory. faults=0 is the expectation.
			log::write("  jitter own=%u fallback=%u unresolved=%u | TAA cbuffers=%u/%u reclaimed=%u"
			           " | cb writes=%u size-rejected=%u (map=%u update=%u updcmd=%u fprint-rejected=%u"
			           " short=%u partial=%u faults=%u)",
				s_jitter_resolved.exchange(0, std::memory_order_relaxed),
				cap.jitter_fallback,
				s_jitter_unresolved.exchange(0, std::memory_order_relaxed),
				s_watched_count.load(std::memory_order_relaxed),
				static_cast<uint32_t>(k_watch_slots),
				s_watched_reclaimed.load(std::memory_order_relaxed),
				s_map_writes.exchange(0, std::memory_order_relaxed),
				size_rejected,
				s_cb_write_map.exchange(0, std::memory_order_relaxed),
				s_cb_write_update.exchange(0, std::memory_order_relaxed),
				s_cb_write_updcmd.exchange(0, std::memory_order_relaxed),
				s_cb_fingerprint_rejected.exchange(0, std::memory_order_relaxed),
				s_cb_short_writes.exchange(0, std::memory_order_relaxed),
				s_cb_partial_accepted.exchange(0, std::memory_order_relaxed),
				s_cb_copy_faults.exchange(0, std::memory_order_relaxed));
			// THE VALUE, not just the count. `own` says we read the right buffer; this says what
			// was in it. A flat 0.000 with own>0 means the game does not jitter at all, which is a
			// different world from the run-1 zero (own=0: nothing was ever read).
			log::write("  jitter value: last %+.4f / %+.4f px | largest this interval %.4f px%s",
				static_cast<double>(s_jitter_last_x.load(std::memory_order_relaxed)),
				static_cast<double>(s_jitter_last_y.load(std::memory_order_relaxed)),
				static_cast<double>(s_jitter_absmax.exchange(0.0f, std::memory_order_relaxed)),
				s_global_jitter_valid.load(std::memory_order_acquire)
					? "" : "   <-- NOTHING has ever been read: NGX is being fed zero");

			// THE SEQUENCE. See k_jitter_ring: one sample per interval cannot tell a 2-phase
			// pattern from a 4-phase one, because the sampling period is even and so is the
			// aliasing. Sixteen consecutive frames can, by inspection.
			{
				const uint32_t seen = s_jitter_ring_count.load(std::memory_order_relaxed);
				if (seen == 0)
				{
					log::write("  jitter seq: nothing resolved yet - no TAA draw has been seen");
				}
				else
				{
					const uint32_t have  = seen < k_jitter_ring ? seen : k_jitter_ring;
					const uint32_t start = seen - have;   // oldest still in the ring
					char seq[768];
					int  at = 0;
					for (uint32_t i = 0; i < have; ++i)
					{
						const uint32_t at_ring = (start + i) % k_jitter_ring;
						at += std::snprintf(seq + at, sizeof(seq) - static_cast<size_t>(at), " %+.2f/%+.2f",
							static_cast<double>(s_jitter_ring_x[at_ring].load(std::memory_order_relaxed)),
							static_cast<double>(s_jitter_ring_y[at_ring].load(std::memory_order_relaxed)));
						if (at < 0 || static_cast<size_t>(at) >= sizeof(seq)) break;
					}
					log::write("  jitter seq (last %u frames, oldest first):%s", have, seq);
				}
			}

			// prevBias against the frame-to-frame jitter delta. See s_prev_bias_x for why: if the
			// game is NOT cancelling the jitter out of its velocity buffer, our dynamic-object
			// motion vectors carry a half-pixel diagonal that flips every frame, and that is a
			// second, independent explanation for a wobble that only appears in motion.
			{
				const uint32_t seen = s_jitter_ring_count.load(std::memory_order_relaxed);
				if (!s_prev_bias_valid.load(std::memory_order_acquire))
				{
					log::write("  jitter prevBias: never read - no TAA cbuffer has resolved");
				}
				else if (seen < 2)
				{
					log::write("  jitter prevBias: %+.6f / %+.6f UV - need two resolved frames to"
					           " compare it against a jitter delta",
						static_cast<double>(s_prev_bias_x.load(std::memory_order_relaxed)),
						static_cast<double>(s_prev_bias_y.load(std::memory_order_relaxed)));
				}
				else
				{
					const uint32_t last = (seen - 1) % k_jitter_ring;
					const float jx = s_jitter_ring_x[last].load(std::memory_order_relaxed);
					const float jy = s_jitter_ring_y[last].load(std::memory_order_relaxed);
					const float rw = static_cast<float>(status::render_width.load(std::memory_order_relaxed));
					const float rh = static_cast<float>(status::render_height.load(std::memory_order_relaxed));
					const float bx = s_prev_bias_x.load(std::memory_order_relaxed) * rw;
					const float by = s_prev_bias_y.load(std::memory_order_relaxed) * rh;

					// The relationship run 3 established: cb5[12].zw, multiplied back up by the
					// render size, IS cb5[12].xy. Tested at the size rather than in UV precisely so
					// that a resolution change is part of the test - a constant would not survive
					// it, and that is what proved this is a derived quantity and not a coincidence.
					const float tol  = 0.02f;
					const auto  absf = [](float v) { return v < 0.0f ? -v : v; };
					const bool  match = absf(bx - jx) < tol && absf(by - jy) < tol;
					log::write("  jitter prevBias: %+.3f / %+.3f px vs this frame's jitter %+.3f / %+.3f px"
					           "   <-- %s",
						static_cast<double>(bx), static_cast<double>(by),
						static_cast<double>(jx), static_cast<double>(jy),
						match ? "as expected: cb5[12].zw is the same jitter in UV, so our MVs are clean"
						      : "CHANGED: cb5[12].zw no longer tracks the jitter - the cbuffer layout"
						        " has moved and mv_compose.hlsl is reading the wrong field");
				}
			}

			// WHICH CONVENTION PRODUCED THIS PICTURE. A sweep whose log does not say which
			// transform each interval ran under is a sweep that cannot be read afterwards, and the
			// intervals that get quoted are the ones that looked best - which is exactly when a
			// control moved inside them.
			{
				const int transform = config::jitter_transform.load(std::memory_order_relaxed);
				static int s_last_reported = -1;
				const bool changed = (transform != s_last_reported);
				s_last_reported = transform;
				// What the GAME stored is on the `jitter value` line above; this is what NGX was
				// handed. They differ by a sign in normal operation and confusing the two is how a
				// sign bug survives a log review, so both are printed and neither is inferred.
				const float raw_x = s_jitter_last_x.load(std::memory_order_relaxed);
				const float raw_y = s_jitter_last_y.load(std::memory_order_relaxed);
				float sent_x = -raw_x, sent_y = -raw_y;
				switch (transform)
				{
				case 1:  sent_x = -sent_x;                  break;
				case 2:                     sent_y = -sent_y; break;
				case 3:  sent_x = -sent_x;  sent_y = -sent_y; break;
				case 4:  sent_x = 0.0f;     sent_y = 0.0f;    break;
				case 5:  sent_x *= 0.5f;    sent_y *= 0.5f;   break;
				case 6:  sent_x *= 2.0f;    sent_y *= 2.0f;   break;
				default: break;
				}
				log::write("  jitter transform: %d (%s) | game stored %+.4f / %+.4f, NGX got %+.4f / %+.4f%s",
					transform, config::jitter_transform_label(transform),
					static_cast<double>(raw_x), static_cast<double>(raw_y),
					static_cast<double>(sent_x), static_cast<double>(sent_y),
					changed ? "   <== CHANGED THIS INTERVAL, not comparable" : "");
			}
			// Is the game rendering below its own display resolution, and if so WHO is scaling it?
			//
			// ⚠ This line used to end "the game is scaling the frame up and this mod is not" - a
			// true statement for as long as Phase 4 was unbuilt, and a false one from the moment
			// WL-006 shipped. Run 5 printed it 45 times in intervals whose own header said
			// `UPSCALING 1720x720 -> 3440x1440`. Nothing was broken; the log simply asserted the
			// opposite of what the mod was doing, which is the one thing a diagnostic must never
			// do. It now reads the latch and says which of the two is true.
			{
				const uint32_t rw = status::render_width.load(std::memory_order_relaxed);
				const uint32_t rh = status::render_height.load(std::memory_order_relaxed);
				const uint32_t dw = status::display_width.load(std::memory_order_relaxed);
				const uint32_t dh = status::display_height.load(std::memory_order_relaxed);
				if (rw != 0 && dw != 0 && (rw < dw || rh < dh))
				{
					const bool ours = capture::upscale_engaged() && config::upscaling.load();
					log::write("  resolution: rendering %ux%u into a %ux%u swapchain - %s",
						rw, rh, dw, dh,
						ours ? "DLSS is reconstructing it to display resolution"
						     : (config::upscaling.load()
						            ? "the GAME is still scaling it up - the upscale blit has not"
						              " been identified yet this session"
						            : "the GAME is scaling it up - [DLSS] Upscaling is off"));
				}

				// The scan must state its own null. "Found nothing" and "never looked" are the
				// same empty log otherwise, and they mean opposite things: the first says the
				// scaling is neither a draw nor a dispatch and Phase 4 needs a different theory,
				// the second says the switch is off or the Resolution Scale is 1.0.
				if (config::scan_scaling())
				{
					const uint32_t looked = s_scan_candidates.exchange(0, std::memory_order_relaxed);
					const uint32_t found  = s_scan_findings.load(std::memory_order_relaxed);
					if (rw == 0 || dw == 0 || (rw >= dw && rh >= dh))
						log::write("  scan: idle - the game is not rendering below its display"
						           " resolution, so there is no scaling pass to find");
					else
						log::write("  scan: %u display-res targets inspected, %u scaling pass(es)"
						           " named so far%s", looked, found,
							(looked != 0 && found == 0)
								? "   <-- looked and found NONE: not a draw and not a dispatch"
								: "");
				}
			}
			log::write("  events/frame: draws=%.0f maps=%.0f unmaps=%.0f | samplers bias=%+.3f"
			           " substituted=%.0f/frame known=%u clones=%u failures=%u devices=%u",
				static_cast<double>(draws) * per_fr,
				static_cast<double>(maps) * per_fr,
				static_cast<double>(unmaps) * per_fr,
				static_cast<double>(smp.bias),
				static_cast<double>(smp.substituted) * per_fr,
				smp.known, smp.clones, smp.clone_failures, smp.devices_seen);
			log::write("  frame time: mean %.2f ms worst %.2f ms over %u frames"
			           " | ngx eval: mean %.2f ms worst %.2f ms over %u calls",
				ft_count != 0 ? static_cast<double>(ft_total) * to_ms * per_fr : 0.0,
				static_cast<double>(ft_worst) * to_ms, ft_count,
				ngx.mean_ms, ngx.worst_ms, ngx.calls);
			// ---- Reflex (P4-016) --------------------------------------------------------------
			//
			// Three lines, and each one exists to kill a specific explanation of the frame-rate
			// loss. Printed whether Reflex is on or off, because the Off state is the baseline and
			// P4-008 already shipped a measurement that could not produce one.
			//
			//  1. `calls/frame` must read 1.00 exactly. Anything above it is the documented
			//     "Sleep called more than once per frame" degradation and nothing below matters.
			//  2. `sleep` is wall-clock time blocked inside NvAPI_D3D_Sleep. `during it` is how
			//     much of the game's own per-frame work arrived while we were blocked - near zero
			//     against thousands of events per frame means the game's threads were held, which
			//     is what a sleep inside ReShade's D3D11 lock does and a sleep after Present cannot.
			//  3. `present window` is our handler's exit to finish_present: ReShade's effects plus
			//     the real Present. A DRIVER-placed Reflex wait lands there, so placement 0 is
			//     measured rather than assumed.
			// The MODE, spelled out, plus a marker when it moved inside the interval. `ON` for both
			// 1 and 2 is what made run 3's Reflex intervals unreadable: those two are different
			// features - one is the latency machinery, the other additionally pins GPU clocks - and
			// the question being asked was precisely which of them moved the frame rate.
			static const char *const k_mode_names[] = { "off", "on", "on+boost" };
			log::write("  reflex %s placement=%d%s | sleep calls %.2f/frame mean %.2f ms worst %.2f ms"
			           " | events during it %.0f/frame",
				k_mode_names[rfx.mode < 0 || rfx.mode > 2 ? 0 : rfx.mode], rfx.placement,
				rfx.mode_changed ? "  <== MODE CHANGED THIS INTERVAL, not comparable" : "",
				static_cast<double>(rfx.sleep_calls) * per_fr,
				rfx.sleep_mean_ms, rfx.sleep_worst_ms,
				static_cast<double>(rfx.events_during_sleep) * per_fr);
			log::write("  present window: mean %.2f ms worst %.2f ms over %u presents",
				rfx.present_mean_ms, rfx.present_worst_ms, rfx.present_calls);
			// The driver's own ring, roughly the last 64 frames - so it lags a live placement
			// change by about a second, unlike everything above it, which resets each interval.
			//
			// It states its own result when it has none. Run 25 printed this line zero times in a
			// whole session because it was guarded on `frames != 0`, which left "the driver gave us
			// nothing" and "the report never ran" indistinguishable - the exact defect this project
			// has now recorded four times.
			if (rfx.frames != 0)
				log::write("  reflex latency %u us = sim %u + submit %u + present %u"
				           " | driver %u | os queue %u | gpu %u us, over %u driver reports",
					rfx.total_latency_us, rfx.sim_us, rfx.render_submit_us, rfx.present_us,
					rfx.driver_us, rfx.os_queue_us, rfx.gpu_render_us, rfx.frames);
			else
				log::write("  reflex latency: unavailable - %s", reflex::latency_note(rfx.latency));
		}
	}

	const char *projection_check_text() { return projcheck::s_text; }

	void note_present()
	{
		capture::on_present();
		{
			static uint32_t s_projcheck_tick = 0;    // present thread only
			if ((++s_projcheck_tick % 240) == 0)
				projcheck::report();                 // WL-023: logs on change only
		}

		// Frame pacing, accumulated on the present thread. Pure instrumentation - it changes
		// nothing and it is what makes any performance claim in this project a measurement rather
		// than an opinion. Deliberately reported as a mean AND a slowest: a skipped GPU pass moves
		// the mean by a fraction of a millisecond, while a stall shows up only in the tail.
		//
		// Caveat to keep in mind before reading anything into it: this is wall-clock frame time on
		// the present thread. This engine is frequently CPU-bound in dense areas - measured on
		// Origins, expected but NOT yet measured on Odyssey - and a GPU pass removed from a
		// CPU-bound frame costs exactly zero frame time. A null here is not evidence the pass was
		// free, only that it was not the limit.
		{
			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);
			if (s_last_present_qpc != 0)
			{
				const int64_t delta = now.QuadPart - s_last_present_qpc;
				if (delta > 0)
				{
					s_frame_qpc_total.fetch_add(delta, std::memory_order_relaxed);
					s_frame_qpc_count.fetch_add(1, std::memory_order_relaxed);
					int64_t worst = s_frame_qpc_worst.load(std::memory_order_relaxed);
					while (delta > worst &&
						!s_frame_qpc_worst.compare_exchange_weak(worst, delta, std::memory_order_relaxed))
						; // another thread raised it first; re-read and retry
				}
			}
			s_last_present_qpc = now.QuadPart;
		}

		const uint32_t n = s_topology_frames.fetch_add(1, std::memory_order_relaxed);

		// Take the unhandled-exception filter back from whoever loaded after us. Early presents
		// cover the startup window where P3-008 died; the slow cadence covers the rest.
		if (n < 8 || (n % 600) == 0)
			crashguard::rearm();

		// ---- PHASE 5's SAFETY NET, and it is what makes dropping the subscriptions defensible ----
		//
		// The three-route subscription existed so that "TAA draws = 0.00/frame" could never be
		// ambiguous between a wrong shader hash and a missing event route. Dropping two routes
		// gives that ambiguity back - unless something else can tell the two apart, which is what
		// this does, for one compare per present instead of ~6 000 dispatched events per frame.
		//
		// `s_taa_shader_seen` is set when the TAA shader is matched at PIPELINE CREATION, which
		// happens whatever route its draws later arrive on. So the hash is right by construction,
		// and if no draw has EVER reached us after half a minute of presenting, the route is the
		// only remaining explanation. That is exactly the failure this trade could introduce, and
		// it is otherwise completely silent: a mod that never sees the pass does nothing at all and
		// looks identical to a mod that is switched off.
		//
		// Always-on, never gated on the log level, and `log::once` so it says it exactly once.
		if (n >= 1800 && (n % 600) == 0 &&
			config::enabled.load() &&
			!s_all_draw_routes_subscribed.load(std::memory_order_relaxed) &&
			s_taa_shader_seen.load(std::memory_order_relaxed) &&
			s_taa_draws_total.load(std::memory_order_relaxed) == 0)
		{
			log::warn("the TAA shader was matched at pipeline creation but NOT ONE of its draws has"
			          " reached us in %u frames. This build only subscribes to the plain `draw`"
			          " route; if a game update moved the resolve onto an indexed or indirect draw,"
			          " it is now invisible and DLSS is doing nothing. Set"
			          " [Debug] SubscribeAllDrawRoutes=1 in Wildlands-DLSS.ini and restart - if the"
			          " picture comes back, that is the cause.", n);
		}

		// ---- THE TONEMAP WITNESS, and it is the only warning here that is about ANOTHER MOD -----
		//
		// The TAA shader having been matched proves the game's shader set is being created and
		// hashed. If the tonemap has not turned up in the same window, something replaced it - an
		// HDR add-on is the usual cause - and what it replaced is where the TAA colour's alpha
		// comes from. mv_compose.hlsl branches on that alpha per pixel, so a replacement that
		// writes `float4(colour, 1.0)` sends the WHOLE FRAME down the object-velocity path, where
		// static geometry has no vector at all. The result is a frame that smears when the camera
		// moves, from a mod that reports perfect counters.
		//
		// Phrased as a suspicion with a named check, not a verdict: a graphics setting we have not
		// seen could legitimately select a different tonemap, and this instrument has never yet
		// observed one. It is a lead, and it is a lead nobody could otherwise find.
		if (n >= 1800 && (n % 600) == 0 &&
			config::enabled.load() &&
			s_taa_shader_seen.load(std::memory_order_relaxed) &&
			!s_tonemap_shader_seen.load(std::memory_order_relaxed))
		{
			log::warn("the TAA shader was found but the tonemap 0x%08X was NOT, in %u frames. That "
			          "pass writes the alpha channel our motion-vector pass branches on, so if "
			          "another add-on has replaced it - an HDR mod is the usual cause - motion "
			          "vectors may be wrong for the whole frame. The symptom is the world smearing "
			          "when you pan while a walking NPC stays sharp. Test by removing the other "
			          "add-on; nothing in this mod needs changing.",
				shaders::k_hash_tonemap, n);
		}

		if (config::log_level() >= 2)
		{
			const int interval = config::log_interval_frames();
			if (interval > 0 && n != 0 && (n % static_cast<uint32_t>(interval)) == 0)
				write_periodic_report();
		}
	}


	void register_events()
	{
		reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
		reshade::register_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
		reshade::register_event<reshade::addon_event::init_command_list>(on_init_command_list);
		reshade::register_event<reshade::addon_event::destroy_command_list>(on_destroy_command_list);
		reshade::register_event<reshade::addon_event::reset_command_list>(on_reset_command_list);
		reshade::register_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
		// 🔴 ONLY `draw`. The other two routes are subscribed later, and only on request - see
		// register_optional_draw_routes(). This is Phase 5's saving and the single largest one this
		// add-on had available.
		reshade::register_event<reshade::addon_event::draw>(on_draw);
		reshade::register_event<reshade::addon_event::map_buffer_region>(on_map_buffer_region);
		reshade::register_event<reshade::addon_event::update_buffer_region>(on_update_buffer_region);
		reshade::register_event<reshade::addon_event::update_buffer_region_command>(on_update_buffer_region_command);
		reshade::register_event<reshade::addon_event::unmap_buffer_region>(on_unmap_buffer_region);
		reshade::register_event<reshade::addon_event::destroy_resource>(on_destroy_resource);
		reshade::register_event<reshade::addon_event::execute_command_list>(on_execute_command_list);
		reshade::register_event<reshade::addon_event::execute_secondary_command_list>(on_execute_secondary_command_list);

		// `bind_render_targets_and_depth_stencil` is deliberately NOT registered - a design
		// commitment, not an omission. See docs/ARCHITECTURE.md §10 rule 2.
		//
		// ⚠ `push_descriptors` USED to be on that list and no longer is: samplers.cpp registers it
		// from P4-004, for the texture mip LOD bias. That is not a free subscription. ReShade gates
		// EVERY descriptor-bind translation on one global `has_addon_event<push_descriptors>()`
		// check (d3d11_device_context.cpp), so subscribing anywhere in the process makes ReShade
		// build and dispatch an event for every sampler, SRV, constant-buffer and UAV bind on every
		// shader stage - and our handler then discards all but the pixel-stage sampler ones.
		//
		// The performance ladder that measured this mod free outside the NGX call (run 17, P3-021)
		// was run BEFORE that subscription existed, so it does not cover the shipping build. This is
		// unpriced, not proven cheap. LogLevel=2's `events/frame` line is the instrument.
	}


	// ---- PHASE 5: the two draw routes this game does not use --------------------------------------
	//
	// Subscribing to an event is what makes ReShade intercept it process-wide. `draw_indexed` alone
	// is essentially every draw this game issues - 5 900 a frame at 3440x1440, 8 400 at 1720x720 -
	// and each one built and dispatched an event whose handler did a load, a compare against a tiny
	// array, and a return. That cost existed to answer one question: which route the passes we match
	// actually arrive on.
	//
	// The disassembly answered it before any code existed (both are plain non-indexed `Draw` calls),
	// and three runs have now measured it - run 1, run 3, and run 5 with Phase 4 built and the blit
	// live. `indexed` and `indirect` have never been anything but 0 for either matched pass.
	//
	// ⚠ Registered LATE, from the first init_device, not from register_events(). That runs inside
	// DllMain under the loader lock, before the ini has been read, so the key is not knowable there
	// - the same constraint register_scan_events() lives with, and for the same reason.
	void register_optional_draw_routes()
	{
		if (!config::subscribe_all_draw_routes())
			return;

		reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
		reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(on_draw_or_dispatch_indirect);
		s_all_draw_routes_subscribed.store(true, std::memory_order_relaxed);
		log::write("interception: SubscribeAllDrawRoutes=1 - `draw_indexed` and"
		           " `draw_or_dispatch_indirect` subscribed as well as `draw`. This is the"
		           " the pre-Phase-5 behaviour, and costs an event per draw for the whole process.");
	}

	void register_scan_events()
	{
		if (!config::scan_scaling())
			return;

		// The draw routes are already subscribed for the TAA match, so the scanner rides along on
		// those for free. Compute is the one route this mod has no other reason to watch.
		reshade::register_event<reshade::addon_event::dispatch>(on_dispatch);
		log::write("scan: [Debug] ScanScaling=1 - watching draws AND dispatches for a pass whose"
		           " target is larger than what it samples. Drop the game's Resolution Scale below"
		           " 100%% or nothing will be inspected.");
	}

	void unregister_events()
	{
		reshade::unregister_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
		reshade::unregister_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
		reshade::unregister_event<reshade::addon_event::init_command_list>(on_init_command_list);
		reshade::unregister_event<reshade::addon_event::destroy_command_list>(on_destroy_command_list);
		reshade::unregister_event<reshade::addon_event::reset_command_list>(on_reset_command_list);
		reshade::unregister_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
		reshade::unregister_event<reshade::addon_event::draw>(on_draw);
		reshade::unregister_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
		reshade::unregister_event<reshade::addon_event::draw_or_dispatch_indirect>(on_draw_or_dispatch_indirect);
		reshade::unregister_event<reshade::addon_event::map_buffer_region>(on_map_buffer_region);
		reshade::unregister_event<reshade::addon_event::update_buffer_region>(on_update_buffer_region);
		reshade::unregister_event<reshade::addon_event::update_buffer_region_command>(on_update_buffer_region_command);
		reshade::unregister_event<reshade::addon_event::unmap_buffer_region>(on_unmap_buffer_region);
		reshade::unregister_event<reshade::addon_event::destroy_resource>(on_destroy_resource);
		reshade::unregister_event<reshade::addon_event::execute_command_list>(on_execute_command_list);
		reshade::unregister_event<reshade::addon_event::execute_secondary_command_list>(on_execute_secondary_command_list);
	}
}
