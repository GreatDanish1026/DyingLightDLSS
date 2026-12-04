# Dying Light: findings

Game: Dying Light (Steam build 24076292), Techland Chrome Engine 6, Direct3D 11. Renderer
`rd3d11_x64_rwdi.dll`, engine `engine_x64_rwdi.dll` (exports ~4000 C++ symbols).

## Capture 1 (0.0.1, 2026-12-03, 3840x2160, RenoDX on, GITC Uplift off)

Everything below is drawn on the immediate context; the chain is identical in all three frames.
Back buffer 3840x2160 rgba16f (RenoDX's upgrade).

G-buffer (MRT): rgba8 `#5646a`, rgba8 `#5667a`, rgb10a2 `#563e6`, **rg16f `#5651a` = motion
vectors** (cleared to 0 first), depth **`#5638e` d32s8 (r32g8x24_typeless)**, all 3840x2160.
First full-screen draw into it: ps464ef335.

Post chain at the end of the frame (all full-screen, 3840x2160 viewport):

| # | pixel shader | reads | writes | what |
|---|---|---|---|---|
| 1 | psdfdd12d2 | t0 HDR scene r11g11b10f `#565ca`, t1 exposure 16x16 r32f, t2 bloom 960x540, b0 | `#564c2` rgba16f | compose / tonemap (LDR colour before AA) |
| 2 | ps551570b8 | t0 `#564c2` | `#564ee` rgba8 + depth-stencil `#5638e` | SMAA edge detection (marks stencil) |
| 3 | pscc65fd3f | t0 edges, t1 area tex 160x560, t2 search tex 64x16, b0, b2 | `#5667a` rgba8 | SMAA blending weights |
| 4 | ps2a903a9e | t0 velocity `#5651a`, t1 colour `#564c2`, t2 weights, b0 | `#56496` rgba16f | SMAA neighbourhood blending (velocity in alpha?) |
| 5 | ps417d6be2 | t0 velocity, t1 current `#56496`, t2 history `#566d2` | `#564c2` | SMAA T2x temporal resolve |
| 6 | ps0f74c20c | t0 `#56496` | `#566d2` | copy: this frame's unresolved image becomes next frame's history |

After that: colour grading with a 32x32 LUT (ps4cdbd9ae), psf1b258f6, ps62a653ba to the back
buffer, then the UI (psa935a608 / psf2d5ba75, 4-vertex quads).

cb `#43836` (448 bytes) is b0 of most post passes: a per-frame globals buffer.

Engine variables (registry from DyingLightTweaks): `f_smaa_tx2_on` 1, `f_pp_smaa_tx2_on` 1,
`f_smaa_jitter_on` 1, `i_smaa_index` 0, `f_fxaa_on` 0, `f_mlaa_on` 0. Engine classes
`CmdPPFX_SMAAScreenJitter`, `CmdPPFX_SMAAScreenJitterSetup`, string `SMAA_SUBSAMPLE_INDICES`.

## Capture 2 (0.0.1 + DumpShaders, camera moving)

- **Motion vectors**: the temporal resolve ps417d6be2 samples history at `uv - velocity.xy`:
  velocity = current UV - previous UV (UV units). For DLSS: scale (-width, -height).
- **View constants** b2 (560 bytes) of the SMAA passes: projection matrix rows at +480:
  `[1.036, 0, jx, 0] [0, 1.84177, jy, 0] [0, 0, 0, 0.05] [0, 0, -1, 0]` -> **reversed infinite
  depth, near 0.05**. b2 +224 = (1/w, 1/h, w, h).
- **Jitter**: jx/jy alternate (+0.000130208, -0.000231481) / (-..., +...) = +-0.5/3840, -+0.5/2160
  -> SMAA T2x offsets of a quarter pixel, two positions.
- Jitter source: `CmdPPFX_SMAAScreenJitterSetup` (vtable engine+0x8c11f8, method engine+0x75e070):
  index = frame & 1, offset = table at **engine+0xa14c90** (.data, writable):
  `(0.25, -0.25), (-0.25, 0.25)` pixels -> engine vec3 variable `v_smaa_offset` (registry vec3 table
  +0x170, setter engine+0x769f40) and int `i_smaa_index`. `CmdPPFX_SMAAScreenJitter` (vtable
  engine+0x8c1250) sets a flag at render-context +0x1049 when `f_smaa_jitter_on`-style checks pass.
  Plan: write the frame's Halton offset into both table entries every present; read the jitter
  the frame really used back from the projection (b2 +488 / +504) at the resolve pass.

## How 1.0.0 works

### DLSS / FSR in place of SMAA T2x

- Edge pass ps551570b8: its depth-stencil view is the scene depth (`#5638e`, d32s8), copied to r32f
  (depth.hlsl) at the resolve.
- Weights pass pscc65fd3f: the CPU copy of b2 gives the projection, so the jitter the frame really
  used is read back from P02/P12 (+488 / +504); near plane 0.05, reversed infinite depth; vertical
  FOV for FSR from P11 (+500).
- Resolve pass ps417d6be2 is skipped: its t1 (pre-AA colour, rgba16f with RenoDX) goes to DLSS or
  FSR with the velocity G-buffer target (scale (-w, -h)) and depth, and the result is written where
  the resolve would have put it. The SMAA edge / weights / blend passes still run (cheap).
- Jitter: the add-on writes Halton offsets into the SMAA jitter table (engine+0xa14c90);
  ceil(8 / scale^2) phases, 16..72. (1.0.0 wrote both entries every present; see 1.0.1.)
- Mip bias log2(scale) for the game's material samplers, swapped in at push_descriptors.

### Render scale

- Screen-sized buffers take their size from the rd3d11 renderer (`*(engine+0xa40220)`, vfunc +0x118
  width / +0x120 height), read at four engine sites: the buffer allocation loop engine+0x751a4c /
  0x751a6d and the declare function engine+0x780df2 / 0x780e14. The add-on redirects those four
  calls (through a slot page near the engine) to return the scaled size, rounded to a multiple of 8.
  Checked against the engine's timestamp.
- With a scaled render, the post passes after the resolve (grading ps4cdbd9ae, copy ps0f74c20c,
  psf1b258f6, ps62a653ba) are redrawn into full-size stand-ins (render target / texture swap, full
  viewport and scissor, no depth-stencil); the UI then draws at full size.
- `f_screen_scale_x/y` (IGame::SetScreenScale) is TV overscan only: a dead end.

### Live mode change (rebuild)

- The engine registers device-lost / reset callbacks with rd3d11 (rd3d11 timestamp 1783270942: lost
  list at 0x78500 / count 0x78508, reset list 0x78520 / 0x78528, run at rd3d11+0x39c05 / +0x39dc1
  around a swapchain resize). The engine's lost callback (engine+0x736c40) frees the screen buffers
  (engine+0x752090), its reset callback (engine+0x736e70) allocates them again (engine+0x7518a0).
  The add-on sets the new scale and runs both lists at present.
- RenoDX upgrades rgba8_typeless screen targets (usage 0x1cc4) to rgba16f, but only swapchain-sized
  ones, by index among those, until its list is complete: once, at the first creation. So the
  add-on records the final formats of the buffers the engine creates before the first present
  (keyed format, usage, divisor, ordinal: 3 of them) and replays them on every rebuild; and it
  starts at full size, switching to the saved scale after 120 resolve frames once the game window's
  client area has the screen size (a start at a scaled size would get no upgrades).
- The game's own reset (byte +0xa8 of the game object `*(engine+0xa3f3c0)`, run by the game loop
  engine+0x2309d0 when its window +0x3c8 has focus) goes through rd3d11 SetMode, which recreates the
  ShadowLib context: crashed in the menu. Not used.
- Shadow pass: rd3d11 records the engine's commands and runs them later. Command 0x33 (recorded by
  rd3d11+0x3d3b0, renderer vtable 0x6ff28 slot +0x4b0, from the engine's post-process command
  engine+0x75c5f0) hands GFSDK ShadowLib two texture wrappers (+0x1c0, +0x1d0 of its data; view at
  wrapper +0x18, else +0x20). One recorded before a rebuild and run after it carries freed wrappers
  ([wrapper+0x18] = 0x100000000), and ShadowLib crashed at GFSDK_ShadowLib+0x1215a. The call at
  rd3d11+0x312e3 (E8 -> 0x3e100) is redirected through the add-on, which skips the command when
  either view is no longer alive (ReShade's view tracking): one frame without the shadow update.

### FSR bridge

- The bridge's Direct3D 12 device is released as soon as FSR stops being used. ReShade reports
  that device's objects to add-ons too, so every device and command-list event ignores devices
  that aren't Direct3D 11: the release reported a destroyed device from inside a draw, and the
  add-on shut itself down there (0.4.8 crash). A Direct3D 12 device still alive at exit crashed in
  the NVIDIA driver (0.4.7).

## 1.0.1: blinking sun shadows with the Halton jitter

- Symptom: sun-lit / shadowed areas blinked with Halton on, standing still or moving, with DLSS and
  with FSR; never with the game's two offsets. Two Halton positions or a quarter of the jitter size
  still blinked; one position (a constant offset) didn't.
- Cause: the engine reads entry [frame & 1] of the table (frame = renderer `*(engine+0xa40220)`
  vfunc +0x218) on its own thread, several times per frame: every camera update (engine+0x7a5a30
  -> camera +0x174/+0x178, then camera update engine+0x7643d0) and the shaders' `v_smaa_offset` /
  `i_smaa_index` (engine+0x75e070). Writing both entries at present changed the offset in the middle
  of a frame. Fix: write only entry [(frame + 1) & 1] once per engine frame (the first write also
  fills the current one), like the game's fixed table; fallback to both entries if the counter
  can't be read.
- Ruled out on the way (all measured): the shadow cascades and lookup matrices are bit-identical
  frame to frame; the sun shadow mask (Scene("shd"): stencil passes, then one 36-index box per
  cascade, ps458ed76d / ps50ad8ce0 / ps6f2a3df5 / ps3eaf364d with vs2dbea2bb, cb2[9] = pixel -> view
  ray, cb2[8] = depth -> linear, cb2[18..20] = view -> shadow, 4x4 comparison PCF; then cloud
  shadows ps681ed03b) rebuilds positions with exactly the scene's jitter, which is also what DLSS
  gets; PCSS (NVShadows / ShadowLib command 0x33, only with PCSS on), HBAO+, the DLEiF mod.
- Orthographic cameras (camera +0x229, the 4 sun cascades) use camera +0x174/+0x178 for their own
  texel snapping (different per cascade): leave them alone.
- The camera update builds the projection from the near-plane window (+0x150 l, +0x154 r, +0x158 b,
  +0x15c t, +0x160 n, +0x164 f), adds the jitter to the finished matrix (engine+0x6721a0), then
  tail-calls engine+0x764270 for view*proj (+0xb0) and the frustum corners (+0x180..+0x1d8) from the
  unjittered window. 1.0.1 hooks it (5-byte jmp over `sub rsp, 0x88`) and, for perspective cameras
  while Halton is on, moves the window by -j*(size)/2 instead, so the corners carry the jitter; the
  projection comes out the same.

## 1.1.0: effect mask

- Method from RE7DLSS-DX11: a copy of the scene colour before the effects, compared with the
  finished colour; where they differ (relative change, threshold 0.05, gain 4) an r8 mask goes to
  DLSS `pInBiasCurrentColorMask` and to FSR as the reactive mask.
- Copy point: render_loop's `SetRenderTargetsView("_Z1_RG11B10F_A__L8_B")` after fog, sky and
  clouds = the first 2-RTV bind {scene colour 1_RG11B10F_A (r11g11b10f), 1_L8_B (r8unorm), same
  size} straight after a 1-RTV bind of the same colour with depth. After it: heat haze, water,
  transparents, refraction, rain. Found every frame in testing, at DLAA and after a live switch
  to 0.5 scale.
- Mask made at the compose pass psdfdd12d2 (t0 = finished scene colour), before DLSS/FSR runs.
- The DoF composite psfcca8878 also writes into the colour after the transparents, so out-of-focus
  areas in cutscenes can be marked too (accepted).
- Tested: red covers effects and not geometry; trails behind effects are shorter with it on.

## 1.1.0: sharpening, Reflex, exposure

- DLSS sharpness: rcas.hlsl on DLSS's output (copied first, sharpened back into it), before the
  effect-mask view and the copy into the game's target. Default 0 (user's choice).
- Reflex through NVAPI without the SDK: nvapi64.dll `nvapi_QueryInterface` with the ids from
  NVIDIA/nvapi `nvapi_interface.h`: Initialize 0x0150e828, D3D_SetSleepMode 0xac1ca9e0,
  D3D_Sleep 0x852cd1d2, D3D_SetLatencyMarker 0xd9984c05, D3D_GetLatency 0x1a587f9c. (A wrong
  SetSleepMode id made the lookup return null on the first try.) On the game's native D3D11
  device: SetSleepMode when the mode changes; at ReShade's `present` the submit-end/present-start
  markers, at `finish_present` present-end, then Sleep and simulation start; simulation end and
  submit start at the frame's first draw on the immediate context. No hook in the game's own
  simulation, so the wait sits on the presenting thread. Felt more responsive in testing; default
  On. Struct layouts from nvapi.h (pack 8); the size is in the version, so a wrong size is refused:
  NV_LATENCY_MARKER_PARAMS_V1 is 88 bytes (an NvU64 rsvd0 after markerType). Built at 80 bytes
  first, every marker was refused and GetLatency returned an all-zero report (it zeroes everything
  when too few frames are valid); Reflex's wait still worked.
- Exposure: the compose pass psdfdd12d2 reads t1 = the 16x16 r32f adapted luminance (written by
  ps977c9e29 from the current and last frame's luminance, read by the bloom passes too), so the
  image DLSS gets is already exposed. "Use the game's exposure" passes a 1x1 r32f of 1.0 instead of
  DLSS's auto-exposure. Default off (user's choice).

### Seen once, not the add-on

- A crash 8 s after launch at rd3d11+0x43bb3: the main thread walks rd3d11's list of 0x40-byte
  texture wrappers (rd3d11+0x793a0, appended at 0x42a8f without a lock) while another thread grew
  and moved it. The game's own race.
