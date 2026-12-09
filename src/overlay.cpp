#include "overlay.h"

#include "build_info.h"
#include "capture.h"
#include "config.h"
#include "dlss.h"
#include "log.h"
#include "reflex.h"
#include "samplers.h"
#include "status.h"


// ImGui must come before reshade.hpp: reshade_overlay.hpp only compiles its ImGui shim when
// IMGUI_VERSION_NUM is already defined, and register_addon() only wires up the ImGui function
// table pointer in a translation unit where that macro is visible.
#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

namespace dlssdx11::overlay
{
	namespace
	{
		constexpr const char *k_overlay_title = "Wildlands DLSS";

		// Four controls used to live here and all four are gone, each once its question was
		// answered: the reactive-mask dropdown (P3-023), the "skip the DLSS call" measurement rung
		// (P4-002), the "skip the game's own TAA pass" toggle (P4-002, now unconditional in
		// interception.cpp - Phase 4 makes that skip load-bearing, not an optimisation), and the
		// "Jitter convention" combo (WL-007).
		//
		// The jitter combo is the clearest case of the pattern, so it is worth stating why it went.
		// It existed because which of four sign conventions NGX wants CANNOT be settled from any
		// disassembly - only measured - and a live sweep answered in one run what four separate
		// builds would have cost. Run 4 answered it, WL-005 shipped the answer, and runs 5
		// confirmed it at both resolutions. `[Debug] JitterTransform` stays in the ini for the same
		// reason `ReflexSleepPlacement` does: an escape hatch a future game patch might need
		// belongs in a text file, not in front of a player who has no way to evaluate it.
		//
		// What each proved is in ARCHITECTURE.md; that is what lets the levers go.


		void draw_preset_combo()
		{
			const int current = config::preset.load();

			// No tooltip. The labels carry the model and its hardware requirement, which is the
			// only thing a player needs at the point of choosing - anything more is this project's
			// test notes leaking into somebody else's game.
			const bool open = ImGui::BeginCombo("Preset", config::preset_label_of(current));

			if (!open)
				return;

			for (int i = 0; i < config::preset_count(); ++i)
			{
				const config::Preset &option = config::presets()[i];
				const bool selected = (option.ngx_value == current);

				if (ImGui::Selectable(option.label, selected))
				{
					config::preset.store(option.ngx_value);
					config::save();
					log::write("overlay: preset -> %d (%s)", option.ngx_value, option.label);
				}

				if (selected)
					ImGui::SetItemDefaultFocus();
			}

			ImGui::EndCombo();
		}

		// Texture mip LOD bias, in PureDark's shape: a checkbox that holds the optimal value and
		// disables the slider, and a slider for anyone who wants to override it.
		//
		// The checkbox defaults on and should stay that way. The correct bias is a function of the
		// render/display ratio, so any fixed number is wrong at every scale but one - which is why
		// the slider shows what the automatic value would be even while it is being overridden.
		void draw_mip_bias_controls()
		{
			bool automatic = config::mip_bias_auto.load();
			if (ImGui::Checkbox("Optimal LOD bias", &automatic))
			{
				config::mip_bias_auto.store(automatic);
				config::save();
				log::write("overlay: optimal LOD bias -> %d", automatic ? 1 : 0);
			}
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Keeps textures looking sharp when you lower the resolution.\n\n"
				                  "Leave this ticked. It picks the right amount automatically for\n"
				                  "whatever Resolution Modifier you are using, following NVIDIA's\n"
				                  "own recommendation. Untick it only to set the value by hand.");

			const float optimal = samplers::optimal_bias();

			ImGui::BeginDisabled(automatic);
			float bias = automatic ? optimal : config::mip_bias.load();
			if (ImGui::SliderFloat("LOD bias", &bias, -4.0f, 0.0f, "%.2f"))
				config::mip_bias.store(bias);
			if (ImGui::IsItemDeactivatedAfterEdit())
			{
				// On release only. A slider fires every frame while dragged, and writing the ini at
				// frame rate is the file I/O this project forbids on the present thread.
				config::save();
				log::write("overlay: LOD bias -> %+.2f", static_cast<double>(bias));
			}
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Lower values pull in more texture detail. 0 leaves textures\n"
				                  "exactly as the game drew them.\n\n"
				                  "Go too low and surfaces start to sparkle or crawl as you move.");
			ImGui::EndDisabled();

			ImGui::TextDisabled("Recommended for this resolution: %+.2f", static_cast<double>(optimal));
		}

		void draw_reflex_control()
		{
			static const char *const k_modes[] = { "Off", "On", "On + boost" };
			int mode = config::reflex_mode();

			ImGui::BeginDisabled(!reflex::available());
			if (ImGui::Combo("Reflex", &mode, k_modes, 3))
			{
				config::set_reflex_mode(mode);
				config::save();
				log::write("overlay: reflex -> %d (%s)", mode, k_modes[mode]);
			}
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("NVIDIA Reflex. Makes the game respond a little sooner to your\n"
				                  "mouse and controller by stopping frames from queueing up.\n\n"
				                  "\"On + boost\" also keeps the graphics card at higher clocks for\n"
				                  "a touch more consistency, and uses more power.\n\n"
				                  "You will notice this most when your graphics card is what limits\n"
				                  "your frame rate. Where this game is held back by your processor\n"
				                  "instead, it may make little difference.\n\n"
				                  "Note: turning this on can cancel a frame rate cap set by\n"
				                  "RivaTuner's Reflex mode or the NVIDIA App, until you restart.\n"
				                  "If your frame rate jumps, that is why - Reflex does not make\n"
				                  "a game faster.");
			ImGui::EndDisabled();

			if (!reflex::available())
				ImGui::TextDisabled("Reflex unavailable: %s", reflex::status_text());

			// The "Reflex sleep" dropdown that lived here has gone, run 25 having answered it:
			// after Present costs 2.5% of the frame rate, before Present cost 21%. The setting
			// survives as `ReflexSleepPlacement` in the ini because 0 is the one configuration
			// that cannot collide with another tool driving Reflex - an escape hatch, not a
			// choice, and a control that cannot help a player does not belong in front of one.
		}

	}

	// The AC family's `DlaaDelivery` control is deliberately absent here. The defect it exists for
	// - B24, the DLAA cutscene flicker - cannot occur on this game, and the control's other route
	// would be actively dangerous. See config.h for the full reasoning.

	void register_with_reshade()
	{
		reshade::register_overlay(k_overlay_title, [](reshade::api::effect_runtime *) {
			// ReShade has already opened the window for us; we only draw its contents.

			bool enabled = config::enabled.load();
			if (ImGui::Checkbox("Enabled", &enabled))
			{
				config::enabled.store(enabled);
				config::save();
				log::write("overlay: enabled -> %d", enabled ? 1 : 0);
			}

			ImGui::BeginDisabled(!enabled);

			draw_preset_combo();
			// Adaptive exposure (WL-021) has no control here since WL-022: it is always on for the presets it
			// applies to, and [Debug] AdaptiveExposure=0 in the ini is its recovery hatch (ARCHITECTURE §9).

			// WL-025 (1.2.0): no debug switches here. The WL-023/024 input fixes and the adaptive exposure are the
			// right answer for every player; their [Debug] ini keys are recovery hatches, not choices. The panel
			// holds what a player can judge: Enabled, Preset, Sharpness, LOD bias, Reflex.

			// PHASE 4, and there is deliberately NO CONTROL HERE.
			//
			// Upscaling is not a mode the player picks; it is what the game's own Resolution Scale
			// already means. Below 100% the game renders small and stretches, and this mod replaces
			// that stretch. At 100% there is nothing to stretch and the same code path is DLAA.
			// Both Assassin's Creed mods work exactly this way and neither has ever had a switch.
			//
			// A checkbox here could only do one thing - put the game's blurry bilinear stretch
			// back - and a control whose only setting is "worse" is a support burden, not a feature.
			//
			// So this block is a STATUS LINE. It answers the one question a player actually has:
			// whether the mod is doing the scaling right now, or the game still is.
			{
				const uint32_t rw = status::render_width.load(std::memory_order_relaxed);
				const uint32_t rh = status::render_height.load(std::memory_order_relaxed);
				const uint32_t dw = status::display_width.load(std::memory_order_relaxed);
				const uint32_t dh = status::display_height.load(std::memory_order_relaxed);
				if (rw != 0 && dw != 0)
				{
					if (capture::upscale_engaged())
						ImGui::TextDisabled("Reconstructing %ux%u to %ux%u", rw, rh, dw, dh);
					else if (rw < dw)
						ImGui::TextDisabled("Rendering %ux%u - the game is doing the scaling", rw, rh);
					else
						ImGui::TextDisabled("DLAA at %ux%u - nothing to upscale", rw, rh);
				}
			}

			// Percent rather than 0..1 because that is what the ini stores and what the user
			// thinks in. One unit, three places, no conversion to get wrong.
			float percent = config::sharpness.load() * 100.0f;
			if (ImGui::SliderFloat("Sharpness", &percent, 0.0f, 100.0f, "%.0f%%"))
				config::sharpness.store(percent / 100.0f);
			if (ImGui::IsItemDeactivatedAfterEdit())
			{
				// Only on release. A slider fires every frame while dragged, and writing the ini
				// at frame rate is exactly the file I/O this project forbids on the present thread.
				config::save();
				log::write("overlay: sharpness -> %.0f%%", static_cast<double>(percent));
			}
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Adds definition to the image. 0%% turns it off entirely.\n\n"
				                  "Only the game world is sharpened - menus and the HUD are left\n"
				                  "alone. 20-30%% suits most scenes; high values can look gritty.");

			draw_mip_bias_controls();
			draw_reflex_control();

			ImGui::EndDisabled();

		});

		// No log line here: this runs from DllMain, before our log file is open. The overlay's
		// presence is reported from the first init_device instead.
	}

	const char *title()
	{
		return k_overlay_title;
	}

	void unregister_from_reshade()
	{
		// ReShade drops every overlay this module registered when the add-on is unregistered, so
		// there is nothing to undo here beyond keeping the symmetry obvious.
	}
}
