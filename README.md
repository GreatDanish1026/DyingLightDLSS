# DyingLightDLSS 1.1.0

ReShade add-on for **Dying Light** (the 2015 game, PC, DirectX 11) that replaces the game's
temporal SMAA (SMAA T2x) with **NVIDIA DLSS** or **AMD FSR 3.1 / FSR 4**, for native anti-aliasing
or upscaling.

- **Native anti-aliasing** (DLAA mode): DLSS or FSR anti-alias the image at full resolution in
  place of SMAA T2x, using the game's own motion vectors and depth.
- **Upscaling**: Quality (67%), Balanced (58%), Performance (50%) and Ultra Performance (33%). The
  game has no resolution scale of its own; the add-on renders the 3D scene at the chosen scale, and
  DLSS or FSR scales it back up to your screen resolution before colour grading and the HUD, which
  stay at full resolution.
- **Mode changes apply live**: picking another mode in the overlay rebuilds the game's screen
  buffers at the new size within a frame, with no restart.
- **Upscaler**: Automatic (DLSS on NVIDIA RTX cards, FSR on others), DLSS, or FSR, also switchable
  live. AMD's FSR runtime is Direct3D 12 only, so FSR runs on a Direct3D 12 device next to the
  game's, with the images shared between the two; on Radeon cards that support it, AMD's runtime
  picks FSR 4.
- **Camera jitter**: SMAA T2x only alternates between two sub-pixel positions. The add-on gives the
  game a Halton sequence instead (more positions at lower render scales), which DLSS and FSR need
  for fine detail.
- **Effect mask**: fire, smoke, particles, water, rain and heat haze have no motion vectors, so
  they leave trails. The add-on marks where they were drawn (the scene colour before and after
  them) and tells DLSS and FSR to trust the current frame there, which shortens the trails.
- **Sharper textures** when upscaling (mip bias, as NVIDIA recommends), following the mode.
- **Sharpness** sliders for FSR (its own) and DLSS (AMD's RCAS after DLSS, since DLSS no longer
  sharpens itself); both off by default.
- **NVIDIA Reflex** (on by default, NVIDIA cards): lower input lag. The driver holds the CPU back
  so frames don't queue up in front of the GPU; works with DirectX 11.
- **DLSS model**: Automatic, J, K, L or M.
- If DLSS or FSR can't run, the game's own SMAA T2x stays on and the overlay says why.

## Requirements

- Dying Light (the 2015 game), PC version. Developed on the Steam build (24076292).
- DLSS: an NVIDIA RTX graphics card. FSR: any graphics card with Direct3D 12 support, Windows 10 or
  later.
- **ReShade 6.8 or later with add-on support** ("ReShade with full add-on support" on
  reshade.me), installed for `DyingLightGame.exe` with the DirectX 10/11/12 API (it becomes
  `dxgi.dll`).
- The game's **anti-aliasing setting on** (SMAA T2x): the add-on takes the place of that pass.

## Install

1. Install ReShade with add-on support for `DyingLightGame.exe` (DirectX 10/11/12). No effects are
   needed.
2. Copy the contents of the zip's `DyingLightDLSS` folder into the game folder (where
   `DyingLightGame.exe` is).

The zip contains:

- `DyingLightDLSS.addon64` (the add-on).
- `nvngx_dlss.dll`: NVIDIA's DLSS 310.9.16.
- `amd_fidelityfx_loader_dx12.dll`, `amd_fidelityfx_upscaler_dx12.dll`: AMD's FSR SDK 2.4.0 runtime.
- This README, third-party notices and licences.

To uninstall, delete those files (and ReShade, if you don't use it otherwise).

## Settings

ReShade overlay (Home key), Add-ons tab, **DyingLightDLSS**; saved in `ReShade.ini` under
`[DyingLightDLSS]`.

A status line at the top says what is running. Hover over a setting for a short explanation.

- **Upscaling**
  - **Enabled**: DLSS or FSR in place of the game's SMAA.
  - **Upscaler**: Automatic, DLSS or FSR.
  - **Mode**: DLAA or an upscaling mode; the line below shows the render resolution.
- **Image**
  - **DLSS model** (DLSS only).
  - **Sharpness**: DLSS's or FSR's, 0 (off) by default.
  - **Texture detail** (on, upscaling modes only): the mip bias for sharper textures.
  - **Effect mask** (on): shorter trails behind effects.
- **Latency**
  - **NVIDIA Reflex**: Off, On (default) or On + Boost (keeps the GPU clocks up).
- **Advanced** (collapsed):
  - **Testing**:
    - **Use the game's exposure** (DLSS, off): DLSS is told the image is already exposed (the game
      applies its eye adaptation before the upscale) instead of estimating exposure itself.
    - **Show the effect mask**: red where effects were drawn.
    - **Halton jitter** (on; off uses SMAA's two offsets and gives a softer image).
    - Jitter direction flips, motion-vector and colour-input options (not needed so far).
  - **Status**: readouts.
  - **Frame capture** (development).

## Notes

- **Starting in an upscaling mode**: the game starts at full resolution and switches to the saved
  mode a couple of seconds after the first frames. That keeps HDR add-ons such as RenoDX working:
  RenoDX upgrades the game's screen buffers to HDR formats only when they are created at the screen
  size, and the add-on re-applies those formats whenever it rebuilds them.
- Developed and tested with RenoDX's Dying Light HDR mod installed; without it the game is SDR and
  the add-on works on that image.
- Effects before the upscale (bloom, the scene's tonemapping) run at the render resolution; colour
  grading, the final passes and the HUD run at full resolution after DLSS or FSR.
- Right after a mode change, the game's shadow pass may skip one update (the log counts these); a
  command the game recorded before the rebuild would otherwise use freed buffers.
- If the NVIDIA app's DLSS override (model preset) is set, the driver uses that model whatever the
  DLSS model setting here says.
- Reflex: use it or the NVIDIA Control Panel's Low Latency Mode, not both.
- Not supported: frame generation (the game renders with DirectX 11 only).
- `DyingLightDLSS.log` next to the game's exe records what the add-on found and did.
- Upscaling patches the game's engine, so it is tied to the game build it was made for (Steam
  build 24076292, the current one). On another build the Advanced section says "unknown game
  build" and only DLAA is available.

## Building

Visual Studio 2022 or later with the C++ tools. `.\build.ps1` builds `bin\DyingLightDLSS.addon64`;
`-Install` copies it and the runtimes into the game folder (`-GameDir`, or a `gamedir.txt` with the
folder); `-Package` makes the release zip. The DLSS and FSR runtimes (not in git) go in
`third_party\bin` and `third_party\fidelityfx\bin`. How the game renders and what the add-on does
with it: `docs/FINDINGS.md`.

## Licence

MIT (LICENSE). Third-party licences in `DyingLightDLSS-licenses` and THIRD_PARTY_NOTICES.txt.

## Changes

- **1.1.0**:
  - Effect mask: shorter trails behind fire, smoke, particles, water and rain with DLSS and FSR
    (on by default, setting `EffectMask`).
  - NVIDIA Reflex, on by default (setting `Reflex`: 0 off, 1 on, 2 on + boost).
  - DLSS sharpness slider (`DlssSharpness`, 0 by default).
  - Use the game's exposure for DLSS (`GameExposure`, off by default).
- **1.0.1**: Fixed blinking sun shadows (and lit areas) with the Halton jitter on. The add-on
  changed the jitter at any moment, so parts of a frame could get one position and the rest the
  next; it now writes only the jitter of the frame the game will draw next, as the game's own
  two-entry table works. The camera's frustum corners now carry the jitter too.
- **1.0.0**: first release.
