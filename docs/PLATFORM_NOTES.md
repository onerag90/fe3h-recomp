# FE3H Recomp: Platform Notes

The FE3H-specific companion to the general recomp playbook (kept separately). This covers what's particular to this
project: Nintendo Switch, the LAS Recomp base, and the drivers we've met. No analysis of the game's own code goes here.

## Base and workflow
- **Base:** a fork of LAS Recomp (branch `fe3h`; upstream: github.com/peiikai/LASRecomp). It has
  drifted far from upstream; port upstream fixes selectively, by topic (as with the romfs-from-folder change), rather
  than merging.
- **Repo:** git.onerag90.de/recomps/fe3h-recomp (self-hosted Forgejo). Changes arrive as patches: `git am <name>.patch`, then
  `make -j$(nproc)` in the MSYS2 UCRT64 shell.
- **Release:** bump `FE3H_VERSION` (runtime/ui/launcher.mm), date the CHANGELOG section, `make dist`, push, tag
  `vX.Y.Z`, release on git.onerag90.de with notes and `build/dist/FE3H-Recomp-X.Y.Z-windows.zip`.
- **Test hardware:** AMD RX 9070 desktop (1440p), NVIDIA RTX 3050 Ti laptop, plus testers on the Steam Deck (Proton)
  and NVIDIA RTX 3060 / 4060 Ti.
- **Logs:** `fe3hrecomp.log` in the program folder (release builds), or `run.log` when run from the shell with
  `--play > run.log 2>&1`. The log never contains game code.

## Game data
- Game version 1.2.0, the player's own dump: `extracted/exefs` and `extracted/romfs` (3,696 files in a clean copy).
- DLC: `extracted/dlc/<content id>/romfs/` holding the extracted files, never the `.nsp`. Six packs,
  010055D009F79001 to …006.
- The game reads romfs folders directly; old `romfs.bin` images are deleted automatically.

## Graphics pipeline (ours)
- NVN calls → Vulkan; Maxwell shaders → GLSL (structured control flow) → SPIR-V. The translation cache key mixes in
  every translator setting; changing the translator rebuilds all shaders once.
- Post-processing: SMAA, FSR1 upscale / area downscale, RCAS sharpening.
- NVN window origin mode 1 (upper-left): `SR_Y_DIRECTION` is +1 there (the battle-map paths fix).

## Mods (built 2026-11-10; Settings > Mods on the start screen)
Studied: Fodlan Reborn (overhaul) + its DLC patch, and a Russian translation (1.0.4). All three are data only (`romfs`,
no exefs / IPS / plugins), so mod support can live entirely in the runtime.
- **How FE3H mods work:** the game's own update system. Each `romfs/patchN/` has an index, `INFO0.bin` (entries of
  0x120 bytes: entry id, size, size, flag, then a 0x100-byte `rom:/...` path) and `INFO2.bin` (the entry count, then a
  second number that stays the same in every mod). The base 1.2.0 patch4 index has 1,210 entries, all pointing into
  `rom:/patch1`-`patch4`. Mods (a) replace files in place at the update's own paths (`patch4/nx/data/fixed_*.bin`,
  `patch4/common/common/msgdata.bin`, `patch3/...`), and (b) ship a complete `patch4/INFO0.bin` + `INFO2.bin` that
  keeps every base entry and redirects / adds entries to their own files under `romfs/mods/`. Fodlan: 21 entries
  changed, 75 added; the Russian translation: 57 changed (the main text files among them), 1,845 added; no entry ids in
  common. The Fodlan DLC patch replaces DLC 004's whole (small) `DATA0` / `DATA1.bin`.
- **Built (runtime/mods.c, romfs_layout_stack; `make test-mods`):** `mods/<name>/romfs/` (the Yuzu / Ryujinx layout, so emulator mod folders copy over unchanged) and
  `mods/<name>/dlc/<content id>/romfs/`, enabled and ordered by a settings list; a file opened by the game is looked
  up in the enabled mods first, then `extracted/romfs` (kept clean). Since every mod ships a full patch4 index, the
  runtime builds one merged index at startup: base, then each mod's differences from base, lowest priority first, and
  the new count in INFO2. Each merged entry points at its own mod's file (two mods may both have `mods/0`). The log
  (later the Mods tab) names entries / files changed by more than one enabled mod; order decides.
- **Tested (RX 9070, 2026-11-10):** Fodlan Reborn + its DLC patch (`dlc/010055D009F79004`): works. The Russian
  translation: works with Language set to Russian. Both: loads, the log names the two conflicts (Russian's index
  takes `msgdata.bin` / `scrdata.bin`, so Fodlan's copies aren't used); Fodlan's documentation says most mods don't
  combine with it, as expected.
- **Language and region:** mods replace one language's text of one region. The Russian translation replaces the
  European English text (`ENG_E` folders); our "English" is US English (`ENG_U`), so its text didn't show until
  Language was set to Russian (the game falls back to European English for it). Fodlan wants American English.
  "Auto" follows the PC's language on Linux only; on Windows / macOS it's US English. "English (UK)" (`en-GB`)
  added 2026-11-10: the Russian translation shows with it (tested). Planned: a mod states its language and region,
  and the Mods tab warns when the game would read another.
- **Open:** Fodlan's index keeps the base size for `msgdata.bin` but ships a larger file (does the game read the
  index size or the file size?); INFO2's second number; the per-mod counts in the log include the INFO files.
- **Mods tab (start screen, launcher.mm `launcher_mods_tab`):** one row per folder in `mods/` (left / right: off or a
  place in the load order; saved to `load_order.txt`), the description pane says what the mod changes (new /
  replaced files, index entries, DLC packs, exefs, US / European English text), a Conflicts row lists conflicts
  between the mods that are on (`mods_check_conflicts`: the same checks as at startup, nothing written), a Language
  row when the mods on need the other English, Add a mod (copies a folder holding romfs/, or a romfs folder) and
  Open mods folder. A mod may bring only DLC files (no romfs). English text detection: `ENG_E` / `ENG_U` in paths.

## Driver quirks met so far
| Driver | Quirk | What we do |
|---|---|---|
| Mesa RADV (Steam Deck, Linux; also under Proton) | Re-checks every page of a large imported host buffer at each submission (~22 ms for 3.2 GB). | Guest heap imported in 16 MB chunks on demand (`LARECOMP_VK_GMEM_LAZY`). |
| RADV | Very large compute shaders take 10+ s to compile; sessions ended silently while building them. | Skipped by default (`LARECOMP_VK_BIG_CS`). |
| RADV under Proton | Device name may lack "RADV" ("AMD VANGOGH"). | Detect by driver ID, not name. |
| NVIDIA (Windows) | Very large compute shaders: memory grew to ~8 GB over 20 min on a 16 GB laptop. | Skipped by default; only AMD's own driver builds them. |
| NVIDIA | Some battle-map units / ground / water render in 2x2-pixel blocks, angle-dependent. | **Open.** Ruled out: stale textures, anisotropic filtering, discard vs demote, mip selection, depth format, NaN scrubbing, alpha to coverage (not used). Next: a RenderDoc capture on the NVIDIA laptop to find the draw. |
| AMD integrated (Windows) | Faults on one import of the whole heap (upstream finding). | Heap chunks there too. |
| Proton (Wine) write watch | Page write tracking makes submissions very slow. | Tracking turns itself off when submissions are slow. |

## Known open issues
- NVIDIA blocky units (above).
- Thin vertical line in dialogue boxes above 1x: in the game's art, low priority.
- On NVIDIA and the Steam Deck, a battle effect can miss a layer (large shaders skipped).

## Current state (2026-11-10)
- **Released:** 0.1.9 (2026-11-10: mods with Settings > Mods, English (UK), clean-copy warning, crast1's frame
  limiter, Linux audio and movies). Before it 0.1.8 (NVIDIA memory fix; DLC setup checks).
- **In 0.1.9:** MR !1 (crast1, PipeWire audio pacing: only when the device
  period is over two renderer frames; Windows / Proton at 480 unpaced, `paced 0` in the log), MR !3 (crast1, movie
  file names on Linux via process_vm_readv), MR !4 (crast1, the frame limiter sleeps instead of spinning on
  YieldThread at its one call site; `LARECOMP_LIMITER_SPIN=1` = old). !4 tested on Windows (RX 9070, RTX 3050 Ti):
  60 fps either way there, no regressions.
- **Waiting on others:**
  - MR !5 (crast1): half to float with `unpackHalf2x16` (one monastery shader ~7 ms on a 6900 XT with the integer
    version); NVIDIA stays on integer ops (its driver turned the hardware conversion into fp16 math: foliage slashes).
    Tested on Windows: AMD proprietary (hardware path) and NVIDIA (integer) fine. Asked: hardware path by default only
    on AMD drivers (RADV, AMD proprietary, AMDVLK), Intel / others integer; log text "integer ops" without "(NVIDIA)".
    Switch: `LARECOMP_H2F=hw|soft`.
  - Reddit user's fix for blocky 3D at higher internal resolutions (`rscf()` + `snap_fp16_fragcoord()` in translate.c,
    flag per texture in exec.c): full-screen passes fetch the G-buffer texel under the fragment, not one per scaled
    block; fragment positions going through fp16 snapped to pixel + 0.25 (packHalf2x16 rounds to nearest on NVIDIA,
    toward zero on AMD: likely our NVIDIA blocky units). Reviewed; planned changes: snap only when every use is a half
    conversion (log mixed shaders), and a switch for the snap in the shader cache key. Asked them: GPU / driver,
    monitor and internal resolution of their before / after, and permission to include it, credited.
  - Thin grey line along the right and bottom edges (RTX 3060 laptop, 1080p fullscreen, 1x, SMAA): one pixel, in every
    scene, most visible in dark interiors; windowed hides it (the image is shrunk to the window). The present pass
    is 1:1 with a full crop there, not the cause. Tester results (2026-11-10): still there with anti-aliasing off (not
    our SMAA); slightly thinner at 2x but still there, so it scales with the render resolution (likely the edge of the
    game image itself, or a pass sampling past it). Parked until reproduced on the RTX 3050 Ti laptop at 1080p
    fullscreen (planned for 2026-11-10).
  - Startup crash on an RTX 5070 Ti, DLC off too: base romfs had 3,794 files (clean: 3,696); the crash is in the
    game's code about 256 romfs reads in. Asked for a clean re-extract (1.2.0, no mods) and which extraction tool.
  - MR !2 (nvanadium1): native Linux x86-64 build packaged as an AppImage (`make appimage`); the player's PC builds
    `fe3hgame.so` from their own files. Data folder moves to `~/.local/share/fe3hrecomp`. Reviewed: no game code,
    Windows / Proton path untouched. Asked: delete `tools/linux/rando_helper.sh`, keep the Controllers and ARM-report
    sections of `docs/linux.md`, no hardcoded version in its commands. Decision: ship the AppImage, labelled
    community-maintained with no support promised; only tested by the author (AMD RX 9060 XT, to the title screen).
    Needs a rebase (MR !1 also changed `docs/linux.md`); a Steam Deck tester to try it before release.
- **Open, parked:** NVIDIA 2x2 blocky units (see the driver table for what's ruled out). Likely candidate now: the
  Reddit user's fix above; test it on the RTX 3050 Ti at 1x and 2x before a RenderDoc capture.
- **Done, not released:** warning on the start screen and in the log when the game files aren't a clean 1.2.0 copy
  (romfs file count 3,696; sizes of DATA0.bin, DATA1.bin, patch4/INFO0.bin), after two crash reports with modified
  files. A warning only. The expected values come from one dump: if a clean dump from another tool trips it, adjust.
- **Next up: mod support** (translations requested often; they ship as mods): see "Mods" above. exefs / IPS code mods
  can't apply (the code is precompiled); small ones are cheats. DLC 004 / 005 "0 MB": not a bug, those packs are
  75 KB and 33 KB.
- **Ideas, not started:**
  - Non-AVX2 fallback (player request): the game code builds with `GENARCH=-march=x86-64-v3`; the lifted code is
    portable C, so v2 works in principle, but FMA becomes software `fma()`. Measure fps with
    `GENARCH=-march=x86-64-v2` first; if acceptable, choose by CPU at first launch; needs a pre-Haswell tester.
  - A "no DLC found" warning / DLC picker on the start screen; reading .nsp / .xci directly (needs prod.keys and
    update patching: about 1.5-2 weeks, tabled); porting more of upstream LAS's fixes by topic.
- **Diagnostic switches in the build** (for testers): `LARECOMP_KIL_DEMOTE`, `LARECOMP_TEX_LOD0`, `LARECOMP_NO_A2C`,
  `LARECOMP_VK_D24=0`, `LARECOMP_NAN_SCRUB=0`, `LARECOMP_VK_BIG_CS`, `LARECOMP_VK_GMEM_LAZY`, `LARECOMP_LIMITER_SPIN=1`.
