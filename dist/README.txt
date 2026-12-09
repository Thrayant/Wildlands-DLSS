DLSS for Tom Clancy's Ghost Recon Wildlands
===========================================

Replaces the game's own temporal anti-aliasing with NVIDIA DLSS. You get a sharper, steadier image
at your native resolution, plus optional NVIDIA Reflex.

Turn the game's own Resolution Scale down and DLSS reconstructs the frame back to full display
resolution instead of the game's plain stretch - so it buys frame rate as well. Measured on this
game at 3440x1440: 32% faster at 50% Resolution Scale than DLSS at native.

Requires an NVIDIA RTX graphics card.

Single-player only. Do not use this, or any other mod, in the game's online modes.


WHAT'S NEW IN 1.2.0
-------------------

  * Daylight skies no longer settle into streaks with preset K after you stop moving. The fix
    below for night scenes was lifting bright skies too far for K; it now stops short of that.

  * Less smear behind vehicles at night. Their headlights, tail-lights and shadow could be
    dragged along behind them on the road; DLSS now sees night scenes scaled to their brightness.

  * The screen edges smear less while panning on presets J and K: the game's vignette was being
    fed into DLSS. It is now put back on after DLSS instead.

  * DLSS is told where the game's samples really are. Below 100% Resolution Scale the game moves
    them by less than its own settings say (half as much at 50%), and the mod passed on the wrong
    figure.

  * Steadier motion information for vehicles, characters and wind-blown grass, at every
    Resolution Scale: it carried a quarter-pixel wobble meant for the game's own anti-aliasing.

  * Your LOD bias setting is now remembered. The panel always had it; it reset at every launch.

  * The settings file is tidier, and every fix has an off switch in its [Debug] section.


WHAT YOU NEED
-------------

An NVIDIA RTX graphics card, and the game. Everything else is in this archive, including NVIDIA's
DLSS runtime.


INSTALLING
----------

Copy all of these next to GRW.exe:

    dxgi.dll
    Wildlands-DLSS.addon64
    Wildlands-DLSS.ini
    ReShade.ini
    ReShadePreset.ini
    nvngx_dlss.dll

If you already have a newer nvngx_dlss.dll you prefer, keep yours - the mod uses whichever copy is
next to the game.

Then start the game and press HOME to open the settings panel.

To uninstall, delete those files. Nothing else is changed and nothing is written to your game's own
settings.

The mod writes no log files. The only file it creates is Wildlands-DLSS.ini, which remembers your
panel settings. (If it ever crashes it will leave one Wildlands-DLSS.crash.log naming what faulted,
with the registers and a stack walk - that is the one thing worth having when something goes
wrong.)


SETTING IT UP
-------------

In the GAME'S OWN video options:

  * Anti-aliasing - leave it ON. That is the pass the mod takes over; turned off there is nothing
    for DLSS to replace and the mod will quietly do nothing. If there is more than one option, use
    the highest.

  * Sharpen - the game has its own sharpening slider, and it stacks with the mod's. If the picture
    looks over-sharpened, turn one of them down.

In the MOD'S panel (HOME):

  * Preset - which DLSS model to use. K is the default: the sharpest, and cheap.

    K's one weakness here is driving: in daylight it can leave a faint ghost of the vehicle's
    underside on the road just behind it. L and M (newer models) and F (older, cheaper, softer)
    do not. Measured on an RTX 3090 at 50% Resolution Scale, M costs about twice what K does and L
    a little more than M; on RTX 40 and 50 series cards both are cheap. F costs less than K, and
    the Sharpness slider puts back what it softens.

  * Sharpness - off by default. 20-30% suits most scenes. This is applied to the game world before
    the HUD is drawn, so menus and the HUD are never sharpened.

  * Optimal LOD bias - leave this ticked. It sets texture sharpness to NVIDIA's recommendation for
    your Resolution Scale. Untick it to set the value yourself with the slider underneath; lower
    is sharper, too low and surfaces sparkle when you move.

  * Reflex - see the note below.

Your settings are saved automatically and remembered between sessions.


REPORTING A PROBLEM
-------------------

Logging is off, so there is nothing to send until you turn it on. Open Wildlands-DLSS.ini in
Notepad, change

    LogLevel=0     to     LogLevel=2

then play until whatever you are reporting happens, quit the game, and attach Wildlands-DLSS.log.
Set it back to 0 afterwards. It costs nothing to leave on, it just writes a file you do not need.

If you are reporting a CRASH, do exactly the same and just let it crash - do not quit first. The
log is written line by line as the game runs, so the last thing in it is the last thing that
happened; a crash loses nothing. Attach Wildlands-DLSS.crash.log too if one appeared next to it:
it names the module that faulted, and if that module is not Wildlands-DLSS.addon64 the crash is
somewhere else - the game, the driver, or another mod - and the report is still what shows it.

Two things to watch. The log is emptied every time the game starts, so send the one from the run
that went wrong rather than launching again first. And it records your settings and what the mod
found on your hardware - nothing personal, and you are welcome to read it before sending it.


YOUR ANTIVIRUS MAY FLAG dxgi.dll
---------------------------------

Windows Defender and some other scanners flag it, usually as "Trojan:Win32/Wacatac" or similar. It
is a false positive and you can check that for yourself:

  * The detection name ends in "!ml", which means it came from Defender's machine-learning guess
    rather than from a signature matching known malware.

  * dxgi.dll is a build of ReShade, an open-source tool used by millions of people. It works by
    loading itself into the game and intercepting graphics calls - which is also what a lot of
    malware does, and heuristic scanners cannot tell the difference from behaviour alone.

  * Every ReShade build hits this, including official ones. So does almost every graphics mod that
    injects a DLL.

If you would rather not take that on faith, upload the file to VirusTotal and look at how many
engines flag it and which. If you are not comfortable, do not install the mod - that is a perfectly
reasonable call and no explanation here should talk you out of it.

To use it, add an exclusion for your Ghost Recon Wildlands folder in Windows Security, or restore
the file from Protection History after Defender quarantines it.


THINGS WORTH KNOWING
--------------------

Single-player only. The game ships with EasyAntiCheat for its online modes. This mod does not touch
it in any way, but no graphics mod belongs in a multiplayer session - remove it before going
online.

No HDR of its own. The game has no HDR output mode, so there is nothing here to support directly.

RenoDX HDR works alongside this, as of 1.1. Earlier versions of this file said not to install it;
that advice is withdrawn. The RenoDX add-on for this game (the "Anvil Next 2" one, which also
covers Unity and Syndicate) replaces the game's tonemapper and widens its colour buffers, and this
mod now handles both correctly - upscaling engages, DLSS is told the right thing about the colour
it is given, and the finished frame reaches the screen. All three of those were broken before 1.1
and none of them announced itself.

One thing that is NOT fixed, and is not this mod's to fix: with RenoDX active at Resolution Scale
0.5, the picture is blown out - washed highlights rather than real HDR. That happens identically
with this mod disabled, so it sits on the RenoDX side and is worth raising there. Everything above
works regardless of it.

Other HDR add-ons are untested. The mod watches the colour chain and says what it finds in its log
(LogLevel=1 in Wildlands-DLSS.ini), so if one of them causes trouble the log is the place to look.

DLSS itself has a cost - about 3.7 ms a frame, measured here. On this DirectX 11 game the DLSS call
has to wait for the graphics card each frame, which is a limitation of DirectX 11 and not something a
mod can remove. At 100% Resolution Scale, expect DLSS to buy you image quality and charge you for it.

That cost does NOT go up when you lower the Resolution Scale - it is set by the resolution DLSS
OUTPUTS, and it measured 3.63-3.70 ms in every mode. So dropping the scale buys back all of the
game's own rendering for free. That is why upscaling is worth having on this game, and why running at
100% is the expensive option.

It antialiases superbly. It does not reconstruct much. DLSS recovers detail by accumulating samples
that land in different parts of each pixel, and games built for it move the camera through eight
positions to make that possible. Wildlands uses two, close together on one diagonal, so most of each
pixel is never sampled no matter how long you look at it. That is the engine's own 2x temporal AA
and no mod can change it (1.2.0 makes sure DLSS at least knows exactly where those two samples are).
Expect a very stable, clean picture and a far better stretch than the game's own - not the "50%
looks like native" result DLSS gets in games built around it.

Reflex "On" does very little in this family of game, and that is expected. Reflex reduces input lag
by stopping frames queueing up ahead of your graphics card - but DLSS's DirectX 11 path already
keeps that queue empty every frame, so there is usually nothing left for Reflex to do. It costs
nothing either, so it is included. If you turn it on and notice no difference, that is the normal
result, not a fault.

"On + boost" is a different thing wearing the same name, and it is the one that can change your
frame rate. It keeps the graphics card from dropping its clocks during the stretches where your
processor is the limit. HOW MUCH IT HELPS DEPENDS ON YOUR CARD'S CLOCK SETTINGS. On one RTX 3090 it
was worth about 10% on a heavily undervolted Afterburner profile and nothing at all on a performance
overclock, because a card already held at high clocks has nothing for it to recover. If you undervolt
or run into a power limit, try it.

What it must NOT do is cost you frame rate. If it does, set ReflexSleepPlacement=0 in the [Debug]
section of Wildlands-DLSS.ini - that hands the timing entirely to the driver and cannot conflict with anything
else you have running. It is worth trying if you also use RivaTuner or Special K.

Turning Reflex on can also CANCEL A FRAME RATE CAP you set somewhere else, until you restart the
game. If your frame rate jumps up when you enable Reflex, that is what happened - Reflex does not
make a game faster. RivaTuner's "NVIDIA Reflex" limiter mode and the NVIDIA App's "Max Frame Rate"
both work through the same driver setting Reflex uses, and this mod sets it to "no cap" because
imposing one you did not ask for would be worse. If you want a cap and Reflex together, use a
limiter that does not go through Reflex: RivaTuner's default (front edge sync) mode, or the game's
own frame limit.

Edge smearing while panning the camera on presets J and K: 1.2.0 removes its main cause (the game's
vignette was being fed to DLSS). Objects entering from off-screen can still soften for a moment -
there is nothing for DLSS to reconstruct them from yet. Presets F, L and M are the least prone.

Fire, smoke and other transparent effects can trail slightly. The game does not provide motion
information for them, so no upscaler can track them correctly.


OTHER MODS
----------

This mod is a ReShade add-on and coexists with other add-ons. The included dxgi.dll is a ReShade
6.8.0 build with its interface reduced to this mod's panel; add-on support is fully intact.

If you already have ReShade installed, replace its dxgi.dll with this one, or use your existing
ReShade and copy only Wildlands-DLSS.addon64 and Wildlands-DLSS.ini.


CREDITS AND LICENCES
--------------------

This mod is original work. It includes and links against software belonging to others - ReShade,
AMD's FidelityFX sharpening, Dear ImGui and NVIDIA's DLSS and Reflex - each of which is credited
with its licence in THIRD-PARTY-LICENCES.txt. Please read it.

Not affiliated with or endorsed by NVIDIA, AMD, Ubisoft or the ReShade project. Please report
problems with this mod here, not to them.
