# Changelog

Releases: https://gitlab.com/onerag90/fe3h-recomp/-/releases

## Unreleased

- **Faster on GPUs that read system memory slowly** (laptop GPUs, Steam Deck, PCIe 3.0 systems): the lighting data
  the game's shaders read for every pixel now stays in video memory. Buffer textures are read from device-local copies,
  and what the game's compute shaders write is mirrored on the GPU instead of being read back from system memory.
- **Steam Deck / Proton:** page write tracking is now measured at startup instead of decided by platform. Its cost
  differs a lot between Proton builds: on one Deck it helped (about 22 fps against 15 without), on another
  (Proton-CachyOS) it held the title screen at 3 fps. When it's slow it is switched off, and the log says what it
  measured (`[vk] page write tracking: ...`).
- **A battle effect that was missing everywhere is back:** its shader uses a texture lookup with explicit
  derivatives (TXD), which the shader translator didn't know, so the effect was skipped every frame.
- **Lighting on GPUs with only 64-lane compute (e.g. RX 580):** blocky, flickering lighting fixed. FE3H's light
  culling expects 32-lane groups; on these GPUs each half of a 64-lane group now plays one.

## 0.1.1 (2026-10-31)

Fixes for the first round of reports, plus keyboard and mouse controls. Update by unzipping over your 0.1.0 folder:
no new game code setup needed.

### Fixes
- Crash right after the title screen on Intel Arc and older AMD GPUs (e.g. RX 580): a texture wider than some
  drivers allow; textures are now capped at the GPU's limits.
- The error dialog only says to update the graphics driver when no Vulkan 1.3 GPU was found; other errors say it's
  probably a bug and point to the log.
- Steam Deck / Proton: page write tracking, very slow under Wine, is switched off there.

### Keyboard and mouse
- New keyboard defaults: WASD move, E / Q confirm / back, F / R = X / Y, Z / C = L / R, 1 / 3 = ZL / ZR,
  Tab / M = Plus / Minus, arrows = d-pad, I / J / K / L = camera. All remappable under F1 → Controls.
- Mouse camera: hold the right button (or set Controls → Mouse camera to Always), with sensitivity and invert.
- Left click is A; the wheel steps up / down through menus, Shift + wheel (or tilting it) left / right.

## 0.1.0 (2026-10-30)

First release: *Fire Emblem: Three Houses* (Switch, version 1.2.0) as a native Windows program, built on
[LAS Recomp](https://github.com/peiikai/LASRecomp). No game files or code included: the start screen recompiles the
game from your own dump.

- The monastery, battles (combat arts and gambits with their cut-ins), cutscenes, the calendar and Cindered Shadows
  playable at 60 fps, with higher internal resolutions, SMAA and FSR 1.
- Audio: splitter routing, I3DL2 reverb, the game's effect send / return. Movies through FFmpeg.
- DLC: the Expansion Pass, Cindered Shadows and the bonus waves, from your own files.
- Cheats: Atmosphere-format cheats from your own `cheats.txt`, including code-patching ones (Rebuild game code).
- Shader translator additions for FE3H (lane masks, LEA, atomics and reductions, subroutine calls, image stores);
  shader translations cached on disk and prewarmed at launch, so areas and effects seen before don't stutter.
- One-time setup of about 6 minutes on an 8-core CPU (long functions compile in parallel).
