# Changelog

Releases: https://gitlab.com/onerag90/fe3h-recomp/-/releases

## Unreleased

## 0.1.3 (2026-11-01)

Update by unzipping over your existing folder: no new game code setup needed. Shaders are translated again once after
updating, so expect some pop-in the first time you see each area.

### Fixes
- **The Internal resolution setting works again.** Since before 0.1.0 it had no effect: every setting rendered at
  1080p. FE3H marks its render targets as writable by compute shaders, and those were never scaled. They are again;
  the rare one a compute shader really writes into stays at the game's size.
- **Internal resolution now starts at 1x (1080p).** Settings files from earlier versions, which saved "Match display"
  while it did nothing, start at 1x too, so nothing changes until you pick something else.
- **Battles on slower GPUs:** most of a battle frame goes to one lighting pass whose cost grows with the pixel count.
  On a laptop RTX 3050 Ti, 75% resolution took battles from the game's 30 fps mode to about 45 fps.

### For testers
- `LARECOMP_SCF=1` translates shaders as structured code (if / loops) instead of one jump table. Off by default: it
  works, but didn't make the battle lighting faster.

## 0.1.2 (2026-11-01)

Update by unzipping over your existing folder: no new game code setup needed. All shaders are translated again once
after updating, so expect some pop-in the first time you see each area.

### Fixes
- **Lighting on GPUs with only 64-lane compute (e.g. RX 580):** blocky, flickering lighting fixed. FE3H's light
  culling expects 32-lane groups; on these GPUs each half of a 64-lane group now plays one.
- **A battle effect that was missing everywhere is back:** its shader uses a texture lookup with explicit
  derivatives (TXD), which the shader translator didn't know, so the effect was skipped every frame.
- **Steam Deck / Proton:** page write tracking is on again (0.1.1 switched it off under Wine, which made one Deck
  slower: about 15 fps instead of 22 in the monastery). It is timed at startup and switched off where that test finds
  it slow; the log says what it measured (`[vk] page write tracking: ...`).

### Known issues
- **Steam Deck with Proton-CachyOS:** the game can run at 1-3 fps even on the title screen. Add
  `LARECOMP_NO_WRITE_WATCH=1 %command%` to the game's launch options in Steam. The startup test
  doesn't catch this case yet.
- **NVIDIA GPUs:** black squares can appear over characters, and a hard shadow line across walls and floors in the
  monastery. Under investigation.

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
