#pragma once

#include <atomic>
#include <cstdint>

// What the add-on currently believes about the world. Written by the event handlers, read by the
// overlay so it can tell the player something true rather than something hopeful.
//
// Every field here must be a fact we observed, never a setting we asked for. "Preset K is
// selected" belongs in config; "the adapter is NVIDIA" belongs here.
namespace dlssdx11::status
{
	inline std::atomic<uint32_t> frames            { 0 };
	inline std::atomic<uint32_t> device_count      { 0 };
	inline std::atomic<bool>     adapter_is_nvidia { false };
	inline std::atomic<bool>     adapter_known     { false };

	inline std::atomic<uint32_t> display_width  { 0 };
	inline std::atomic<uint32_t> display_height { 0 };

	// The resolution the game is actually RENDERING at, taken from the TAA draw's own output
	// texture. 0 until the first TAA draw is seen.
	//
	// render < display is the game's own Resolution Scale being below 1.0, and it is the only
	// condition under which a pass that stretches the frame back up can exist. The Phase 4 scanner
	// gates itself on exactly that, so at 1.0 it never inspects a draw.
	inline std::atomic<uint32_t> render_width  { 0 };
	inline std::atomic<uint32_t> render_height { 0 };
	inline std::atomic<bool>     hdr_backbuffer { false };

	// The DXGI format of the texture the TAA reads as its current colour, as observed at the draw.
	// 0 until the first capture. Published so the periodic report can say whether the colour chain
	// is still the one the recon measured (24 = R10G10B10A2_UNORM) or something has upgraded it -
	// which is what an HDR mod does, and what flips the `hdr` flag handed to NGX.
	inline std::atomic<uint32_t> taa_colour_format { 0 };

	// Is the game's OWN tonemap (0x0B34EFD7) the one in the pipeline? Set true when its hash is
	// matched at pipeline creation; never set false.
	//
	// The default of FALSE means "we have not seen it yet", not "it was replaced" - and the one
	// consumer, the `hdr` flag in capture.cpp, is written so that the difference cannot hurt:
	// the flag also requires an FP16 colour chain, which on an unmodified game never happens. So
	// on a normal install this field is read but can never change an outcome.
	inline std::atomic<bool>     game_tonemap_present { false };

	// 🔴 THE SWAPCHAIN'S COLOUR SPACE, WHICH IS THE ONLY FACT IN THIS PROCESS THAT IS A STATEMENT
	// ABOUT AN ENCODING RATHER THAN ABOUT A CONTAINER.
	//
	// `game_tonemap_present` above was supposed to be the encoding half of the `hdr` flag, and
	// WL-013 measured that it cannot be: it records the hash the GAME ASKED FOR at pipeline
	// creation, and RenoDX substitutes the bytecode afterwards. We hash first, so we see
	// 0x0B34EFD7 and conclude "the game's tonemap is still in the pipeline" about a pipeline whose
	// shader is RenoDX's linear one. The field is not wrong about what it measured; it was the
	// wrong measurement (ARCHITECTURE §2q).
	//
	// A colour space is different in kind. `DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709` (2) means
	// gamma 1.0 - it is the presentation chain declaring, in the API's own vocabulary, that what it
	// is handed is LINEAR. Nothing downstream re-encodes after us, so a linear swapchain plus an
	// FP16 colour target is two independent facts agreeing, neither of which any add-on can set
	// without meaning it. On an unmodified install this is 0 (sRGB, gamma 2.2) and the flag is
	// false, which is the game's own truth.
	//
	// 0 is not a valid "unset" sentinel (it IS sRGB), so liveness is carried separately rather
	// than inferred from the value - a probe that cannot say whether it ran is the failure this
	// project keeps paying for.
	inline std::atomic<uint32_t> swapchain_colour_space      { 0 };
	inline std::atomic<bool>     swapchain_colour_space_seen { false };

	// Set when a delivery wrote one of the TAA's two render targets and skipped the other for a
	// format mismatch. Sticky: this is a topology fact, not a per-frame one, and the interval line
	// reports it so "DLSS is on screen" and "DLSS reached both targets" stay separable.
	inline std::atomic<bool>     delivery_partial { false };

	// Cumulative, never reset - the periodic log line has its own counters that it zeroes each
	// interval, and the overlay must not consume those. These exist so the panel can report what
	// DLSS actually DID rather than a string someone typed during an earlier phase.
	inline std::atomic<uint32_t> evaluated_total { 0 };
	inline std::atomic<uint32_t> delivered_total { 0 };

	// Frame number of the most recent delivery, stored as `frames + 1` so that 0 means "never".
	//
	// A lifetime total cannot answer "is DLSS running RIGHT NOW" - once it is non-zero it stays
	// non-zero forever, so the panel kept reporting RUNNING after the Enabled toggle was switched
	// off. Current state needs a recency test, not a count.
	inline std::atomic<uint32_t> last_delivered_frame { 0 };
}
