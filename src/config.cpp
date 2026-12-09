#include "config.h"

#include "log.h"
#include "paths.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

#include <Windows.h>

namespace dlssdx11::config
{
	std::atomic<bool>  enabled   { true };
	std::atomic<bool>  upscaling { true };
	std::atomic<int>   preset    { 11 };   // K - the SDK's own "best image quality" preset

	// [Debug] JitterTransform. 0 = as-is, which is what the disassembly argues for and what ships.
	std::atomic<int>   jitter_transform { 0 };
	std::atomic<bool>  jitter_scale_fix { true };   // WL-023
	std::atomic<bool>  mover_mv_fix     { true };
	std::atomic<bool>  exposure_cap     { true };   // WL-024   // WL-023
	std::atomic<float> sharpness { 0.0f }; // off by default; DLSS output is not soft enough to
	                                       // need it universally and over-sharpening is the more
	                                       // common complaint
	std::atomic<bool>  mip_bias_auto { true };
	std::atomic<bool>  adaptive_exposure { true };
	std::atomic<float> mip_bias      { -1.0f };

	namespace
	{
		int  s_log_level           = 0;   // off; see load()
		int  s_log_interval_frames = 600;
		bool s_ini_present         = false;
		bool s_use_motion_vectors  = true;
		bool s_dlss_reset_on_cut   = true;   // [Debug] DlssResetOnCut - see config.h
		bool s_dump_shaders        = false;
		int  s_dump_cbuffers       = 0;
		bool s_motion_clamp        = true;
		bool s_scan_scaling        = false;
		bool s_subscribe_all_draws = false;
		std::atomic<int> s_reflex_mode { 0 };
		// 2 = after Present, which run 25 measured. At preset L, same spot, same 147 draws and
		// ~1 222 buffer maps a frame: Reflex off 18.87 ms, sleeping BEFORE Present 23.75 ms
		// (-21%), sleeping AFTER Present 19.21 ms (-2.5%, inside NVIDIA's own 4% budget).
		//
		// The mechanism is in the sleep's own duration: 18.47 ms before Present against 13.16 ms
		// after it, for identical work. The 5.31 ms difference is almost exactly the game's CPU
		// work per frame (5.13 ms) - because sleeping immediately before Present puts the wait at
		// the END of the frame, and the driver's pacing model, which assumes the wait marks the
		// START, then idles for one extra work phase every frame.
		std::atomic<int> s_reflex_sleep_placement { 2 };

		// Bare letters, on request. The measured behaviour that used to be in these labels is not
		// lost - it is in ARCHITECTURE.md §11e and worth keeping to hand, because it is not what
		// NVIDIA's own descriptions would lead you to expect:
		//
		//   J, K -> edge smearing while panning        F, L -> none at all
		//
		// That is model GENERATION, not CNN versus transformer: L is a transformer preset and it is
		// clean. And L costs roughly half the frame rate at DLAA, which is why K remains the
		// default despite smearing. Measured run 14, DLAA 3440x1440, DLSS 310.6.0.
		// The RTX 40/50 guidance on L and M is a RECOMMENDATION, and it is now measured on both.
		//
		// Run 14 put L at DLAA 3440x1440 on an RTX 3090: it runs, at roughly half the frame rate.
		// P4-013's run answered the open question about M, which NVIDIA describe as giving close to
		// L's quality at close to K's cost - on this 3090 it is the SAME loss as L. So the second-
		// generation transformer models are simply expensive on cards with no FP8 path, and the
		// recommendation stands for both. "recommended", not "only": they do run, and a 40/50-series
		// owner is who they are for.
		//
		// What that leaves for a 20/30-series player who dislikes the edge smearing: F. It is the
		// other preset measured clean, it is the cheapest here, and its softness is what the
		// Sharpness slider exists to put back.
		constexpr Preset k_presets[] = {
			{  0, "Default" },
			{ 11, "K - DLSS 4.0 Transformer" },
			{ 12, "L - DLSS 4.5 Transformer (RTX 40 & 50 recommended)" },
			{ 10, "J - DLSS 4.0 Transformer" },
			{ 13, "M - DLSS 4.5 Transformer (RTX 40 & 50 recommended)" },
			{  6, "F - DLSS 3.7 CNN (older, cheaper)" },
			{  5, "E - DLSS 3.7 CNN (older, cheaper)" },
		};

		int read_int(const wchar_t *section, const wchar_t *key, int fallback)
		{
			return static_cast<int>(GetPrivateProfileIntW(section, key, fallback, paths::ini_file()));
		}

		// GetPrivateProfileInt cannot read a float, so sharpness is stored as a whole percent.
		// That is also what the overlay shows, so the ini and the UI agree by construction.
		int clamp_percent(int value)
		{
			if (value < 0)   return 0;
			if (value > 100) return 100;
			return value;
		}

		void write_int(const wchar_t *section, const wchar_t *key, int value)
		{
			wchar_t text[32];
			swprintf_s(text, L"%d", value);
			WritePrivateProfileStringW(section, key, text, paths::ini_file());
		}
	}

	const Preset *presets()    { return k_presets; }
	bool adaptive_exposure_applies(int ngx_value) { return ngx_value != 12 && ngx_value != 13; }
	int           preset_count() { return static_cast<int>(sizeof(k_presets) / sizeof(k_presets[0])); }

	int preset_index_of(int ngx_value)
	{
		for (int i = 0; i < preset_count(); ++i)
			if (k_presets[i].ngx_value == ngx_value)
				return i;
		return -1;
	}

	const char *preset_label_of(int ngx_value)
	{
		const int index = preset_index_of(ngx_value);
		return index >= 0 ? k_presets[index].label : "unknown";
	}

	int  log_level()           { return s_log_level; }
	int  log_interval_frames() { return s_log_interval_frames; }
	bool use_motion_vectors()  { return s_use_motion_vectors; }
	bool dlss_reset_on_cut()   { return s_dlss_reset_on_cut; }
	bool dump_shaders()        { return s_dump_shaders; }
	int  dump_cbuffers()       { return s_dump_cbuffers; }
	bool motion_clamp()        { return s_motion_clamp; }
	bool scan_scaling()        { return s_scan_scaling; }
	bool subscribe_all_draw_routes() { return s_subscribe_all_draws; }

	const char *jitter_transform_label(int transform)
	{
		switch (transform)
		{
		case 1:  return "negate X";
		case 2:  return "negate Y";
		case 3:  return "negate both (= the RAW cb5[12] value)";
		case 4:  return "FORCED ZERO (run-1 control)";
		case 5:  return "halve (x0.5)";
		case 6:  return "double (x2)";
		default: return "shipping (NGX gets -cb5[12].xy)";
		}
	}
	int  reflex_mode()         { return s_reflex_mode.load(std::memory_order_relaxed); }
	void set_reflex_mode(int mode) { s_reflex_mode.store(mode < 0 || mode > 2 ? 0 : mode, std::memory_order_relaxed); }

	int  reflex_sleep_placement() { return s_reflex_sleep_placement.load(std::memory_order_relaxed); }
	void set_reflex_sleep_placement(int placement)
	{
		// An out-of-range value falls to 0 - the driver-placed form, which is the one that cannot
		// be wrong. Fail toward the safe configuration, never toward an undefined call site.
		s_reflex_sleep_placement.store(placement < 0 || placement > 2 ? 0 : placement,
			std::memory_order_relaxed);
	}

	void load()
	{
		s_ini_present = (GetFileAttributesW(paths::ini_file()) != INVALID_FILE_ATTRIBUTES);

		enabled.store(read_int(L"DLSS", L"Enabled", 1) != 0);
		// [Debug] now, not [DLSS]: no overlay control writes it, so it must not be written back
		// either - see config.h. The old [DLSS] spelling is still honoured so an ini carried over
		// from an earlier build cannot silently change behaviour.
		upscaling.store(read_int(L"Debug", L"Upscaling",
		                         read_int(L"DLSS", L"Upscaling", 1)) != 0);

		// An unknown preset value falls back to Default rather than being passed through to NGX.
		// Fail toward vanilla: a typo in the ini must not become an undefined NGX parameter.
		const int ini_preset = read_int(L"DLSS", L"Preset", 11);
		if (preset_index_of(ini_preset) < 0)
		{
			log::warn("config: Preset=%d is not a value we recognise - falling back to Default (0)", ini_preset);
			preset.store(0);
		}
		else
		{
			preset.store(ini_preset);
		}

		sharpness.store(static_cast<float>(clamp_percent(read_int(L"DLSS", L"SharpnessPercent", 0))) / 100.0f);
		// WL-022: always on, no overlay control (Thrayant, 2026-12-06; ARCHITECTURE §9). [Debug] now, as the
		// recovery hatch DlssResetOnCut is: a feature no game run has exercised keeps an off switch that
		// needs no new binary. Not written back by save(); the WL-021 [DLSS] spelling is still honoured.
		adaptive_exposure.store(read_int(L"Debug", L"AdaptiveExposure",
		                                 read_int(L"DLSS", L"AdaptiveExposure", 1)) != 0);

		// WL-025 (1.2.0): the LOD bias is a player setting again and is remembered - the overlay always had
		// its checkbox and slider, but since 2026-09-06 both were forced back to automatic / -1.00 at every
		// launch. New key names, matching the panel; the retired MipBias* spellings are not read.
		mip_bias_auto.store(read_int(L"DLSS", L"OptimalLodBias", 1) != 0);
		// Stored in hundredths so the ini can hold a float through an integer API. -100 = -1.00.
		{
			int hundredths = read_int(L"DLSS", L"LodBiasHundredths", -100);
			if (hundredths >  0)    hundredths = 0;
			if (hundredths < -400)  hundredths = -400;
			mip_bias.store(static_cast<float>(hundredths) / 100.0f);
		}

		s_use_motion_vectors  = (true /* UseMotionVectors, hardcoded 2026-09-06 */ != 0);
		set_reflex_mode(read_int(L"DLSS", L"ReflexMode", 0));
		// WL-025: a [Debug] key again. The README has always told players with RivaTuner or Special K to set
		// ReflexSleepPlacement=0, and since 2026-09-06 the line it pointed at was a constant. Default unchanged.
		set_reflex_sleep_placement(read_int(L"Debug", L"ReflexSleepPlacement", 2));

		// Default 0 = off, and it must stay in step with log::open(), which reads the same key with
		// the same default before this function runs.
		s_log_level           = read_int(L"Debug", L"LogLevel", 0);
		s_log_interval_frames = 600 /* LogIntervalFrames, hardcoded 2026-09-06 */;
		s_dump_shaders        = (false /* DumpShaders, hardcoded 2026-09-06 */ != 0);
		s_dump_cbuffers       = 0 /* DumpCBuffers, hardcoded 2026-09-06 */;
		s_motion_clamp        = (true /* MotionClamp, hardcoded 2026-09-06 */ != 0);
		s_scan_scaling        = (false /* ScanScaling, hardcoded 2026-09-06 */ != 0);
		s_subscribe_all_draws = (false /* SubscribeAllDrawRoutes, hardcoded 2026-09-06 */ != 0);
		// 🔴 BACK TO BEING A REAL KEY, 2026-09-07. The 09-06 rework hardcoded it on the correct
		// rule - every key sitting at its compiled default becomes a constant - but that rule
		// assumed the setting was SETTLED, and this one was not: the detector behind it was inert
		// at the time, so the key could not have been anything but its default. It is armed now,
		// and it is the one behaviour in this build that no run has exercised.
		//
		// A setting whose failure mode is a visible quality drop, on a feature nobody has yet
		// tested in the game, needs an off switch that does not require a new binary. That is the
		// same argument that kept Upscaling and ReflexSleepPlacement in [Debug].
		s_dlss_reset_on_cut   = (read_int(L"Debug", L"DlssResetOnCut", 1) != 0);
		jitter_scale_fix.store(read_int(L"Debug", L"JitterScaleFix", 1) != 0);   // WL-023, see config.h
		mover_mv_fix.store(read_int(L"Debug", L"MoverMotionFix", 1) != 0);
		exposure_cap.store(read_int(L"Debug", L"ExposureCap", 1) != 0);   // WL-024

		{
			int transform = 0 /* JitterTransform, hardcoded 2026-09-06 */;
			if (transform < 0 || transform >= k_jitter_transform_count) transform = 0;
			jitter_transform.store(transform);
		}

		// 21 log lines per dump: enough of them to watch a jitter cycle repeat, capped so a stray
		// DumpCBuffers=100000 in someone's ini cannot fill a disk.
		if (s_dump_cbuffers < 0)   s_dump_cbuffers = 0;
		if (s_dump_cbuffers > 256) s_dump_cbuffers = 256;

		if (s_log_level < 0) s_log_level = 0;
		if (s_log_level > 2) s_log_level = 2;
		if (s_log_interval_frames < 0) s_log_interval_frames = 0;
	}

	void save()
	{
		write_int(L"DLSS", L"Enabled", enabled.load() ? 1 : 0);
		write_int(L"DLSS", L"Preset", preset.load());
		write_int(L"DLSS", L"SharpnessPercent", static_cast<int>(sharpness.load() * 100.0f + 0.5f));
		write_int(L"DLSS", L"OptimalLodBias", mip_bias_auto.load() ? 1 : 0);                      // WL-025
		write_int(L"DLSS", L"LodBiasHundredths", static_cast<int>(std::lround(mip_bias.load() * 100.0f)));
		// DlaaDelivery and JitterTransform are no longer ini keys (hardcoded 2026-09-06); AdaptiveExposure,
		// ReflexSleepPlacement and the WL-023/024 fixes are [Debug] keys no control writes. save() must not
		// write any of them, or the overlay would re-add them to the file every time a control moves.
		write_int(L"DLSS", L"ReflexMode", reflex_mode());
	}

	void log_effective_values()
	{
		if (!s_ini_present)
			log::warn("config: no Wildlands-DLSS.ini found - running on built-in defaults");

		// Echo the values back unconditionally. A setting that silently failed to apply looks
		// exactly like a feature that does not work.
		log::write("config: Enabled=%d Upscaling=%d Preset=%d (%s) Sharpness=%d%% OptimalLodBias=%d LodBias=%+.2f AdaptiveExposure=%d MotionVectors=%d Reflex=%d"
			" ReflexSleepPlacement=%d LogLevel=%d LogIntervalFrames=%d DumpShaders=%d"
			" DumpCBuffers=%d MotionClamp=%d ScanScaling=%d SubscribeAllDrawRoutes=%d"
			" JitterTransform=%d (%s) JitterScaleFix=%d MoverMotionFix=%d ExposureCap=%d (ini %s)",
			enabled.load() ? 1 : 0,
			upscaling.load() ? 1 : 0,
			preset.load(), preset_label_of(preset.load()),
			static_cast<int>(sharpness.load() * 100.0f + 0.5f),
			mip_bias_auto.load() ? 1 : 0, static_cast<double>(mip_bias.load()),
			adaptive_exposure.load() ? 1 : 0,
			s_use_motion_vectors ? 1 : 0,
			reflex_mode(),
			reflex_sleep_placement(),
			s_log_level, s_log_interval_frames,
			s_dump_shaders ? 1 : 0,
			s_dump_cbuffers,
			s_motion_clamp ? 1 : 0,
			s_scan_scaling ? 1 : 0,
			s_subscribe_all_draws ? 1 : 0,
			jitter_transform.load(), jitter_transform_label(jitter_transform.load()),
			jitter_scale_fix.load() ? 1 : 0, mover_mv_fix.load() ? 1 : 0, exposure_cap.load() ? 1 : 0,
			s_ini_present ? "present" : "MISSING");
	}
}
