**NVIDIA DLSS for Tom Clancy's Ghost Recon Wildlands** - the same archive as on [Nexus Mods](https://www.nexusmods.com/ghostreconwildlands/mods/119).

Requires an NVIDIA RTX graphics card. Single-player only.

### Install

Unzip `Wildlands-DLSS-1.2.0.zip` and copy all of its files next to `GRW.exe`. Start the game and press **Home** for the settings panel. `README.txt` in the archive has the full guide, including what to do if your antivirus flags `dxgi.dll` (a ReShade build - a known false positive).

Updating from 1.1.1: replace all files, or keep your old `Wildlands-DLSS.ini` to keep your panel settings - every new setting takes its default when missing.

### What's new in 1.2.0

Found by capturing exactly what DLSS receives in the game and replaying it through DLSS offline.

- Daylight skies no longer settle into streaks with preset K after you stop moving.
- Less smear behind vehicles at night (headlights, tail-lights and their shadow dragged along the road): DLSS now sees night scenes scaled to their brightness.
- Less edge smear while panning on presets J and K: the game's vignette was being fed into DLSS; it now goes back on after DLSS.
- Below 100% Resolution Scale, DLSS is told where the game's samples really are - the game moves them by less than its own settings say (half as much at 50%).
- Vehicles, characters and wind-blown grass get steadier motion data at every Resolution Scale.
- The LOD bias setting is remembered between sessions.
- `ReflexSleepPlacement` in the ini works again.
- Tidier settings file; every fix has an off switch in its `[Debug]` section.

`dxgi.dll` and `nvngx_dlss.dll` (DLSS 310.9.1) are identical to 1.1.1.

### Archive

`Wildlands-DLSS-1.2.0.zip` - 8 files, 33 574 596 bytes  
SHA-256 `e910ace6c1411095978493425c2457e2b63a12f6e34def03b011185a42f88283`

Third-party components and their licences: `THIRD-PARTY-LICENCES.txt` in the archive.
