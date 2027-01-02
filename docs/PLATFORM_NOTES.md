# FE3H Recomp: Platform Notes

The FE3H-specific companion to the general recomp playbook (kept separately). This covers what's particular to this
project: Nintendo Switch, the LAS Recomp base, and the drivers we've met. No analysis of the game's own code goes here.
Reference sections first; then the sessions and releases, newest first.

## Base and workflow
- **Base:** a fork of LAS Recomp (branch `fe3h`; upstream: github.com/peiikai/LASRecomp). It has
  drifted far from upstream; port upstream fixes selectively, by topic (as with the romfs-from-folder change), rather
  than merging.
- **Repo:** git.onerag90.de/recomps/fe3h-recomp (self-hosted Forgejo). Changes arrive as patches: `git am <name>.patch`, then
  `make -j$(nproc)` in the MSYS2 UCRT64 shell.
- **Release:** bump `FE3H_VERSION` (runtime/ui/launcher.mm), date the CHANGELOG section, `make dist`, push, tag
  `vX.Y.Z`, release on git.onerag90.de with notes, `build/dist/FE3H-Recomp-X.Y.Z-windows.zip` **and its `.sha256`**
  (the updater downloads `releases/download/vX.Y.Z/<zip>` and `<zip>.sha256`; without the `.sha256` the update
  fails safely). Mark test builds as pre-releases: `releases/latest`, which the updater asks, skips them.
- **Updater (0.2.1, runtime/updater.c):** asked once on the start screen (`update_check` in the ini); checks
  `api/v1/repos/recomps/fe3h-recomp/releases/latest`; installs only in a release folder (`files.txt` next to
  `fe3hrecomp.exe`, written by `make dist`). Swaps the program's own top-level entries to `<name>.old`, deleted at the
  next start (`.update-old.txt`). Test without a release: `LARECOMP_UPDATE_BASE=file:///D:/updtest/` plus
  `make-update-test.sh` (not in the repo). Tested end to end on the RX 9070 (2026-11-13).
- **Test hardware:** AMD RX 9070 desktop (1440p), NVIDIA RTX 3050 Ti laptop, Ryzen 7 5800X + RX 6800 XT, plus
  player testers on NVIDIA RTX 3060 / 4060 Ti. No Steam Deck tester since the move to Forgejo (2026-11).
- **Contributions:** pull requests on Forgejo, squash-merged (title edited to the final change). Code sent in a PR or
  posted in an issue for use is under the project's MIT licence (CONTRIBUTING.md, 2026-11-16); credit in the CHANGELOG
  unless the contributor declines.
- **Logs:** `fe3hrecomp.log` in the program folder (release builds; the previous three kept as `.1` to `.3`), or
  `run.log` when run from the shell with `--play > run.log 2>&1`. The log never contains game code.
- **Rebuilding after `tools/` changes:** plain `make` doesn't regenerate the game code. It re-links the old generated
  objects under the new GAMELIB_ID, so the start screen sees nothing to rebuild either (session 14: #38's setting was
  missing from `build/fe3hgame.dll`). After anything changes `tools/` (a pull or merge, or switching to a PR branch and
  back), run `make gen-main` before `make -j$(nproc)`. Check: `objdump -p build/fe3hgame.dll | grep -i <function>`.
- **Testing a PR locally:** `git fetch forgejo pull/N/head:prN-test`, `git checkout prN-test`, `make gen-main`,
  `make -j$(nproc)`; back with `git checkout fe3h`, `git branch -D prN-test`, `make gen-main`, `make -j$(nproc)`. A PR
  based on an older `fe3h` lacks later merges, so regenerate both ways. Merging stays a squash on Forgejo.

## Game data
- Game version 1.2.0, the player's own dump: `extracted/exefs` and `extracted/romfs` (3,696 files in a clean copy).
- DLC: `extracted/dlc/<content id>/romfs/` holding the extracted files, never the `.nsp`. Six packs,
  010055D009F79001 to …006.
- The game reads romfs folders directly; old `romfs.bin` images are deleted automatically.

## Graphics pipeline (ours)
- NVN calls → Vulkan; Maxwell shaders → GLSL (structured control flow) → SPIR-V. The translation cache key mixes in
  every translator setting; changing the translator rebuilds all shaders once.
- Scaled render targets (0.2.6, 0059): `TexBackend.sx / sy` is the scale actually allocated (1707 / 1920 at FSR 4
  Quality, 1440p), `req_sx / req_sy` the requested one (reallocation on a resolution change, the non-16:9 UI box test).
  Before, draws covered 1706.67 of 1707 pixels: the last column never got the scene. `LARECOMP_EXACT_SCALE=0` = old.
- Temporal upscaler jitter (0.2.6, 0058): a clip-space offset every translated vertex shader adds last (push constant
  `UJit`, VS range 0-16 in every graphics layout, pushed by draw_ for every draw, 0 when not jittered). Moving the
  viewport instead moved its clip edges and left the last row / column empty. `LARECOMP_JITTER_VIEWPORT=1` = old.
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
  row when the mods on need the other English, Add a mod (copies a folder holding romfs/, dlc/ or exefs/,
  or a romfs folder itself) and Open mods folder. A mod may bring only DLC files (no romfs).
  English text detection: `ENG_E` / `ENG_U` in paths.
- **exefs data patches (0.2.11, 0153; `mods_patch_images` in mods.c, called from loader.c):** `mods/<name>/exefs/<build
  id>.ips` (IPS or IPS32, Atmosphere's naming and offsets: file offset - 0x100 = module offset) is applied after the
  modules are loaded and before relocation, when every record lies in the module's .rodata / .data / .bss. A file
  touching .text or outside the module is skipped whole. The same check runs in Settings > Mods using NSO headers.
  [IPSwitch text format](https://github.com/3096/ipswitch/blob/master/example/README.md) subset: `@nsobid-` (8-32
  bytes), `@enabled` / `@disabled`, `@stop`, hex writes, `//` comments, `#` lines and signed `@flag offset_shift`
  added before subtracting 0x100. `@flag print_values` is ignored. Unknown directives and enabled strings skip the
  file. Files apply in name order within a mod, then in load order across mods. A mod may contain just exefs.
  IPS and .pchtxt patches still run earlier than master codes, which run after relocation and only target main at
  startup. First user: a Polish translation (#47, 39 bytes in .rodata);
  main's build id `89048449BA238C8C...` (1.2.0).
- **Master codes:** On each boot, `rtld_init_main` calls `cheatvm_boot` before main's constructors. Only complete
  blocks of direct writes to main's .rodata, initialized .data or compiled instruction variants run early, in file
  order. Frame processing is unchanged. In-place reboot clears active instruction overrides and keeps menu choices.

## Start screen and menu look (2026-12-30 redesign, session 22)
- **Where:** `runtime/ui/launcher_skin.h` (the start screen's main page: bars, status ribbon, update chip, stars) and
  `runtime/ui/theme.h` (everything else: colours, `theme_colors()` for both ImGui styles - the in-game menu's
  `style_init` and the start screen's own -, `theme_trim()` double frame, `theme_heading()`, `theme_panel()`,
  `theme_key_chip()`, the serif registry). Kept apart from `launcher.mm` / `menu.mm` so the look and the logic rebase
  separately.
- **Mockups:** claude.ai/artifact/Q4gTxwSPTzNQA1vY5j9f2X (Brent's): direction A's start screen, direction B's Settings.
- **Fonts:** Source Sans 3 Regular (body; Adobe, OFL, `third_party/fonts/SourceSans3`) and EB Garamond 12 Regular
  (titles, tabs, option rows, pane titles, pop-up headings, the bars and ribbon). Baloo 2 removed. Each ImGui context
  registers its two serifs with `theme_set_serif()` where it loads fonts (`theme_serif()` / `theme_serif_big()`; NULL
  falls back to the current font). Sizes against the body: rows 0.93x (`THEME_SERIF_ROW`), tabs 1.0x, window titles
  1.53x, pane titles 1.4x, headings 1.3x.
- `ui_body_px()` x 0.8: its sizes were chosen for Baloo 2 (small letters for its line height); Source Sans 3's capitals
  match at 80 %.
- **Weight:** `RasterizerMultiply` 1.7 on the redesign's fonts (`theme_font_weight()`, `LARECOMP_FONT_WEIGHT`), chosen
  on the RX 9070 at 1440p; ImGui's rasterizer draws lighter than a browser. The big title isn't darkened.
- **ImGui gotchas met:** a font's `FontSize` is 0 until the atlas is built (add fonts at a size you kept yourself:
  `small_px`); a tab bar measures labels in the font current at the bar, so a tab drawn in another font needs
  `SetNextItemWidth` (its width in that font) or ImGui cuts the name short; concave shapes (stars, notched ribbon ends)
  are drawn as convex pieces.
- Settings row labels show as written (`opt_*` labels in sentence case); section titles stay in capitals.

## Driver quirks met so far
| Driver | Quirk | What we do |
|---|---|---|
| Mesa RADV (Steam Deck, Linux; also under Proton) | Re-checks every page of a large imported host buffer at each submission (~22 ms for 3.2 GB). | Guest heap imported in 16 MB chunks on demand (`LARECOMP_VK_GMEM_LAZY`). |
| RADV | Very large compute shaders take 10+ s to compile; sessions ended silently while building them. | Skipped by default (`LARECOMP_VK_BIG_CS`). |
| RADV under Proton | Device name may lack "RADV" ("AMD VANGOGH"). | Detect by driver ID, not name. |
| NVIDIA (Windows) | Very large compute shaders: memory grew to ~8 GB over 20 min on a 16 GB laptop. | Skipped by default; only AMD's own driver builds them. |
| NVIDIA 621.01 (Windows), RTX 3050 Ti laptop | The very large compute shaders, structured (Batch B switches): the first build of each takes 3-7 s, the second (another variant of the same shader) 55-93 s, several at once: commit 11.7-15 GB, back to ~6.5 GB once done. The 28,816-instruction one (02e56dfc) never finished its second build (4+ min, 14-15 GB). No freeze, 60 fps throughout (built on a thread). | Switches stay off (2026-12-08, session 14). |
| NVIDIA 621.47 (Windows 11), RTX 3080 (kajerwhom, #43 test 2) | The same switches: cold, the first build of 02e56dfc (28,816 instructions) 27.8 s, a second build still running at 15.96 GiB commit (stopped at half RAM); warm, combat started another 28,816-instruction build, still running at the battle's end (14.83 GiB peak). No freezes, no light patches seen. | Switches stay off; #43 closed (2026-12-10, session 15). |
| NVIDIA 621.47 (Windows 11), RTX 3080, validation layer | At shutdown: `vkQueuePresentKHR` / `vkQueueSubmit2` racing `vkDeviceWaitIdle`; the game still exits normally (kajerwhom, testing #37). Not seen on the RX 9070 with validation, on stock or #37 (session 15). | #63 (session 16): exit takes the backend lock first; AMD-validated by its author, NVIDIA pending. |
| NVIDIA | Battle-map units / ground / water in 2x2-pixel blocks right of x = 1024 (guest pixels). The game passes fragment positions through half math (`hx()` → `hpack`/`packHalf2x16`); halves keep no fraction from 1024 up and NVIDIA rounds x + 0.5 to even where AMD truncates. | **Fixed in 0.2.0** (ImJacksLackOfBeetus's `snap_fp16_fragcoord`, translate.c): positions going into half math become floor + 0.25. `LARECOMP_FP16_SNAP` = 2 (default: wherever half math uses the position), 1 (only where every use is half math: left the unit shaders unsnapped and blocky on the RTX 3050 Ti), 0 off; in the translation cache key. Seen fixed: RTX 3050 Ti 1080p 1x; RX 9070 1x / 2x unchanged. 2x on NVIDIA not tested by us (the author tested 2x on an RTX 4090). |
| AMD proprietary (Windows), 26.8.1 | Very large compute shaders built fresh (not from the driver's cache) never finished in a battle (280+ s); commit grew 7 -> 21 GB (RX 9070), 37 GB (RX 9060 XT, 16 GB: 0xC000012D). | Skipped by default on every GPU since 0.2.2 (`LARECOMP_VK_BIG_CS=1` builds them). Confirmed by `=0`: same battle flat at 7.4 GB (RX 9070, 2026-11-13). |
| AMD proprietary (Windows), 26.11.2 | A pipeline cache saved by a device with pipeline libraries on, loaded by one without: the start screen draws black, the game faults the GPU (RX 9070). | One cache file per device setup (0110b). |
| AMD proprietary (Windows), 26.11.2, pipeline libraries on | A pipeline whose shaders pass varyings in a struct (ImGui's own), compiled fresh into a library: draws nothing (black start screen, no F1 menu). | **Fixed in 0.2.10 (0115):** ImGui's pipeline built by us with plain varyings when libraries are on. Accepted on the RX 9070, RX 6800 XT, RTX 3050 Ti. |
| AMD proprietary (Windows), 26.11.2 | After sessions with pipeline libraries on, a plain start hangs black and unresponsive inside AMD's shader compiler (`vkCmdBeginRendering`), even with our cache emptied (RX 9070, RX 6800 XT). | Comes from AMD's own shader cache: resetting it (Adrenalin) fixes it. Only matters with the test switch; libraries stay off by default. |
| AMD proprietary (Windows), 26.11.2, RX 6800 XT and an AMD integrated GPU (report 240956) | "AMD proprietary shader compiler" (not LLPC) is very slow: single pipelines tens of seconds (up to 83 s on the integrated GPU, 689 s of pipeline builds in 6 min of a first run, with objects missing meanwhile); Prepare Shaders ~23 min. | Nothing yet; the first run after a shader rebuild is long there (said in the 0.2.10 notes). |
| AMD integrated (Windows) | Faults on one import of the whole heap (upstream finding). | Heap chunks there too. |
| Proton (Wine) write watch | Page write tracking makes submissions very slow. | Tracking turns itself off when submissions are slow. |
| Windows (winpthreads) | A thread's stack size is passed as its commit size: 256 MiB committed per game thread, 0xC000012D (commit limit) on a 16 GB PC after a while. | **Fixed in 0.2.1**: `_beginthreadex` with `STACK_SIZE_PARAM_IS_A_RESERVATION` (upstream 517a19f). Commit size halved on the RX 9070 PC. The reporter's remaining growth was the large compute shaders (row above, 0.2.2). |

## Known open issues
- **#86, a crash right after Play on 0.3.0** (RTX 3060, 621.47; a `romfs` with 10 extra files): waiting for the player's run
  with `LARECOMP_LIBDEFLATE=0`. See session 20, part 2.
- **Wrong terrain textures after loading a map**, until a restart (report 195937, 0.2.12, RTX 5070 Ti, NVIDIA 621.01;
  Abyss almost every time): still there in 0.2.13; outdated textures and the vertex cache ruled out. Paused, needs the
  player's save: see session 18, end. Not the black tiles of a cold start, which go away.
- **A candle's glow flickers behind the cathedral altar** (session 19): the soft glow around a candle seen through the gate's
  bars switches fully on and off with the camera still, only close up and at certain angles. RX 9070 (FSR 4 and FSR 1) and
  RTX 3050 Ti (DLSS), also without #76 to #80, so older than those. **Ruled out:** the temporal upscalers' jitter (FSR 1 has none).
  Lead, not checked: we answer the game's ReportCounter type 1 with 0 (exec.c `CMD_REPORT_COUNTER`); if it counts visible
  samples, the game may decide with it whether a glow shows. Minor.
- **Rebuilding the game code can take very long on some PCs:** 1,016 s on the RTX 3050 Ti laptop (0.2.13 test build,
  11 jobs), 957 s of it one file, `sdk_063.c` (476 KB of C). The same file took 401 of 419 s on a Ryzen 7 9700X under
  Proton (16 jobs, report 225361), so it isn't the laptop or its OneDrive folder. Looked into in session 22, part 3: now
  767 of 956 s on the laptop, overlapping the rest; the build is the total work, not this file.
- **Setup accepts some wrong game files** (reports 225361 and 220797, session 18, part 3). The `exefs` half is done (session 19):
  main's build id is checked (`main_is_120`, launcher.mm); setup refuses another version, and a copy already set up gets a
  warning on the start screen but still plays. DLC packs still aren't checked for size or content (waits for 220797).
- Wine / Proton has no `curl.exe`: no update check (said in Settings since 0170), and no Get AMD FSR / NVIDIA DLSS /
  Intel XeSS (greyed out since 0173). Neither message seen under Proton yet.
- Pipeline libraries (`LARECOMP_VK_GPL=1`, test only; Prepare Shaders with them): on AMD 26.11.2 a plain start after
  libraries-on sessions hangs until AMD's shader cache is reset, and the RX 6800 XT showed a frozen picture for
  seconds on a battle's title card. The black start screen was fixed by 0115. See sessions 11 and 12.
- On every GPU (since 0.2.2; before only NVIDIA and the Steam Deck), a battle effect can miss a layer (large compute
  shaders skipped).
- Commit after the big-shader skip: ~6.4 GB in the monastery, ~7.4 GB in battle (RX 9070, 2026-11-13; 3.2 GB of it
  the guest heap import). `[mem]` lines in the log (Windows) every 10 s; `[shader] large shader built in ...` per build.
- Why the driver hangs on them now (they built in under 0.25 s around 0.1.5) is open. Ruled out: the 0.2.1 edge clamp
  (`LARECOMP_EDGE_CLAMP=0`: still stuck, still grew). Not tested: fp16 snap (only touches fragment shaders, so unlikely).
- NVIDIA with the validation layer: a present / submit vs `vkDeviceWaitIdle` race at shutdown (driver table). Low
  priority; the exit is normal. #63 merged (session 17, b1522e96, in 0.2.13): kajerwhom's RTX 3080 run couldn't
  reproduce the warning even without it, so it counts as a safety improvement, not a confirmed fix.
- Wine / Proton (Steam Deck): the bundled Zig 0.17.0 can't build the game code (`manifest_create Unexpected`, WineHQ
  bug 59935, Wine's `NtLockFile`). In the 0.2.12 notes as a known issue. #50: MilqueAndToast's `zig.exe clang` +
  `lld-link` route skips Zig's cache and worked for a test DLL under GE-Proton11-17. Fixed by #62 (29df95bd), in
  0.2.13: tested end to end in a Fedora VM (software Vulkan); no Steam Deck run yet (middle_pickup offered).

## Open after 0.2.4
- **UI at the output size** with FSR 3 / 4 or DLSS: in 0.2.6 as an opt-in (PR #8, MilqueAndToast; see session 07).
- Not tested: the FSR 4 -> FSR 3 fallback (try FSR 4 on the RTX 3050 Ti laptop); Get AMD FSR / Get NVIDIA DLSS with
  Cancel, offline, a read-only folder; the make-built fe3h-dlss.dll (dev only: skipped on purpose).
- Done in 0.2.6: Set up NVIDIA DLSS again after a crash (0056).
- Players asking: a build for CPUs without AVX2 (issue board, 2026-11-14; asked for their CPU). Not scoped: how much
  of simd.h / the generated code needs AVX2, and the game code's -march is built into the exe (GAMELIB_CFLAGS).

## Long-term ideas (not planned yet)
- **.nsp / .xci notes (2026-11-17):** best as a one-time import on the start screen that checks, decrypts and writes
  the same extracted/ folders (~15 GB free space while importing), not reading the containers at play time. The NCA
  hash trees would catch bad dumps for every file. Hard part: applying the update (a patch over the base game's
  romfs), then DLC; compressed .nsz / .xcz later. hactool (C, ISC: compatible with MIT) covers it. **Legal question
  first:** built-in decryption makes the project itself a decryption tool, the argument Nintendo leaned on against
  Yuzu (settled 2024), even with no keys shipped. Undecided; not to be started before that's settled. 2026-12-30: still parked; setup that accepts more extracted
  layouts comes first (session 20, part 2).
- **Higher frame rates, up to uncapped.** The game paces itself at 30 / 60 fps; game logic and animation likely tied
  to that, so it needs finding what the game steps per frame (game-specific patches), not just lifting the cap. Start
  from the game's own frame-rate switch (the runtime's inherited `[pace]` fallback was removed in session 10, 0087).
- **Setting up from a .nsp / .xci** instead of extracted exefs/ + romfs/. Those are encrypted: it needs the player's
  own keys (prod.keys from their Switch) and decryption on their PC. No keys are ever shipped, and the start screen
  would ask for the player's own file. Check licences before borrowing a reader (hactool and others).

## Session 23 (2027-01-02): #94 to #97, #99, #100 merged as one batch
- **Start here next time:**
  1. **Release the batch** (0.4.1 or the next version): CHANGELOG's Unreleased section is ready, with the one full
     rebuild players need (#94 changes the generator, #95 the cache's manifest format). In the notes: tested on AMD only;
     NVIDIA matters little here (no GPU changes), but #94's extra CPU time per frame (0.7-1.8 %, the author's figure)
     hasn't been seen on other CPUs. Linux / macOS: only the synthetic tests and a compile check (below).
  2. **#98** (a player asking for RecompLauncher achievements): not a PR; reply that it's parked. It would need hooks
     into the game's progress.
  3. Then the 0.4.0 list (part 4, items 1 to 5 and 7): the 0.4.0 reports, #86, RADV half-float conversion, the shader
     list (0195), `GAMELIB_SAME`. Part 4's item 6 (biggest files first) is probably moot now: with #94 no file took
     over a minute in the author's build (not measured here).
- **How it was merged:** all six PRs were based on `eaddfdf8`, and every one added its own `## Unreleased` section, so
  after the first web squash the rest would have conflicted. Instead they were squashed here one commit per PR
  (author MilqueAndToast, `(#N)` in the title; order 95, 94, 96, 97 on top of 96, 99, 100), plus one CHANGELOG commit
  combining the six entries with credits. The only code-side conflict: #99 and #100 edit the same exefs paragraph above
  (both kept). Each code commit's files matched its PR branch. Applied with `git am session23-batch.patch`, pushed as
  `e88ba759` to `63807157`; the PRs were closed with a comment naming their commit.
- **Reviewed, then tested together (RX 9070, `make dist` zip over `C:\fe3h\object-cache`):**
  - #95 + #94: the first Rebuild game code logged "different format, compile settings or headers (a full build)" and
    compiled all 777 files in 246 s (0.4.0: ~370 s, 12 jobs); the next reused all 777 in 13 s. `make
    test-gamebuild-zig` passed.
  - #96 / #97: setup 6 of 6, CountAddOnContent 6, all six mounted from their folders on both boots (004 and 005 show
    "0 MB": small packs, 005's DATA1.bin is empty). Kept as before: a stray `.nsp` beside extracted files still makes
    the game skip that pack.
  - #99: 30 cheats, 47 variants, Better Sunday Motivation on, the hook conflict test skipped; a return to the start
    screen (`[reboot]`) and back in was clean.
  - #94's code: the opening movie played to its end; 59.8-59.9 fps throughout; normal exit.
  - Here on Linux (clang): `test-mods`, `test-cheatvm-boot` (needs `CC_HOST=clang`: gcc lacks the builtins),
    `test-gen-variants` (needs unicorn, capstone and lz4 in the Python used), `test-romfs-crash`; the changed runtime
    files compile without new warnings. #95 leaves `file_exists` only where it's used (the non-Windows clang lookup).
- **After a pull:** #94 changes `tools/`, so run `make gen-main` before the next `make -j$(nproc)`.
- **Housekeeping, local only:** `session23-batch.patch` and `C:\fe3h\session23.bundle` can be deleted;
  `C:\fe3h\object-cache` now holds a test build of this batch (version still 0.4.0).

## Session 22, part 4 (2026-12-31): 0.4.0 released
- **Start here next time:** see session 23 above. The list as it was:
  1. **Watch the 0.4.0 reports.** The new look is untested on Linux, the Steam Deck and macOS (said in the release notes,
     with a request for screenshots); every player does one full game-code rebuild (#91). For a failed or very slow
     rebuild, ask for `fe3hrecomp.log`: since 0020 it gives each slow file's written / started / ended times and peak
     memory, the PC's RAM and when each generator finished.
  2. **#86** (waiting for EmiGM24's `LARECOMP_LIBDEFLATE=0` run).
  3. **RADV half-float conversion** (waiting on a card to test with).
  4. **0195, the shader list,** and its cold test on the RX 9070 (open work item 2, session 20, part 3).
  5. **Keep the id when the code didn't change** (SMRPG's `GAMELIB_SAME`, open work item 1): with the object cache in
     0.4.0 the "rebuild only what changed" half is done; this half would skip even the link when only comments changed.
  6. Maybe: start the biggest files first once the generators are done (part 3, item 3; a guess, not measured).
  7. The rest of the open work list (session 20, part 3): report 240956, #67, the RX 6800 XT's `extracted`, the
     `[nvn] frame rate` log line, the AMD driver-cache issue, the candle glow; waiting on others: 195937, #39, #34, #50.
- **0.4.0 (2026-12-31):** the redesign, the object cache, setup layouts, the cheat list before Play, #87, #91, #92, #93.
  Version bump and dated CHANGELOG in 0023 (with the launcher.mm comments fixed: the background is the player's own
  picture). Checked before publishing: the `make dist` zip over `C:\fe3h\object-cache` (new look, version 0.4.0,
  Rebuild game code, a save loaded). Release notes in `C:\fe3h\release-notes\release-notes-0.4.0.md` (0.3.0's layout),
  tag `v0.4.0`.
- **Housekeeping, local only:** the patch files 0011 to 0023 can go to `C:\fe3h\patches-archive\2026-12`; the old test zips
  (`FE3H-test-pr87.zip`, `FE3H-test-redesign.zip`), `heavy-unit-timing/` and `time_heavy_unit*.sh` can be deleted. The
  `redesign` branch is merged; it can be deleted on the server and locally.

## Session 22, part 3 (2026-12-31): why `sdk_063.c` is slow; build log timeline (0020); laptop cache test
- **Start here next time:** see part 4 above (0.4.0 released).
- **Redesign merged:** `redesign` rebased on `fe3h` (conflicts only in the CHANGELOG and this file: both sides kept; the
  CHANGELOG's "No game code rebuild needed." dropped, as #91 needs one; "the background from the game's title movie"
  corrected to the player's own picture; a line that the new look is untested on Linux / Deck / macOS), then
  fast-forwarded into `fe3h`. Its own entry ("Session 22", below) keeps the step-by-step history.
- **#92 (MilqueAndToast, eShop / Online freezes) and #93 (MilqueAndToast, event handles):** reviewed, merged together on a
  test branch, RX 9070. #92: `HLE_FUNC` stand-ins for `nn::ec::ShowShopAddOnContentList` (returns) and
  `nn::nifm::HandleNetworkRequestErrorResult` (x0 = 0: no retry, the game sets Online back to Off); the follow-up texts are
  replaced in memory in 1.2.0's `patch4/common/common/msgdata.bin` (SHA-256 and size checked, so modded copies keep their
  own; randomizer overrides skipped), with the game's own "disabled" message, 12 languages (`hle/offline.c`, `fs.c`).
  Reads and hashes the 9.5 MB file once per boot (~57 ms, his measurement). #93: `kernel_create_event_handle` makes only
  the readable handle for six never-signalled stub events (the writable one of a pair was dropped unclosed, filling the
  handle table after ~2,047 calls). Online twice: `[offline] network connection unavailable`, connection failure then the
  disabled notice, back to Off. **Nintendo eShop with all 6 DLC packs:** the game shows its own "This has already been
  purchased." and never calls the shop (no `[offline]` line): expected, the freeze needs the shop to open; his no-DLC test
  covers that path. Squash-merged (#93, then #92); credits after.
- **What in `sdk_063.c` is slow** (timing scripts outside the repo, deleted after): the file holds one function,
  `f_700414d5e0`, 7,712 lines, just under the splitter's `SPLIT_AT` (0x4000 guest bytes), so it was never split.
  `-ftime-report` at `-O1` (clang 23, MSYS2): 55 s optimizing, of it LICM ~40 s and LoopLoadElimination ~10 s; code
  generation 5 s; at `-O0` under a second. Players' builds use `-O2` (zig cc): 60-76 s alone on the RX 9070.
  - `-mllvm -disable-licm-promotion`: 27 s, but other code (object 459 KB, plain 576 KB). `-licm-mssa-optimization-cap`
    at 20 / 5 / 1 / 0 and `-licm-mssa-max-acc-promotion=50`: no gain beyond the noise (two plain builds took 44 and
    53 s); caps 5 to 0 change the object. Not used.
- **Build log timeline (0020, `gamebuild.c`, `platform/*.c`):** a file that compiles over a minute is logged with when the
  generator had written it, when it started and ended (seconds into the build) and, on Windows, its peak commit
  (`plat_proc_peak_memory`: every child gets a job of its own, nested in the shared one, as zig cc runs the compiler as a
  child). Also logged: the PC's RAM and free memory (`plat_ram`; Linux too) and when each generator finished. Run from a
  terminal, the log goes to the window, not `fe3hrecomp.log` (by design: `log_to_file_without_console`).
  - **RX 9070 (12 jobs, 33.4 GB):** generators done at 22 s; `sdk_063.c` started at 24 s, ended at 206 s (182 s, 0.4 GB);
    the last slow file, `main_214.c`, started at 296 s; compiled in 387 s. So `sdk_063.c` doesn't set the build's length.
  - **RTX 3050 Ti laptop (11 jobs, 14.9 GB, 7.3 GB free):** generators done at 43 s; `sdk_063.c` started at 53 s, ended at
    820 s (767 s, 0.4 GB); the last slow file ended at 879 s; compiled in 956 s. No file above 0.8 GB, so memory is fine.
    The old "957 of 1,016 s for one file" was the 0.2.13 build; now it overlaps the rest, and doing it in ~200 s would
    save roughly a job's share of the difference (a guess: ~50 s). Off the priority list.
- **Laptop object cache test (same zip):** full build 962 s (777 compiled); after adding `cheats.txt`, 31 s (5 compiled,
  772 reused). In the CHANGELOG line.
- **Laptop background question, answered:** the start screen's picture is the player's own `background.png` / `.jpg` in
  the game files folder (`background_image`, launcher.mm); the laptop's `extracted\` has none, the RX 9070's dev
  `extracted\` does. A plain dark background there is right, on 0.3.2 too. (A comment above the version label in
  launcher.mm still says "always the title movie's still": fix it with the redesign merge.)

## Session 22, part 2 (2026-12-30): #87, #91 merged; game-code object cache; cheat list before Play; setup layouts
(Part 1, the menu redesign, is on the `redesign` branch: its own "Session 22" entry comes with it.)
- **Start here next time:**
  1. **Laptop (RTX 3050 Ti) measurement of the object cache:** a full build (~1,000 s there before), then Rebuild game code
     after adding a cheat. Put its numbers in the CHANGELOG line if they read well.
  2. **Before the next release:** rebase `redesign` on `fe3h` (CHANGELOG and this file will conflict: keep both sides),
     merge it, then 0.3.3: #87, #91, the cache, the cheat-list fix and the redesign. #91 changes the generator, so
     players do one full rebuild; the cache makes the following ones quick.
  3. Then the session 20, part 3 list: #86 (waiting), RADV half-float conversion, the shader list (0195), `sdk_063.c` for
     first installs (still ~150-220 s of a ~355 s full build on the RX 9070).
  4. Laptop question: its start screen showed the plain dark-blue background, not the title movie's still. Did 0.3.2 show
     the still there? (Not touched by the redesign; an older difference on that machine if it never did.)
- **#87 (MilqueAndToast, pointer hidden with a controller):** MilqueAndToast had already rebased it onto `fe3h` (`c7a94d64`);
  tested on the RTX 3050 Ti laptop with a `make dist` zip (start screen, F1 Settings, name entry, switching back and forth):
  works. Squash-merged.
- **#91 (MilqueAndToast, cheats over hooks):** the hook wins: `gen.py` drops a cheat variant at a `patches.py` hook before
  branch targets are scanned; `cheat_variants.txt` gains `hook <offset>` lines (an older runtime stops reading at the first,
  harmlessly); `cheatvm.c` skips and logs a cheat write at a hook (`[cheats] <name>: skipped instruction at main+0x... to keep a
  game hook`) and Settings > Game notes it. RX 9070, merged locally on `fe3h`: Better Sunday Motivation keeps all 13 sites, no
  warnings; a synthetic `04000000 00257D4C D503201F` (#59's calendar hook) is skipped by `make gen-main` and the runtime, still
  47 variants, no rebuild prompt, the calendar fine with it on. He rebased the CHANGELOG himself (code unchanged since the
  test: compare `3f705443..7c2a4dfe` showed only #87's files). Squash-merged; credits fixed after (0011).
- **Game-code object cache (0012, `runtime/gamebuild.c`):** the start screen's build kept nothing but the library, so every
  build compiled all 777 files. Now the last successful build's objects stay in `<game files>/.gamebuild-cache`
  (`.gamebuild-v2-cache` for v2) with `manifest.txt`: a compile key, then per generated file its stem, size and two 64-bit
  hashes (FNV-1a and a second multiply-xorshift one) of its C. A file whose C is the same is linked from the cache.
  - Compile key: the compile command without `-DGAMELIB_ID` (only `gamelib_entry.c` uses the id; it and `gamelib_fma.c`
    are always compiled), the compiler's size and date, every `*.h` under the include folder (`gamelib-src/`, or `runtime/`
    in a checkout). Another key: a full build.
  - Replaced only after a successful link (manifest removed first, written last); objects of files no longer generated are
    deleted. A link failure with cached objects retries once without the cache. "Delete game files" removes it (paths.c).
    `LARECOMP_GAMEBUILD_CACHE=0`: off. Objects: ~200 MB (main 104, subsdk0 50, sdk 44 MB in a source build).
  - **RX 9070, release zip in a fresh folder:** full build 370 s (777 compiled); the same again 13 s (777 reused); after
    adding `cheats.txt` (main only) 23 s (10 compiled, 767 reused). Game fine after each. Delete game files removed the
    cache (the next build was a full one, 364 s). The laptop not measured yet.
  - Only start-screen builds use it; `make` in a checkout has its own objects.
- **Cheat list before Play (0013, `cheatvm.c`), found testing the cache:** opening Settings > Game on the start screen made the
  cheat engine read its list once for the session before the game code was loaded: `gamelib_path()` was NULL, so it fell back
  to `generated/main/cheat_variants.txt` (absent in a release folder: "0 instruction variants compiled in", no hook lines),
  and main wasn't loaded, so no `in_main_text` checks (no exclusions such as Exp x2 / x4, no "isn't compiled in" notes). Now
  it reads `<data root>/extracted/<library>.cheats` while no library is loaded, and a list read before main is loaded is
  provisional: read again once main is there, keeping what was switched on or off. RX 9070: 47 variants and the hook line on
  the start screen; "read again now that the game is loaded" with Exp x2 still on; Exp x4 then switched Exp x2 off. Not
  covered: a rebuild on the start screen after returning there from a game (the list isn't provisional then; a restart
  picks the new one up).
- **Object cache keyed by the compiler's content (0018):** the key had `zig.exe`'s size and date, and `make dist` copies
  `zig.exe` again with a new date, so extracting a new zip over a folder threw the cache away ("made with other compile
  settings or headers"): every update would have been a full build. Now `zig.exe`'s bytes are hashed into the key. RX 9070:
  zip A (full build, 354 s), zip B from a second `make dist` extracted over it, Rebuild game code: 777 reused, 13 s.
- **Setting up again keeps the cache (0017):** `rt_remove_game_files_for_setup` (paths.c) leaves the `<work>-cache` folders;
  Delete game files (`rt_remove_game_files`) still removes them. Safe whatever files come: objects are reused only when
  their C is the same.
- **Setup accepts more layouts (0015, 0016, `launcher.mm`; decided 2026-12-30 instead of reading .nsp / .xci):**
  - `find_game` collects every exefs (main + main.npdm) and romfs (nx/) up to four levels down (not inside one found, nor in
    mods / dlc / DLC pack folders); `pick_game` chooses: exefs of 1.2.0 > another version > another game; romfs full + patch4
    > full > few files, beside the chosen exefs first. All candidates and the choice in the log (`[launcher] setup: ...`).
  - Only one half found: the chosen folder's parent too (one level) - the romfs or exefs folder itself chosen.
  - The base game's romfs (no `patch4/INFO0.bin`) chosen while an update-only romfs is there: refused, FAIL_SPLIT_UPDATE
    ("The base game and the update are separate"). New: FAIL_NO_EXEFS / FAIL_NO_ROMFS. `LARECOMP_LAUNCHER_SHOT=<f>:fail<1-17>`.
  - DLC: a folder named by a pack id or with the id in its name ("... [010055D009F79003][v0]"), holding romfs/, anywhere up to
    four levels down (beside the romfs / exefs and their folder, two levels, when one of those was chosen itself); copied
    under its id; the log lists packs found and ids missing; "Game files ready, with N of 6 DLC packs (the others weren't in
    the folder)." when done. Paths compared with separators evened out (the picked folder has backslashes).
  - Tested: a harness here (the usual layout, base + update side by side, two dumps, the romfs folder itself, bracket-named
    DLC, romfs alone); RX 9070 with NTFS junctions to `extracted/` (`C:\fe3h\layout-test`): romfs only -> no exefs; the
    romfs folder itself chosen -> found, 2 of 6 DLC after 0016; bracket-named DLC -> 2 of 6, copied, built. Not tested with a
    real base-game-plus-update dump (no 1.0.0 copy here); the patch4 check holds for the 1.2.0 copy (348 KB INFO0.bin).

## Session 22 (2026-12-30): start screen and menu redesign, on the `redesign` branch
- **Start here next time:** see part 3 above (merged into `fe3h` on 2026-12-31).
- **Branch:** `redesign` off `fe3h` (0.3.2), runtime only, no game-code rebuild; PRs and hotfixes stay on `fe3h`. Patches
  0001 to 0009 in this order (see "Start screen and menu look" above for where things live):
  - **0001, step 1 (start screen, direction A):** parchment bars in EB Garamond (380 x 50, 10 apart, top-anchored at 316),
    lavender selection with a violet ring and glow and a twinkling four-point star (Play's sparkle before); one status
    ribbon at the bottom, a warning (not 1.2.0, not a clean copy, not set up) in amber in its place with its tooltip, the
    Prepare Shaders state only with that test switch; the update notice as a violet chip upper right, the version small
    under the ribbon. Brent's picks: Garamond on the bars now, one ribbon line with the warning winning, the star twinkles.
    `menu_item()` / `sparkle()` removed.
  - **0002 + 0003, step 2 (Settings, direction B, start screen and in-game F1 alike):** violet panel in a gold double
    frame, square corners; text-only tabs, gold underline, LB / RB chips (clickable; Q / E without a controller); rows on
    hairlines, violet gold-edged selection, chevrons only on the selected row, labels as written, changed values light
    gold; description pane framed with the row's name as its title; hint row "A Select / B Back" in the controller's own
    words (`face_bindings()`: with Brent's Switch-layout bindings it reads "B Select, A Back", which is right). 0003: the
    bindings table's header and the scrollbars in violet.
  - **0004, step 3:** colours moved into `theme_colors()` and given to the start screen's style too (its buttons were
    ImGui's blue); pop-ups square in the double frame with `theme_heading()`; the licence window, name entry and on-screen
    keyboard the same; the progress panels with `theme_panel()`. The first Play's menu note gained a heading.
  - **0005, step 4 (fonts):** Source Sans 3 + EB Garamond, Baloo 2 removed, `ui_body_px` x 0.8; make dist / macOS bundle /
    AppImage ship Source Sans 3 (the AppImage now ships EB Garamond too: it was missing). README "License" updated.
  - **0006:** startup assertion (`SizePixels > 0`) - the Settings serifs were added at `g_font_small->FontSize`, still 0
    before the atlas is built. Fixed with the size kept at the add.
  - **0007:** tab names cut short ("Contro...") - fixed with `SetNextItemWidth` in the serif.
  - **0008 + 0009:** `RasterizerMultiply` for the redesign's fonts; Brent chose 1.7 with `LARECOMP_FONT_WEIGHT`.
- **Tested (RX 9070, 1440p and a small window, Brent):** start screen (ready and a not-clean warning: 3,697 files),
  controller / arrow keys / mouse on the bars; Settings Video and Controls on the start screen and in game; pop-ups (step
  3 "looking great"); fonts at 1.7. RTX 3050 Ti laptop at 1080p (start screen, Settings): accepted (part 2). Not tested:
  the update chip, Linux, macOS, Russian text with the new fonts.
- CHANGELOG: an "Unreleased" section for the redesign.

## Session 20, part 3 (2026-12-30): #90 fixed, 0.3.2 released; menu redesign chosen
- **Start here next time:**
  1. **#87** (pointer hidden with a controller): still waiting for the RTX 3050 Ti laptop test (part 2, item 1).
  2. **#86**: still waiting for EmiGM24's `LARECOMP_LIBDEFLATE=0` run (part 2).
  3. **Start screen and menu redesign** (chosen 2026-12-30; done in session 22, on `redesign`): direction A's start screen with direction B's Settings, from
     the mockups (claude.ai/artifact/Q4gTxwSPTzNQA1vY5j9f2X, Brent's). A: parchment menu bars, a lavender selection with a
     violet glow, a violet ribbon hint strip for the status line, small four-point stars, the update notice as a violet chip;
     the title-movie background and the "Three Houses" title stay. B: a dark violet panel with a thin gold double frame,
     gold-underlined tabs with LB / RB, a gold-framed selection, the description panel on the right, a controller hint row.
     All drawn new (nothing of the game's); fonts EB Garamond (shipped) and Source Sans 3 (OFL, add to the licences folder).
     Steps, each tested before the next: (1) start screen, (2) Settings, (3) Game Files page, pop-ups, Mods tab, (4) the font.
     A skin on `runtime/ui/launcher.mm`'s layout, not a rewrite; runtime only. For the release after 0.3.2.
  4. **Cheats over hooks** (MilqueAndToast offered a PR on #85): asked that the hook wins and the cheat's instruction at
     that address is left out, with a warning in `fe3hrecomp.log` and on the cheat in Settings > Game. Merge it with the next
     change to `tools/`, so players rebuild only once. MilqueAndToast checked Better Sunday Motivation: none of its 13
     addresses is one of the 120 hooks, and the calendar hooks generate the same code with and without it; a synthetic
     cheat at a calendar hook replaced it even with the cheat off in game.
  5. Part 2's items 3 and 4 (setup layouts, RADV half-float conversion) and the session 20 list stand.
- **#90 (vend, 0.3.1, Legion Go 2, Ryzen Z2 Extreme / Radeon 890M, Bazzite, Proton, RADV 26.3.3):** "FE3H Recomp stopped
  because of an error" right after leaving a room in the monastery, Part II. The game starts the profanity filter
  (`nn::ngc::ProfanityFilter::Initialize`) now and then while walking around the monastery: on a Part II save (Crimson
  Flower ch. 17) every minute or so, the first time ~20 to 30 s in, in English too. The filter mounts system data
  `0100000000000823` (its word lists); `OpenDataStorageByDataId` answered "not available" and the SDK aborts:
  `svcBreak` in `nn::fs::QueryMountSystemDataCacheSize`. Not a 0.3.x regression: never reached before.
  - **Fix (ours), `runtime/services/sysdata.c`:** such archives get a stand-in, a RomFS image made in memory whose files
    hold zeros; for `0100000000000823` one file, `version.dat` (4 bytes). The filter starts, reads `version.dat`, asks for
    nothing more, filters nothing. Nothing of the console's is shipped, nothing is written to the game files. A folder
    `<game files>/sysdata/<id>/` takes an archive's place (testing); `LARECOMP_SYSDATA=0` gives the old behaviour. Another id
    the game asks for is logged `[sysdata] <id>: not available (no stand-in for it)`: add it to `known[]` then.
  - `romfs_build.c`: `romfs_layout_zeros()`, the image `romfs_layout` makes of a folder of such files, without the folder;
    `make test-sysdata-romfs` checks the two match byte for byte (1, 3 and 20 files).
  - **Tested:** RX 9070, a Part II save: with the stand-in (first from a folder, then in memory) ~5 minutes in the
    monastery, the filter started more than ten times, no crash; with `LARECOMP_SYSDATA=0` the #90 crash after ~20 s, same
    call chain. vend, with the test exe on the Legion Go (Proton): fixed.
- **0.3.2 released (2026-12-30):** the #90 fix alone; runtime only, no game-code rebuild (vend's test exe ran on 0.3.1's
  game code). #90 closed with the release link.
- **FSR 4 wording** (Brent's correction, 2026-12-30): FSR 4 runs on the Radeon RX 6000 and 7000 too; the full feature set
  is RX 9000 only. Text in the program or README must not say "needs an RX 9000".

## Session 20, part 2 (2026-12-30): #85, #88, #89 merged, 0.3.1 released
- **Start here next time:**
  1. **#87** (hide the mouse pointer when using a controller, MilqueAndToast, on by default; tested by its author on AMD
     only): test on the RX 9070 and the RTX 3050 Ti laptop with a controller, F1 Settings and name entry included; then
     rebase (CHANGELOG) and merge. Held back from 0.3.1 for the laptop test.
  2. **#86** (crash on Play, 0.3.0, RTX 3060, 621.47): waiting for EmiGM24's run with `LARECOMP_LIBDEFLATE=0` (batch file
     posted). See below.
  3. **Setup accepts more extracted layouts** (decided 2026-12-30, instead of reading .nsp / .xci; see Long-term ideas): find
     `exefs/` and `romfs/` a level deeper and under the folder names common dump tools and emulators use, and say what is
     missing or wrong (base game without the update, "DLC packs: 4 of 6", which extra files are in `romfs`, listed in the
     log). No decryption, and the README names no key or hacking tools.
  4. **Hardware half-float conversion on native RADV** (#77 follow-up): MilqueAndToast measured `LARECOMP_H2F=hw` on an
     RX 9070 XT (CachyOS, Mesa RADV 26.3.3, 0.3.0): GPU time per frame 16 to 46 % lower, Battle Preparations ~44 -> 60 fps,
     no visual problems seen. Asked for one more card (RDNA 2 / 3, or a Steam Deck with the AppImage) before it is on by
     default there; then a small PR (native RADV only, AMDVLK and Wine / Proton unchanged, `=soft` as the fallback).
  5. **Cheat variants replace hooks silently** (open, from #85's review): `emit_body` (gen.py) checks `VARIANTS` before
     `self.patches`, so a cheat at the address of a `patches.py` hook drops the hook. Asked MilqueAndToast whether Better
     Sunday Motivation hits one (#59's calendar hooks at main+0x257d4c / +0x25aa1c are in the same function) and suggested a
     generator warning.
  6. The rest of the session 20 list below stands (game-code build time first).
- **#84 (0.3.0, "the game code didn't link"):** caused by a code cheat, Better Sunday Motivation. A cheat branch into the
  middle of a function was found only while writing the C, too late to make it an entry point, so the function's C called an
  `f_` that nobody defined. Reproduced here on `fe3h` before #85: `ld.lld: error: undefined symbol: f_7000253384`,
  `>>> referenced by main_145.o:(f_70002527e0)`. The player's log showed only the second line (below).
- **#85 (MilqueAndToast), squash-merged:** cheat branch targets are found in `scan()`, while function boundaries can still
  change; jump-table targets stay resolved across splits; an unsupported cheat instruction stops the generator with a
  message naming the offset and `cheats.txt`. `make test-gen-variants`. Changes the generator, so everyone rebuilds the game
  code once. **RX 9070:** with the cheat (GameBanana 717085) in `cheats.txt`, `make gen-main` + `make` linked, the cheat could
  be switched on, a Sunday activity gave the extra motivation, no crashes either way. **Release zip** (0.3.1, fresh folder set
  up from the game files): the start screen's build with the release's own generator and `cheats.txt` next to the exe
  linked; cheat selectable, save loads (after copying `save/` in: a new folder has none, so the game showed only New Game
  and its first-start DLC / update messages).
  - In a source checkout `cheats.txt` belongs in the project folder (the one holding `extracted/`), not `build/` next to the
    exe: the game reads it from its data folder. README says so since 0.3.1.
- **Game-code build logging (ours, for #84):** `gamebuild.c` logged only the last line of `link.log` (with lld the
  `>>> referenced by` line, not the error) and then deletes the build folder. Now the first `error:` line is logged for
  compile and link failures, and after a failed link up to 12 of the linker's lines as `[gamebuild] linker: ...` (symbols and
  object files only, never code). The build folder is still deleted: it holds the generated C. Tested with a sample lld log
  only; the real failure path not yet seen on Windows with it.
- **#88 (MilqueAndToast), rebased by us** (CHANGELOG only, authorship kept, PR closed by hand): `romfs_check_clean()` now
  checks DATA0 / DATA1 sizes and the patch4 INFO files even when the file count is off, and the crash dialog says when the
  game files aren't a clean 1.2.0 copy (it said "not a problem with your game files" in #86). RX 9070: `make test-romfs-crash`
  passed; clean copy: no warning; one extra file in `extracted/romfs`: the start screen warns (3697 files), the game plays.
- **#89 (MilqueAndToast), rebased by us** (CHANGELOG only, authorship kept, PR closed by hand): on Linux, `SDL_EVENT_QUIT`
  calls `quick_exit_handler()` before `exit(0)` (a draw could still be recording while validation's layer was torn down:
  signal 11 on close). `quick_exit_handler` already ends the process from `atexit`, so skipping later handlers isn't new.
  Linux only; merged on the author's tests (no Linux here).
- **0.3.1 released (2026-12-30):** #85, #88, #89 and the build logging; a one-time game-code rebuild. Tested on the RX 9070
  (source build and the release zip). Not tested: NVIDIA, Linux. #84 closed with the release link.
- **#86 (EmiGM24, 0.3.0, Ryzen 7 5800X, RTX 3060, 621.47, 3440x1440, no DLC):** crashes right after Play (`c0000005 accessing
  0x8` in `f_70007dd550`, guest call chain from nnMain). Its `romfs` has 3,706 files (a clean copy: 3,696). MilqueAndToast
  suggested a clean copy. The player says it worked before 0.3.0, so #72's decoder is asked about first: `no-libdeflate.bat`
  (`LARECOMP_LIBDEFLATE=0`), and what the 10 extra files are. If it plays with the batch file, the fault is ours (#72).
- **.nsp / .xci (asked again 2026-12-30):** stays parked (Long-term ideas). Reading them needs the player's `prod.keys` and
  decryption in our program, which is what Nintendo's complaint against Yuzu was about (runtime decryption with user-supplied
  keys; settled 2024, no precedent). The folder problems it would solve go to item 3 above instead.

## Session 20 (2026-12-29): #77, #82, #81, #83, #59 and #72 merged; ready for 0.3.0
- **Open work, in order of priority (decided 2026-12-29, onerag90):**
  1. **The game-code build on players' PCs.** Every release that changes `tools/` makes every player rebuild all of it
     (15 to 20 minutes on some PCs), and one file, `sdk_063.c` (476 KB of C), takes most of that: 992 of 1,038 s in report
     240956, 957 of 1,016 s on the RTX 3050 Ti laptop, 401 of 419 s on a Ryzen 7 9700X. Three directions, to look at in
     this order:
     - **Rebuild only what changed.** (Done in 0.4.0: the object cache, session 22, part 2.) SMRPG Recomp (below) keeps the start screen's earlier build pieces when the headers,
       flags and compiler are the same (its `GAMELIB_BASE_ID`) and compiles again only the files whose generated C changed.
       Our FE3H patches are all in `main`, so an update like 0.3.0's would then leave the `sdk` files, `sdk_063.c` among them,
       alone. First: check what our `runtime/gamebuild.c` does now.
     - **Keep the id when the code didn't change.** SMRPG's `GAMELIB_SAME` maps a new GAMELIB_ID to the earlier one when the
       generated code is byte for byte the same (only comments changed), so nothing is rebuilt at all.
     - **`sdk_063.c` itself,** for first installs: find out what in it is slow (one huge function, a pass blowing up at
       `-O1`), then split it or compile it (or the slow function) differently. Guess, not checked: the long-function
       splitting doesn't reach whatever it is. (Session 22, part 3: one 7,712-line function just under `SPLIT_AT`, LICM
       blowing up; but it no longer sets the build's length. Off the list.)
  2. **0195, the shader list,** and its cold test on the RX 9070 (session 18, part 4, points 2 to 5). Compare with SMRPG's
     approach (below): it keeps the code of every shader the game used on the player's PC and builds its whole list in the
     background before the game draws. One possible gain for us (a guess): after a translator change (as #77's) the shaders
     could be translated again from those copies at startup instead of during play.
  3. **Report 240956** (AMD integrated GPU): the player's second run, when it comes. If it still looks bad, slow first runs
     on "AMD proprietary shader compiler" need their own look (RX 6800 XT too); item 2 would help there most.
  4. **#67** (kajerwhom): retest on the RX 9070 once he has rebased it onto 0.3.0.
  5. **RX 6800 XT:** give it the desktop's `extracted` (its `exefs` isn't 1.2.0), so it can test 0.3.0's patches.
  6. **The `[nvn] frame rate: 60 fps` log line during 90 / 120 fps play:** reword (small).
  7. **AMD's own driver cache and pipeline libraries** (below): file an issue; fix only if libraries ever become a default.
  8. **Not tested yet:** #83 in the Abyss (needs a save that gets there), Linux.
  9. **The candle glow behind the altar** (Known open issues): minor; one lead not checked.
  - **Waiting on others:** 195937 (save), #39 (kajerwhom), #34 (draft, upstream), #50 (CikaZ87, Steam Deck; MilqueAndToast).
- **SMRPG Recomp** (Super Mario RPG, github.com/ElKiro1311/smrpg-recompiled, also on LAS Recomp; **MIT**, so code can be
  borrowed with its notice and credit; read 2026-12-29 (README, STATUS.md, Makefile), no code taken yet):
  - Game-code build: `GAMELIB_BASE_ID` (rebuild only changed pieces) and `GAMELIB_SAME` (keep the earlier id when the code is
    the same), see item 1. Its installer builds in-process with MSYS2's clang 23 and lld as libraries (64 MB thread stacks:
    with 2 MB, clang's `MemorySSAUpdater::recursePhi` overflowed on its generated code); a full build 11 min 42 s with 8 threads.
  - Shaders (its 0.49.0): the code of every shader the game uses is saved locally (`cache/shader_code/<hash>.bin`,
    `runtime/nvn/shader_seen.c`) and the background preparation at startup builds every pipeline in its list before the game
    draws: on a second boot 0 skipped draws and 0 pipelines built on entering an area (9,686 skipped in 2 s before). Also a
    shipped variant list with hashes and pipeline state only, no shader code (`runtime/nvn/shader_variants.txt`,
    `shader_prep.c`), as HWDER does. Saved shader code stays on the player's PC; we would never ship it.
  - Also there, not needed now: a CPU-level choice of game code (`lasgame.dll.cpu`; we have #11's x86-64-v2 build).
- **Merged, in order:** #77 (4987218f), #82 (433dce6b), #81 (a32b885b, after its rebase; identical to the tested
  commit), 74c1e7a4 (ours: `unistd.h` in exec.c for `rmdir()` with Clang on Linux, reported by MilqueAndToast), #83 (ab0d7eac),
  4c08bc40 (CHANGELOG PR numbers: Forgejo's squash merge can't edit files, so they're fixed in a commit after), #59 (a60b2555 to
  22f2cb86, kajerwhom's 7 commits rebased by us, fast-forward, authorship kept) with 8bd5d9af on top, #72 (a16f7ac3).
- **#77 / #82 / #81 test branch (RX 9070; RTX 3050 Ti with a `make dist` zip):**
  - RX 9070: `[vk] half -> float: hardware (unpackHalf2x16)` by default, `software (integer) (LARECOMP_H2F)` with `=soft`. The
    translator cache was set aside once. #82: 1280x720 applied while moving and kept over a restart. 59.8 fps.
  - RTX 3050 Ti: software conversion by default (as intended), the cache set aside once, #82's apply fine. With
    `LARECOMP_H2F=fscs`: "hardware in fragment/compute, software in vertex", GPU wait about 400-410 ms per 2 s against
    530-545 ms (roughly 25 % lower, one run each), no flicker or other visual problems seen.
  - #81's merge (on a cache already made by the test branch) printed only the hardware line: its TRANSLATOR_ID
    (17b59478ac62e762) was the test branch's, so there was nothing to set aside.
- **#83 (texture uploads):** reviewed (uploads only from `vk_tex_flush_deferred`; every pass, dispatch and copy path goes
  through `vk_full_barrier`, which resets the batch). RX 9070: clean, 59.8 fps, peak commit 5,974 MB; two runs with sync
  validation: 0 SYNC-HAZARD lines, the same validation messages as before (FSR 4 shaders, the 3.2 GB allocation, partiallyBound).
  Whether sync validation was really on isn't confirmed. Laptop ran fine (no log kept). **Not tested: the Abyss** (no save there).
- **#59 (90 / 120 fps), rebased by us** after no answer from kajerwhom: conflicts in `settings.h` / `settings.c` (kept
  `vsync`, took #59's `settings_frame_rate()` / `settings_set_frame_rate()`) and CHANGELOG. **8bd5d9af (ours):** #74's
  dynamic resolution read the selected rate; it now reads `rt_fe3h_presented_frame_rate()` (framepace.c), so the title and
  loading screens count as 30 with 90 / 120 selected. `tools/test_window_output.cpp` has its own `test_frame_rate`.
  - RX 9070, 60: `frame rate: 60 fps`, 59.8 fps, battle and the start screen and back fine.
  - RX 9070, 120: title / loading at `native title/loading interval (30 fps)`, `[frame-rate] verified timing active at
    120 FPS`, 119.5 fps in the Monastery and in battle. Dynamic resolution lowered at 9.1 ms frames (8.7 ms target) and
    raised on the start screen at 33.4 ms frames, so 8bd5d9af works. onerag90: camera, cursor and animation speed right.
  - RTX 3050 Ti at 60 (with #72, `make dist`): 59.7-59.9 fps, the start screen and back fine.
  - **Cosmetic, open:** during 120 fps play the log still prints `[nvn] frame rate: 60 fps` (kajerwhom's label for "no
    present interval applied"). Worth rewording.
- **#72 (libdeflate):** no rebase needed after #59. RX 9070 at 120 and 60: about 5 min, four returns to the start screen,
  no errors; `LARECOMP_LIBDEFLATE=0` prints `[loader] LARECOMP_LIBDEFLATE=0: using the game's resource decoder` and loads
  normally. RTX 3050 Ti (with #59, game code rebuilt once): fine. The load-time gain isn't measured here (on, it logs
  nothing); the author measured about 0.85 s into Battle Prep. The laptop's 12 `legacy fallback: 3D camera appeared after
  menu draws` around a battle are the known ones.
- **Report 240956 (RecompLauncher, 0.2.14, "has trouble rendering graphics"):** an AMD integrated GPU (`AMD Radeon(TM)
  Graphics`, 26.11.2, "AMD proprietary shader compiler", 720p output, 1920x1080 shrunk). A first run: game code built in
  1,038 s, pipeline cache 9 KB. In 6 minutes of play the driver took 689 s for 220 pipelines (one 83 s, many 8-15 s) and
  175 s for compute; about 171,000 draws skipped for pipelines and 33,000 for programs, so objects were missing. No fault,
  22-26 fps, cache saved (4.9 MB). Late in the run, with almost nothing left to build, about one draw per frame was still
  skipped: not explained yet. Asked the player for a second run's log. Driver table row extended.
- **AMD's own driver cache (from MilqueAndToast via Astra, AnyPS5 findings):** AMD's Windows VkCache doesn't key on the
  pipeline-library (GPL) mode (AnyPS5 issue 4768; their faults at 0xbeefdeadb000 / 0xbeefdeadbeef look like our
  0xbeefdeadc000). Their fixes: keep the GPL extensions enabled and only stop using them (PR 7828), or flip bit 15 of the
  SPIR-V generator word per mode (PR 6436). Players aren't affected (libraries are a test switch). Lowest-risk option for
  us: the bit flip, only with libraries on (ImGui builds its own pipeline at startup, so check that too); 7828's approach if
  libraries ever become a default. No issue filed yet.

## Session 19 (2026-12-25): #73 to #76 and #78 to #80 merged, tested on AMD and NVIDIA
- **Session numbers follow the chats:** what these notes called sessions 19 and 20 was still the session 18 chat, so they're now
  session 18, parts 3 and 4. Older commit messages still say 19 and 20.
- **Start here next time:**
  1. **#77** (faster half-float conversion on AMD): asked on 2026-12-25 to have it on by default only with AMD's own Windows
     driver, `LARECOMP_H2F=hw` elsewhere. Tested as it was on the RX 9070 (fine). It changes the shader translator, so everyone's
     shaders are rebuilt once: merge it before 0195's cold test. On NVIDIA the translator's test shaders came out identical.
  2. **#72** (libdeflate): **decided (onerag90): bundle it**, only the decompression parts, in `third_party/` with the licence notice,
     on in release builds; the game's decoder stays as the fallback, `LARECOMP_LIBDEFLATE=0` turns it off. It makes everyone rebuild
     the game code once, so it goes in the same release as #59. Needs an NVIDIA run (on by default).
  3. **#59:** cursor and free-roam camera fixed by kajerwhom (2026-12-23), needs a rebase, then the RX 9070 again. It removes
     `g_settings.frame_rate`, which #74's `dyn_update` reads: no merge conflict, but the build breaks until that's adapted.
     #67 waits for it.
  4. **0195 and the shader list:** see session 18, part 4, points 2 to 5.
- **RX 6800 XT (26.12.1, 1440p, FSR 4, the same test build with #77): the battle compute shaders on by default (0185) accepted
  on an older AMD card.** Monastery, then the prologue battle; onerag90: everything fine. Run 1, our cache empty: all built
  16.9 s after the start (the two 3,760 ones 1.7 and 4.7 s), and no prebuilt shader kept the game waiting. Longest frame 9.3 s,
  once, while FSR 4 started on the way into the Monastery (0.1 s in run 2). Peak commit 7.8 GB, 7.3 in run 2. **#77 is fine there
  too** (hardware conversion on, no errors).
  - **That PC's game isn't 1.2.0:** main 0x20a0000 bytes and 34,597 functions (1.2.0: 0x21e8000 and 35,549), and the DLC never
    loads. Only its `exefs`: the start screen's check found the `romfs` clean, the same pair as in report 225361. The start
    screen didn't say so; now it does. The large battle shaders are the same ones, so the result stands. Give it the desktop's `extracted` before it's used for #59 or #72, whose patches need 1.2.0.
  - **One late frame (31 to 36 ms) in nearly every 2 s of play there, at 59.9 fps, in both runs;** RX 9070 and RTX 3050 Ti: 18 to 19.
    Not noticed in play, cause and age unknown. To try when next there: V-Sync Off (#73's report: FIFO with FreeSync on AMD).
- **Merged:** #74, #73, #75 (rebased onto #74, both change `dyn_update`), then #79, #78, #76, #80 (rebased onto #76).
- **RX 9070:** V-Sync On = FIFO, Off = immediate, saved over a restart; Auto is FIFO there
  (borderless has no mailbox). Dynamic at 30 fps: 2.5 min at a steady 30 without a drop. Second batch with #77: movie, Monastery,
  battle, start screen and back twice; peak commit 6.3 GB.
- **RTX 3050 Ti laptop (621.01, 1080p, DLSS Quality, `make dist` build with #76 to #80):** Sharp menus off and on, resizing, movie,
  battle, start screen and back, V-Sync in all three settings: no errors, 59.8 fps; peak commit 5.9 GB. **Covers #69 on NVIDIA too.**
- **Dark leaves in the Monastery** (whole leaf cards near black next to bright ones): the same on both makes and without #76 to
  #80, so not from these. Not compared with a Switch.
- **`cache/previous` works both ways** (0188, RX 9070): set aside at #77's translator change, back in use on returning to `fe3h`.
- **Not tested:** #75 with a real shader rebuild here (MilqueAndToast did, RX 9070 XT); Linux.
- **#50:** CikaZ87 (Steam Deck): applied resolution changes go back to automatic; MilqueAndToast is looking into it.

## Session 18, part 4 (2026-12-23 and 24): battle shaders, shader list, #69, Monastery mesh detail (0180 to 0194)
- **Start here next time (details below):**
  1. **Review #72** (MilqueAndToast, optional libdeflate for resource loading; check its licence and loading times) **and #73**
     (MilqueAndToast, V-Sync setting; conflicts in one file). Neither looked at yet. Their texture locking PR, split from #69, is
     still to come: loading times before and after, and try it against 195937.
  2. **0195, build the shader list faster:** more than one worker while the game's own shaders leave room, earliest scenes
     first. Then a cold test on the RX 9070 with the larger list (229 programs, 382 pipelines so far): `mv cache cache-keep`, Adrenalin's
     Reset Shader Cache, `LARECOMP_SHADER_LIST=1`; afterwards `rm -rf cache` and `mv cache-keep cache`.
  3. **Until then, play with `LARECOMP_SHADER_LIST=record`** in places the list doesn't have yet: battles with magic, other maps,
     menus, cutscenes. Keep `shader-list.bin` (not in git; outside `cache`).
  4. **NVIDIA with the list:** translate the depth formats (D32_SFLOAT_S8 / D24_S8), so one list fits both makes, then test on the
     laptop. Then decide what a release's list should cover; no list in a release before that.
  5. **Later:** the very large compute shaders as a group (AMD first).
- **Tests on other PCs, before the next release:**
  - RTX 3050 Ti laptop: #69, `test-69.bat`, one run with Sharp menus on, one with it off: Load menu, resizing, a battle.
  - RX 6800 XT: the battle compute shaders on by default (0185), `test-defaults.bat`, both runs into a battle with effects: when
    the 3,760-instruction shaders are ready, longest frame, light patches.
- **Waiting on others:** 220797 (what's in the player's DLC folder; the setup patch waits for it), 195937 (save), #59, #67 (waits for
  #59), #34, #39, #50. kajerwhom: note about the mesh detail fix (0191) drafted, with the question of applying the setting without
  a restart.
- **Fetching a PR again:** `git fetch forgejo +pull/N/head:prN`. Without the `+`, a rewritten PR leaves an older `prN` branch as it
  was (#69: the merge ran on the old code until `device.c` conflicted). Check `git log --oneline -1 prN` against the PR.
- **0.2.14 released** (2026-12-22).
- **HWDER** (Hyrule Warriors: Definitive Edition recomp, github.com/blocker-3/HWDER, MIT; read, no code taken): prepares
  shaders from a list with each shader's place in the game's files (path, offset, size, hash) and the exact pipeline
  state it is used with. That avoids what made our precompile useless on AMD (guessed state), but only works for
  shaders that can be read from the files, and ours missed 12 of 15 compute shaders (0103).
- **0180 (test, log only, `LARECOMP_SHADER_COVERAGE=1`):** how many of the shaders play uses can be found in the
  player's files, now also unpacking the packed entries of the DATA0 / DATA1 archives and `.gz` files, and looking in
  the program (`coverage.c`; lines start with `[coverage]`).
- **0180 run (RX 9070, warm, monastery + battle):** every packed part unpacked (4,092, 12.8 GB; 65 s in all), so the
  packed format is right. Found: 229 of 235 vertex and fragment shaders (26 only in packed parts, 9 in the program:
  places the precompile never looked), but 3 of 21 compute shaders; 17 of the 18 missing came with the battle, 6 are
  over 4,000 instructions (skipped anyway).
- **Decided (onerag90):** try a prepared list for the vertex and fragment shaders; fine to ship hashes and file
  positions in it, never code. First a cold start with and without it on the RX 9070: no clear gain, no list.
- **0181 (test, same switch):** the missing shaders are searched for by their own code (kept in memory only) in the
  files, in what's packed in them (also packed within packed, bare zlib) and in the program; `[coverage] search:` lines
  say where, with the nearest control section. Shaders the first search found are included as a check.
- **0181 run (RX 9070, one battle, no magic users):** all 12 missing compute shaders found whole, every one in the main
  program's read-only data, its code 0x850 bytes after its control section (0x848 in the data files: why 0098 to 0104
  and 0180 missed them). The check shaders were found too. Five tiny vertex / fragment shaders aren't in the files.
- **0182 (test, `LARECOMP_CS_PREBUILD=1`, off by default):** the program's compute shaders built in the background from
  the first draw on. No state to guess (a compute pipeline has none) and nothing shipped: read from the player's own
  program. Entered in the prewarm's table, so the game uses them built or not, and later sessions prebuild them even
  with the switch off (compare with fresh caches). Over 2,000 instructions: one at a time, after the rest was queued;
  over 4,000: only with `LARECOMP_VK_BIG_CS=1`. The log says how many, when all are built, and for each compute shader
  the game first uses whether it was prebuilt and ready.
- **0182 run (RX 9070, both caches empty, start screen to battle; A without, B with):** 23 compute shaders in the program
  (and 12 very large, skipped), 36 builds with the buffer-texture variants. Under 2,000 instructions: all 14 the battle
  used were ready at first use; compute built in play up to then 27 s (A) against 2.2 s (B). The two of 3,971
  instructions weren't: 61-102 s per build, six such builds one after another, all built only after 329 s; the battle
  (71 s after the start) waited as long as without the switch. Worse in B: the prebuild took every worker for the first
  20 s, 23,000 draws skipped for pipelines by t=25 against 9,400 (one run each). Memory alike (about 7.2 GB).
- **0183:** one small build at a time, so the start screen's shaders aren't held up; the [scf] line for large ones. Next
  run: with `LARECOMP_SCF_BAR=1 LARECOMP_SCF_BRX=1` too (structured, the 3,760 / 3,971-instruction ones built in 1.4-3.2 s
  in session 13). Very large ones stay skipped, so the light patches' cause (8,630 without its partners) stays out.
- **0183 run (C: as B, with `LARECOMP_SCF_BAR=1 LARECOMP_SCF_BRX=1`):** the small ones ready at first use again (14 of 14).
  The two large ones the battle uses (3,760 instructions structured, 3,971 before) built in 1.6 and 3.7 s instead of
  about 78, but only once the battle asked: two of 3,575 ("switch loop kept: barrier inside a branch at 218") were ahead
  of them in the list and took 60 and 83 s; no battle so far used those. The start is no longer held up (draws skipped
  for pipelines by t=14: A 448, B 3,719, C 234). Peak commit 6.9 GB. A and B, seen by onerag90: some slowdown and cut-ins
  not complete the first time in B.
- **0184:** large ones that stay a switch loop aren't prebuilt (the game builds them if it uses them, as before), so with
  the two switches the 3,760 ones should be ready within seconds. Without them no large one of that kind is prebuilt.
  Next: the RTX 3050 Ti laptop with all three switches (`test-cs-prebuild.bat`), then the defaults.
- **0184 on the RTX 3050 Ti laptop (621.01, all three switches, `test-cs-prebuild.bat`):** run 1 (our cache set aside;
  NVIDIA's own not cleared): all built 18 s after the start, the 16 the battle used ready at first use, both 3,760
  ones among them; peak commit 6.1 GB (with the very large ones in session 14: 11.7-15 GB). Run 2: everything ready,
  5.5 GB. 59.7-59.8 fps after loading, no errors. onerag90: effects fine in both, no light patches. The 3,760 ones built
  in 0.3 s, so probably from NVIDIA's cache: a player's first launch can take longer. Run C on the RX 9070: no light
  patches either; cut-ins still outlines the first time.
- **Cut-ins as outlines the first time are vertex / fragment pipelines, not compute:** run C builds 6-10 of them in 2 s
  windows (1.4-2.7 s in all) with no compute draw skipped there. That is the prepared list's job; its check: complete
  the first time from empty caches.
- **0185, defaults:** `LARECOMP_CS_PREBUILD`, `LARECOMP_SCF_BAR` and `LARECOMP_SCF_BRX` on for NVIDIA's and AMD's own driver
  on Windows (`g_vk.cs_tested`), `=0` turns each off; off under Wine / Proton, on Linux, RADV and Intel (not tested).
  0184's order (the 3,760 ones ready within seconds) is not seen on an older AMD card: RX 6800
  XT before a release. Also:
  - The two SCF switches changed every shader's cache key; now only that of shaders with a BAR / BRX. Otherwise the
    new defaults would have thrown away every player's saved translations and prewarm.
  - Large switch-loop compute shaders recorded by earlier versions (the 3,971 ones, 60-100 s in AMD's driver) are no
    longer prebuilt at launch.
  - Very large compute shaders are skipped before being translated: 162 and 198 ms hitches in the laptop's first battle
    (134 and 163 ms of it translation; about 20 ms in run 2, with the translations cached). Not measured yet.
- **0185 run (RX 9070, both caches empty, no switches):** validated there. All built 24 s after the start, about 35 s before
  the battle; every prebuilt shader ready at first use, the 3,760 ones too. Longest frame at the first big effects 71 ms
  (run C 127), at the second group 20 ms (122): skipping before translating removed those hitches (not rerun on the
  laptop). Peak commit 6.5 GB, no errors; onerag90: effects fine, only the gambit cut-in incomplete the first time. Left:
  hitches of 60-85 ms waiting for vertex / fragment pipelines, 40 s of those built in play.
- **0186, the shader list (test, off; `shaderlist.c`, `list_*` in exec.c):** `LARECOMP_SHADER_LIST=record` notes every
  vertex / fragment program and pipeline a session uses (the prewarm is off meanwhile), searches the files for each shader's
  place and writes `shader-list.bin` (project folder or next to the exe, outside `cache`, ignored by git): code hashes,
  places, sizes, keys and pipeline states, no code. `=1` reads the shaders from the player's files at the first draw,
  translates them and builds everything on one worker in the order first used; a draw that needs one has it built at
  once. Same make of graphics card only so far (depth formats differ between them). Tested on made-up files and a
  stand-in driver. Check: from empty caches, is the first gambit cut-in complete? No clear gain, no list.
- **0186 runs (RX 9070; one battle recorded, then both caches empty with the list):** the list works. 150 of 156 programs
  and 223 pipelines built 37 s after the start, on one worker, about 20 s before the battle; onerag90: the gambit cut-in
  complete the first time (outlines before). By t=138, against the 0185 run (same battle, no list): pipelines built in
  play 42 (2.2 s) against 232 (37.2 s); draws skipped for pipelines 357 against 11,785; 2 s intervals with a frame of
  50 ms or more after loading 2 of 58 against 18. Peak commit 6.5 GB both. The start screen wasn't held up. 6 of 196 shaders
  (1 vertex, 5 fragment) aren't in the files.
- **0187 `LARECOMP_SHADER_LIST=convert`:** adds what `cache/warm.bin` holds from earlier sessions to the list, without
  playing again. Its records lack only the shaders they belong to: every vertex / fragment shader in the files is hashed
  with every key the records call for and looked up among their translations' hashes (`list_match`). Tested on made-up files
  against a recorded list: the same, but for shaders not in the files; buffer-texture variants not covered by that test.
  Run on the real cache (RX 9070 PC, 54 s): 290 of 3,450 pipelines converted; the list went from 156 programs / 248
  pipelines / 196 shaders to 216 / 362 / 271 (240 different of the game's 1,121 vertex and fragment shaders). Of the others,
  nearly all lacked both shaders: they are copies from older translators. The 3,450 records hold only 152 different
  pipeline states, 145 of them in the list, and about four in five of the saved translations (sample of about 100 of 3,547,
  by file date) are older than the current translator. So little was left to convert.
- **0188 (run on the RX 9070, results below):**
  - **Old caches were never dropped.** `warm_start_files` drops a record whose translation is gone, on the assumption that a
    translator change removes them; nothing did, so each launch built the pipelines of every earlier version. Now
    `cache/translator.txt` names the version; at another version's first use the translations and prewarm records are set
    aside in `cache/previous` (taken back if that version runs again; what was there before is deleted). Test switches
    that change the keys are not part of the version: their copies still add up. A cache without the file is taken as the
    current version's, so existing leftovers stay until the next translator change. By hand, in a source checkout:
    `find cache/xlat -name '*.bin' ! -newer runtime/nvn/maxwell/scf_cfg.c -delete` (the translator file changed last).
  - **`LARECOMP_SHADER_LIST=record` in normal play:** the prewarm stays on; programs and pipelines are noted at their
    first use in the session (`get_pipe`), prebuilt or not. The files are searched only when a shader turns up whose place
    isn't known; one not in the files is marked, so it isn't searched for again. The list is written without holding up
    the drawing thread. One from another make of card is kept as `shader-list.bin.old`.
  - **Run (RX 9070, 6.5 minutes with the Monastery; old translations deleted by date first):** 2,904 records dropped; at launch 333
    programs and 546 pipelines built in 0.1 s (2,135 / 3,447 in 2.4 s before), 69 compute shaders instead of 277.
    Recording with the prewarm on works: file search 43 s in the background, no frame over 31 ms while it ran except
    at two loading screens. The list went from 216 programs / 362 pipelines to 229 / 382, so most of what this session used was in it.
    Setting a cache aside in `cache/previous` has not happened in the game yet (needs a translator change).
- **#69 (snapshot reuse, MilqueAndToast), split as asked; squash-merged (914d215b):** the cache only, texture locking comes
  as its own PR. Code read: a snapshot is reused only for the same image (generation numbers); at most two sizes per texture, 16 in
  all. RX 9070, Load menu, Sharp menus on: image views created per 2 s 240 -> 0, copies and draws unchanged, nothing
  skipped; onerag90: looks fine, resizing and the Monastery included. Not seen in the log: a battle. One 1.8 s freeze as
  the save loaded, when FSR 4 first started at 1280x720 (probably its first set-up at that size); 170 ms per FSR restart
  while resizing. **Not tested on NVIDIA: do that before the release** (RTX 3050 Ti laptop, `test-69.bat`, Sharp menus on and
  off), together with the RX 6800 XT run.
- **Monastery NPC mesh detail stopped working during a session (onerag90, RX 9070):** right after loading, characters
  have their outlines far away; after a lap round the Monastery they don't, closer up. 0189's log: up to 6,400 checks
  in 10 s recognised at first, none after about two minutes. 0190's log: characters turn to "older handle" one after another
  about a minute in. Cause: the check compared the 16 bits after an actor's slot number with the slot's generation, but
  the game doesn't keep the generation there: when it makes a handle it takes the slot from the actor and the
  generation from the scene's table. Both are 0 while a slot is in its first use, so it worked until the slots were reused.
  With `LARECOMP_NPC_DETAIL_WIDE=1` (accepts any live character model) the outlines stayed for the whole lap.
  - **0191: compares the slot number only. Validated on the RX 9070:** same lap without the switch, onerag90: the outlines
    stay; the log recognises characters in every 10 s of play up to the end (160 s), and no slot check fails. No frame spikes after
    loading. Not tested on other PCs.
    Not looked into: 2,400-3,700 checks per 10 s are of models whose row names another slot ("row has another slot");
    nothing looked wrong for it. `LARECOMP_NPC_DETAIL_LOG` and `LARECOMP_NPC_DETAIL_WIDE` stay as test switches.
  - The setting is read once at launch (going back to the start screen doesn't apply it); that wasn't the cause.
- Patch numbering continues at 0195 (0194: these notes).
- **Open before players could get a list:** thousands of pipelines take minutes on one worker (0186: about 6 a second);
  other makes of card (depth formats: D32 stands in for D24 on AMD); what a list for release should cover.
- **After 0182, if it works:** the very large ones as a group (structured, Batch B switches), none used until all are
  built: that was the cause of the light patches. AMD first; NVIDIA's build times and memory are a separate problem.

## Session 18, part 3 (2026-12-22): #70, #61, #71 merged, 0.2.14 prepared
- **Merged (merge commits this time, not squash):** #70 (90854d7e), #61 (6c61d720), #71 (9d061215), all by
  MilqueAndToast. Tested together on the RTX 3050 Ti laptop (621.01, 1080p, DLSS Quality, `make dist` builds of `fe3h`
  before and after, two runs each), then merged on the RX 9070 (1440p, FSR 4): no errors, 59.8 fps in steady play.
- **#70 (prewarm of the base programs that pick buffer-texture variants):** shader waits per session on the laptop 28 ms
  before, 21 ms on the first run with it, 0 on the second (305 -> 314 programs prewarmed, the same 524 pipelines). The
  list is saved on a normal exit only.
- **#61 (Native dynamic resolution):** goes by the running upscaler and leaves the saved choice alone with Sharp Menus and
  Dynamic. No problems on the laptop with DLSS, FSR 3 and FSR 1, but the GPU never fell behind there, so an actual
  resolution drop is tested on AMD only (by the author). While off, the game gets a fixed 1 ms GPU counter step.
- **#71 (short sleeps, Windows):** sleeps up to 50 us yield once, then spin, instead of `nanosleep` (1.1 ms median).
  Author's RX 9070 XT, 2,000 frames: presents over 20.8 ms 11 -> 3. Laptop: 2 s intervals with a frame of 25 ms or more
  15 of 29 -> 12 of 33 and 8 of 31, not the same play, so only a hint. Limited to 4 logical processors (i5-12600K):
  36 / 28 without, 47 / 27 with, no benefit shown, so 0176 leaves it off by default at 4 or fewer
  (`LARECOMP_SHORT_SLEEP=1` / `=0` forces it; logged). 0176's default isn't tested on a real 4-thread PC.
- **#69 (snapshot reuse), still a draft:** at most two sizes per texture now, video memory flat. Asked to split it: the
  cache alone, and the texture lifetime / locking part alone. Registering or freeing a texture would wait for a whole
  command list on every PC, and loading leaned slower (median 6.75 -> 7.25 s, 5 of 10 pairs faster). The locking part
  closes a real gap: `register_texture` writes the pool entry's view outside any lock the renderer takes. Worth trying
  against 195937, but only a guess.
- **193690 (Chapter 2 endless loading): the player confirms it's gone on 0.2.13.** Cause never found.
- **Open:** #59 (analog-stick cursor and free-roam camera too fast above 60; no reply yet), #67 (waits for #59), #69
  (split), 195937 (needs the player's save), 220797 (DLC pack 4), #50 (game code built on the Deck?), the three Proton reports, `sdk_063.c`,
  #34 (rebase onto #57), #39 (old). Close #54 once 0.2.14 is out.
- **RecompLauncher 225361, "shows 1.0.0" (0.2.13, CachyOS, Ryzen 7 9700X, RX 7900 XTX):** `exefs` from an older version
  with a clean 1.2.0 `romfs`: main loads at size 20a0000 with 34,597 functions (1.2.0: 21e8000, 35,549). Reply drafted:
  extract `exefs` again with the update applied, back up the saves, set up again.
- **RecompLauncher 220797, crash at start (0.2.13, CachyOS, Ryzen 9 5900X, RX 9070 XT, no mods):** `exefs` and `romfs`
  are 1.2.0, but DLC pack ...79004 is 11,785 MB (ours: `DATA0.bin` 33,920 and `DATA1.bin` 42,816 bytes). c0000005 at
  address -1 in main, soon after the packs are mounted, before the title screen. Guess: the base game's romfs is in that
  folder, and its larger `DATA0.bin` corrupts memory. Reply drafted: move the pack out and try again; how was it
  extracted, and what's in the folder?
- **Planned patch, one for both (not started):** setup refuses an `exefs` whose main isn't build id `89048449...`, and
  the start screen says so to players already set up; a DLC folder holding the base game's files is left out, said on the
  start screen and in the log. Waiting for 220797's answer before writing the DLC check; the `exefs` check needs nothing
  more. If RecompLauncher extracted the files for either player, tell its developers.
- **#62 works on real PCs:** both reports set up the game code under GE-Proton11-15 on CachyOS (225361's log shows the
  whole build, `clang (direct)`, 420 s). A Steam Deck build is still unconfirmed (#50).
- Patch numbering continues at 0180 (0176 short sleeps, 0177 release, 0178 and 0179 these notes).

## Session 18, end (2026-12-20): #58, #68, #57 merged; #59 tested
- **Merged:** #58 (Debug tab, F8 hitch reports; 62f6acaa), #68 (Sharp Menus: Vulkan attachment limits instead of the
  3840x2160 cap; 31e13288), #57 (native FSR 3.1.6 on Linux; bca0eefd). #68 and #57 ran together with #59 on the RX 9070
  at 1440p (Windows): FSR 3, FSR 4 and Sharp Menus active, no errors in the log. Outputs above 4K weren't tested here,
  nor either PR on NVIDIA. #57's aarch64 AppImage (provider on by default) is untested.
- **#59 (90 / 120 fps, kajerwhom), at 2f103322: not merged.** The four review points are done (40 removed, 60 left
  alone, Experimental labels, `60 fps` log line); his hour of play at 120 is his own report. RX 9070 at 1440p: 60
  unchanged, title / loading held at 30 only with 90 / 120, up to 120 fps in light scenes and mostly 80-110 in heavy
  ones, animations at the right speed. **Too fast above 60: moving the battlefield cursor, and rotating the camera in
  free-roam (the Monastery).** Both with the analog stick, reported on the PR. From reading: the patch corrects the
  battle camera and button repeat, and nothing was found for the free-roam camera or stick movement of the cursor.
  Merging it means about 1,250 lines of timing code (framepace.c), and every player's game code rebuilds
  (tools/patches.py).
- **#67 (40 fps):** on hold until #59 is in, then a new test on the RX 9070 (the approach changed).
- **#69 (feedback snapshots reused, MilqueAndToast):** on by default, AMD only so far. Asked for: an NVIDIA test,
  loading times before / after (registering and freeing textures now waits on the backend lock), video memory with
  Internal resolution on Dynamic (up to 16 snapshots kept). kajerwhom asked to try it on his RTX 3080. Needs a rebase.
- **#61 (native dynamic resolution, out of draft):** asked for: go by the upscaler that's running, not the one selected
  (with FSR 1 as the fallback it's still forced off); leave the player's choice alone with Sharp Menus and Dynamic, or
  say what breaks; an NVIDIA test. Needs a rebase.
- **#34 (FSR 4 on Linux):** still a draft, needs a rebase onto the merged #57. **#39:** old, conflicts.
- **195937, Abyss floor, paused:** the screenshots show whole floor pieces flat black or flat blue with sharp edges,
  the crack detail still there. On 0.2.13 the floor was wrong with `LARECOMP_TEX_FULLHASH=1` and again with
  `LARECOMP_NO_WRITE_WATCH=1` (which also turns the vertex cache off), so outdated texture contents, write tracking and
  the vertex cache aren't the cause. No emptied pool slot was sampled either. Next: the player's save (asked, not
  sent). Guess: the wrong texture or constants bound to those pieces. #69 also locks texture registration, so it's
  worth a retest on a build with it. `LARECOMP_TEX_FULLHASH` writes no log line when on; it should.
- **Test batch files for players: one line only.** Sent through RecompLauncher, line breaks are lost and the window
  just closes. Join the commands with `&`: `cd /d "%~dp0" & set "LARECOMP_HANG_WATCH=30" & fe3hrecomp.exe > run.log 2>&1`
- **Fixing a contributor's conflict ourselves** (CHANGELOG only, as for #57): if the PR allows maintainer edits, merge
  `fe3h` into the fetched PR branch, resolve, `git push <their repo> prN:<their branch>`, then squash on Forgejo.
- **Next release: held** (decided 2026-12-20). When 193690 or 195937 is fixed, when #59 is ready, or early to mid
  January with what's there. #69 and #61 go in if ready. Close #54 (FSR 3 on Linux) once it's out.
- **Start here next session:** replies on #59, #69, #61; 193690 (retry from the save on 0.2.13); the save for 195937;
  #50 (built on the Deck?); whether 0.2.13 fixed the three Proton reports.
- Patch numbering continues at 0176 (0174, 0175: these notes). The notes use the onerag90 handle only.

## Session 18 (2026-12-18): RecompLauncher reports, 0169 to 0171
- **RecompLauncher:** FE3H Recomp is listed there, and its players' reports come with a log and their PC. None of the
  first seven is from 0.2.13. Replies drafted for all.
- **193690, Chapter 2 endless loading:** 2 h 23 min into one session: autosave, a save to slot03, then the loading
  screen at a steady 60 fps (28 draws a frame, nothing uploaded) for 12 min until closed. The seven earlier auto + slot03
  saves were each followed within seconds by a prio 39 worker thread and uploads; this time there was neither, so the
  load never started. Commit flat at 7.1 GB, no errors, no mods. `LARECOMP_HANG_DUMP` stayed quiet: the main thread kept
  running. Asked: retry from that save on 0.2.13, the save folder, how the files were extracted. If it happens again:
  a log with `LARECOMP_HANG_WATCH=30`. Guesses: a rare timing problem, or a bad game file.
- **195937, wrong terrain textures:** nothing in the log shows it. First guess, since ruled out (see session 18, end):
  a texture kept from before its memory was reused. `upload_texture` (textures.c) trusts write tracking plus a
  4,096-byte sample; the periodic full hash is the safety net, but its 4 MB a frame budget means a texture over 4 MB
  never gets it (read in the code, not shown to be the cause). Test: `LARECOMP_TEX_FULLHASH=1`, and screenshots before
  / after a restart. onerag90's saves don't reach Abyss yet; Cindered Shadows may do. No fix until a test says so.
- **189953 (Steam Deck, 0.2.10), 162377 (Fedora, RX 7900 XTX), 165381 (CachyOS, RX 9070 XT, 0.2.9):** the Proton
  `manifest_create Unexpected` build failure, fixed by #62 in 0.2.13. The CachyOS one has Mesa 26.3.1 (#48, #52) too.
- **180543, stutter (0.2.9, Xeon E5-2689, RX 470, v2 game code):** mostly CPU-bound: 18-26 fps, about the same at
  1080p and 960x540, `wait` 3-4 ms per 2 s in the busiest scenes. Plus 40 slow pipeline builds (79 s of driver time, one
  29 s). Unexplained: two stretches at ~18 fps instead of ~24 with no logged change.
- **207422, "DLC doesn't work" (0.2.12):** only pack ...79001 installed; it loaded fine.
- **#50, CikaZ87's Steam Deck log (0.2.13, under Proton):** starts, draws right, 7 min, clean exit, the #48 workaround
  on (Mesa 26.2.0-devel). The game code was already built, so the Deck build itself isn't confirmed. 45-50 fps in light
  scenes, mostly 17-23 in heavy ones at 1080p for a 1280x720 picture; 28-37 around 720p and below, maybe in
  another scene.
- **0169:** `[version]` line in every log, with Wine's version. **0170:** no update question or check without curl, and
  Settings > Game files says why. **0171:** "1 of 6 DLC packs"; pack folders without `romfs` aren't counted. Checked by
  onerag90 on the RX 9070 PC; 0170's message not seen under Proton.
- 0172: these notes; 0173: the download buttons under Proton.

## Session 17 (2026-12-15 / 16): #63, #52 merged, 0.2.13 released, #67 tested on AMD
- **#40 closed** by kajerwhom as superseded: the 40 fps option is now #67; above-60 work continues in draft #59.
- **#63 (shutdown race) squash-merged as b1522e96.** kajerwhom: 40 exits with validation on the RTX 3080 (play, and
  after Alt+Tab + F11), all clean on both the PR and its parent; the warning didn't reproduce, so the fix is
  implemented, not validated. CHANGELOG reworded by the author to "handled more safely".
- **#52 (Mesa RADV first-battle crash, #48) squash-merged as 249ab52c.** Reviewed against `device.c`: RADV only,
  pipeline libraries off only, EDS3 extension added once and the colour write mask feature chained once (nothing else
  enables EDS3; the XeSS retry path reuses the chain). The renderer never uses the feature: enabling it makes Mesa
  26.3.1 set up its epilog cache. Applies on any RADV version, and under Proton too (RADV detection covers the Deck).
  Author's before/after on CachyOS RX 9070 XT, Mesa 26.3.1, is the affected setup. Logs
  `[vk] RADV: colour write mask feature on (#48 workaround)` when on; absent with AMD's own driver.
- **#67 (40 FPS output option, kajerwhom):** reviewed; the default 60 path is unchanged (window shots and
  `LARECOMP_MENU_AT` moved to helpers, same logic), off by default, hidden on macOS, no other users of the old
  `g_settings.frame_rate`. 40 shows 2 of every 3 frames (gaps alternate ~17 / 33 ms) and the game still renders 60,
  so it saves little work. onerag90's RX 9070 run: 60 unchanged before and after; 40 held 39.8-40.4 with FSR 4, FSR 3
  and FSR 1; full rate while the F1 menu is open (by design); clean restart and exit. Not checked: 40 remembered after
  a restart. Asked the author what players gain and for help text in players' words; not merged yet.
- **0.2.13 (2026-12-16, 4aa87c61, tag v0.2.13):** #62 (Proton), #65 (es-419 / fr-CA), #63, #52,
  and on Linux #56 and #55. Release notes: Proton tested in a VM only, reports wanted on #50; the slower-development
  line stays; known issues: the missing battle-effect layer, Deck under Proton untested.
- **Store listing:** RecompLauncher store text and an original icon (three banners, no game artwork) drafted.
- **Start here next session:** replies with the release link on #50 / #62 (middle_pickup, lenkotarski, CikaZ87),
  #48, #64 (BloodyYisus), #60; close each once the reporter confirms. Then #67 (kajerwhom's answer), #57 (rebase),
  #34 (rework), #58, #59, #61.
- Patch numbering continues at 0169 (0167: release 0.2.13; 0168: these notes).

## Session 16, later (2026-12-12): #56, #62, #55 merged; #34 narrowed
- **Server outage:** git.onerag90.de returned 502 for a while: the server's disk was full of nightly backups. Fixed on
  the server (backup retention, log size limits); nothing in the repo was affected.
- **#56 (Sharp menus and text on Linux) squash-merged as 29652469.** Rebased by the author, with the Linux overlay line
  cleared (a6aef62). MakaiHanta: sharp text worked with FSR 1 and FSR 3 in their test AppImage. The toggle's help text
  names no temporal upscaler, so it reads right on Linux.
- **#62 (direct Clang under Wine / Proton, #50) squash-merged as 29df95bd.** b9d22e7 matches what `zig cc -###` adds:
  `-DNDEBUG`, `-O2` for the targets' `-O1`, frame pointers. End to end: the Windows 0.2.12 app set up from scratch
  under GE-Proton 11-17 (Fedora VM, software Vulkan), picked direct Clang, built and reached the title screen. The
  log says `[gamebuild] ... clang (direct)` on that path; `make test-gamebuild-zig` covers the choice and the flags.
  middle_pickup offered a Steam Deck test: the next release's link goes on #62 and #50.
- **#55 (hide unavailable upscalers on Linux) squash-merged as a423e596.** The author rebased it after #56 with the
  `menu.mm` fix (the `#endif` now ends before Sharp menus and text, which stays on Linux). Linux lists Bilinear,
  Integer Scaling and FSR 1; Upscaler quality is Windows-only; a temporal upscaler saved earlier shows and runs as FSR 1.
  Windows unchanged. Merged without MakaiHanta's Linux test: it only removes options that never worked there. Its
  CHANGELOG line isn't wrapped: fix when dating the release.
- **Checked after the three merges** (RX 9070): build, `make test-gamebuild-zig` passed, monastery; Video settings
  unchanged on Windows.
- **#34 (WIP, FSR 3 / 4 on Linux) narrowed, as the author proposed:** FSR 4 only, through the bridge, active only with
  FSR 4 selected; FSR 3 comes natively from AMD's MIT sources in #57. Licence: the FidelityFX SDK v2.4.0 licence lists
  `amd_fidelityfx_loader_vk.dll` and `amd_fidelityfx_upscaler_vk.dll` under its MIT part, which settles the DLLs. Still
  asked: the Windows-touching parts in their own PR, the bridge pinned to a commit with a hash after ffx-vk-linux #1,
  hashes re-checked on load, a retry after a transient failure, credits, the bridge's licence in the description.
  Stays out of the official AppImage.
- **#57 (draft, native FSR 3.1.6 on Linux):** waited on #55; the author rebases next. Its RADV runs used
  `LARECOMP_VK_GPL=1` to dodge #48's crash, which #52 addresses.
- **#52 (RADV first-battle crash, #48):** rebased, merges cleanly, not reviewed in full. On automatically on RADV with
  pipeline libraries off (a new default there); MakaiHanta's crash was confirmed fixed only with `LARECOMP_VK_GPL=1`,
  not with this PR. Needs a check on affected hardware (MakaiHanta is pausing FE3H: on their Deck the recomp runs about
  half as fast as the emulator).
- **No change:** #63 now conflicts (CHANGELOG), still waiting for kajerwhom's NVIDIA run; #58 conflicts; #64 waits for
  BloodyYisus.
- **Start here next session:** replies on #63 (kajerwhom, rebase), #57 (rebase), #34 (rework), #64, #58. Review #52
  and find a RADV tester. Then 0.2.13 for the Proton fix (#62), with the Deck test from middle_pickup.
- Patch numbering continues at 0167 (0166: these notes).

## Session 16 (2026-12-11): #65 merged; #63, #62, #56 reviewed
- **After the 0.2.12 replies:** onerag90 closed #41 and #49 with the release link (#41's "25-75%" question / camera shake
  left unanswered: reopen if loveandpiece36 comes back). #21: EndTimeWarrior asked about grass and which characters;
  answered that 0.2.12's #38 is mesh detail only (Monastery, off by default), not pop-in (kajerwhom's NPC retention,
  no PR yet), and the grass is still prototypes. #60: answered, pointed to #62 for Proton.
- **#63 (MilqueAndToast): shutdown race.** `quick_exit_handler` takes the backend lock (`vk_backend_stop`: blocks new
  entries, waits up to 2 s; recursive mutex, a per-thread depth so the owner gets it at once) before
  `vkDeviceWaitIdle` and the pipeline-cache save, and keeps it until `plat_terminate`. Busy after 2 s: skips both.
  The only `vkQueueSubmit2` (`exec.c`) and `vkQueuePresentKHR` (`device.c`) are under that lock. Author: 10 clean
  closes with validation on a 9070 XT (and one stock repro on AMD). onerag90: exit test on the RX 9070
  (`LARECOMP_VK_TRACE=1`, Alt+F4 in play and at the start screen). Waiting for kajerwhom's NVIDIA validation run.
- **#65 (MilqueAndToast, for #64): squash-merged as 76020934.** Spanish (Latin America) `es-419` and French (Canada)
  `fr-CA`; existing `es` / `fr` labelled Spain / France. Safe for saved settings: the ini stores the code. Both codes
  were already in `hid_set.c`'s list; the game reads its US-region text (`USes`, `USfr`) for them, as on the console.
  Linux Auto now maps Latin American Spanish locales (`es_MX`, `es_US`, ...) to `es-419` and `fr_CA` to `fr-CA`.
  Later, if reported: the Mods tab's US / EU text hint exists for English only. #64 open until BloodyYisus confirms
  MilqueAndToast's test build.
- **#62 (MilqueAndToast, #50): `zig clang` directly under Wine / Proton.** Wine detected by `wine_get_version` in
  ntdll; needs the slim release's runtime and two header folders, else `zig cc` as before; `LARECOMP_ZIG_DIRECT=1/0`
  forces it on / off. Native Windows unchanged. A forced Windows build reached the title screen (v3; v2 spot
  checks). Asked: rebase, a player-worded CHANGELOG line, and a `zig cc -###` comparison (whether `zig cc` itself
  adds `-DNDEBUG`, which the direct path sets). Merge after his end-to-end run under Proton.
- **#56 (MilqueAndToast): Sharp menus and text on Linux.** Drops the Windows-only guards; temporal parts stay
  Windows-only; with the option off Linux runs Windows' off path. Tested on CachyOS RADV 9070 XT (FSR 1, Prologue)
  and llvmpipe. Opt-in, so merge after a rebase (CHANGELOG); nit: the Linux overlay line isn't cleared with a
  temporal upscaler selected. Whichever of #55 / #56 lands second needs a one-line `menu.mm` fix.
- **Merge conflicts:** most are the CHANGELOG's Unreleased spot. Forgejo has no web conflict editor. Options looked
  at: a rebase by the author (current practice), resolving locally (push to the PR branch if maintainer edits are
  allowed, or squash locally and close the PR), changelog lines in the PR description instead, or
  `CHANGELOG.md merge=union`. onerag90 keeps the current practice for now.
- **Start here next session:** replies on #63 (kajerwhom), #62 (Proton run, rebase), #56 (rebase), #64
  (BloodyYisus), #58 (rebase). Merge #56 and #63 when ready.
- Patch numbering continues at 0166 (0165: these notes).

## Session 15 (2026-12-10): #37 merged, 0.2.12 released
- **Repo access in sessions:** WebFetch (robots.txt) and the workspace shell (proxy) can't reach git.onerag90.de.
  The built-in browser works: open the repo with `preview_start`, then `fetch('/api/v1/...')` from the page
  (issues, comments, PRs, commits, `compare/v0.2.11...fe3h`, raw files via `/raw/branch/fe3h/<path>`).
- **#43 closed** after kajerwhom's RTX 3080 test 2 (driver table). Switches stay off; no next step planned.
- **#37 (borderless fullscreen, MilqueAndToast) squash-merged as a89ae2c3.** kajerwhom tested f2d56e25 on the RTX
  3080; the PR head f5f0c76c is the same change rebased (same 11 files, identical +/- lines). His validation run
  flagged a shutdown race on NVIDIA, so onerag90 compared stock `fe3h` and #37 on the RX 9070 with
  `LARECOMP_VK_VALIDATION=1` (fullscreen, monastery, 1280x720 then Automatic, Alt+F4): no shutdown warning in either,
  the same other warnings (our 3.2 GB heap allocation over the 2 GB limit; AMD's FSR 4 shaders), both `window closed`.
  Stock went `exclusive 1280x720` with a 2,045 ms frame; #37 stayed `borderless 2560x1440` (265 ms max). The low,
  choppy frame rate in both runs was the validation layer (25-45 fps at 50-65k draws per 2 s, 60 fps at a few
  thousand). The validation log keeps only the first 500 warnings (`device.c`): keep such runs short.
- **#41 / #42:** loveandpiece36 had already confirmed DLAA fixed on their RTX 4090 (on #42, d3d57b94 build); the
  session's holding comment on #41 wrongly asked for that again (onerag90 to edit it). Still open on #41: the "25-75%"
  case (camera shake / fixed spatial scale, which #42 left open).
- **#61 (MilqueAndToast, draft): Native dynamic resolution toggle.** Left alone until it leaves draft: waits on #56
  for Linux Sharp menus, needs a rebase after #37 (`exec.c`, `menu.mm`), not tested on NVIDIA or the other temporal
  upscalers. On by default as written, and while off it reports a fixed 1 ms GPU counter step to the game: decide the
  default when it comes out of draft.
- **#60 (AppImage in releases?):** answered: no promise; Linux is undecided between the Proton route (#50) and a
  community build. The test AppImage on #54 not pointed to.
- **Queue clean-up:** #27 (merged PR, 0.2.9) and #2 (closed 2026-11-26) dropped; they'd been copied forward since
  session 09. #27's Deck check came in on #54 (MakaiHanta: sound fine in Game Mode; broken in desktop mode, a separate
  problem). The Linux `extracted` developer-setup item is implemented by 0157 / 0158 (`paths.c`, `linux.c`: with
  `$APPIMAGE` set, always `~/.local/share/fe3hrecomp`); waiting for a Linux test on #48. 236be602 ("barrier inside a
  branch at 3e8") parked with the rest of the big-shader work: it only matters with the switches on.
- **0163: 0.2.12 (2026-12-10, a14ea9b9, tag v0.2.12):** #37, #38 (game code rebuilt once after updating), #42, #46's
  Get AMD FSR row, #51 / #53 (#49), 0156 (#50's message), 0157 / 0158 (#48). Smoke-tested from the zip in
  `D:\fe3h-test`. Release notes keep the slower-development line; known issues add Wine / Proton (#50).
- **After the release:** replies with the link on #49, #21 and #48; close each once the reporter confirms (playbook).
- **Waiting on contributors:** #58's rebase and Debug-tab layout (kajerwhom); #59 (WIP frame-rate caps; a player asked
  him about shader precompilation, unanswered); the separate 40 fps PR; #20 (MilqueAndToast this weekend, Snake to test
  at 3440x1440); #50's full Proton setup (MilqueAndToast); MakaiHanta on the Linux PRs (#52, #55-#57); #54's FSR 3
  ghosting (kajerwhom is cataloguing motion vectors, weeks).
- **Start here next session:** check the repo for replies (#58, #50, #41's 25-75%, the release replies). Then: #58 once
  rebased; #61 if it leaves draft.
- Patch numbering continues at 0165 (0164: these notes).

## Session 14, later (2026-12-08 / 09): fixes and merges, #58 tested
- **Pushed:** 0156 (58c64ee8, #50: the start screen says why the game code didn't build: disk full, the compiler's
  cache, or other), 0157 (3ce636a5, #48: the AppImage ignores an `extracted/` folder where it's started and always
  uses `~/.local/share/fe3hrecomp`), 0158 (41df7431, the same for its log file; found by MilqueAndToast), 0159
  (c156ec17, a contributor credited by handle only), 0160 (18c37d26, #38's CHANGELOG line).
- **Squash-merged:** #42 (c042c79e, Native AA: smooth battle-map tile borders), #46 (0fae2fa8, Get AMD FSR row with
  FSR 1 selected, safer add-on install, FSR fetch script), #51 (8a43ead9, start screen and F1 menu follow the A/B
  bindings), #38 (0b6a8fee, Monastery NPC mesh detail; kajerwhom), #53 (3dc6e530, the on-screen keyboard follows the
  A/B bindings). #51 and #53 are the fix for #49.
- **#38, Monastery NPC mesh detail (Windows, Settings > Video, off by default):** keeps Monastery characters on their
  most detailed model at a distance. Its game-code patches go only into main with build id `89048449...` (1.2.0) and
  only when every word matches. Tested on the RX 9070: works. It applies only after quitting and restarting; wanted
  later: applying it without a restart (to ask kajerwhom).
- **#58, Debug part 1 (kajerwhom):** a Debug tab in the F1 menu: a simple / detailed overlay, F8 hitch reports
  (`.txt` + `.json` in `debug-reports` in the data folder, never overwritten), automatic hitch capture (35 ms
  threshold), Shift+F8 hides the overlay. Off by default; off, every hook is one atomic check. Tested by onerag90 on the
  RX 9070 (PR head e59d4c1c, 2026-12-09): `make test-debug` passes, no change with Debug off, both overlays work, 7
  report pairs (2 by F8, 5 automatic), 16.7-17.1 ms average frames; the biggest hitches (133 / 140 ms) fell during
  pipeline builds. Reports hold timings, settings and build ids only (checked every field). Asked: a rebase, and the
  Debug tab's list using the panel's full height (four rows visible at 1440p). Optional: the overwrite counts are
  session totals shown under "Dropped-data counters"; Shift+F8 is taken even with Debug off; the CHANGELOG line's
  wrap. #39 to become the Windows follow-up (PresentMon / PDH / NVML / HWiNFO) or be closed. After the rebase: check
  what changed against e59d4c1c; a quick look at the Debug tab is enough if only the rebase and the layout changed.
- **#50 (game code won't build, two Steam Deck reports, via Quiver Launcher and RecompLauncher):** the bundled Zig
  0.17.0 fails under Wine / Proton with `manifest_create Unexpected` (WineHQ bug 59935). MilqueAndToast is testing
  Clang against Zig under Proton.
- **#48 (Mesa RADV, freeze at the first battle):** workaround PR #52 (WIP); `LARECOMP_VK_GPL=1` helped. MakaiHanta to
  test the Linux PRs (#52, #55, #56, #57; a test AppImage on #54).
- **Linux builds:** costly to maintain. Undecided: make the Proton path work first (#50), or a community Linux build
  that MilqueAndToast looks after.
- **kajerwhom is active again** (#58, #59, his #38 rework). Waiting on him: #37's NVIDIA check, #43's test 2 on an
  RTX 3080, #58's rebase, #59 (WIP frame-rate caps / game clock), the separate 40 fps PR.
- **Close with the next release's link:** #49, and #50 once fixed.
- **Later:** the update check under Wine (no `curl.exe`); #44 if RecompLauncher supports Forgejo releases.
- **Start here next session:** check the repo for replies first (#58's rebase, MakaiHanta's Linux tests, MilqueAndToast's
  Proton test for #50, kajerwhom on #37 / #43 / #59). Then, from our own queue: 236be602 ("barrier inside a branch
  at 3e8", left over from Batch B), or session 12's leftovers (old issues to answer or close: #27, #2, #20 / #21).
- Patch numbering continues at 0163 (0161 and 0162: these notes).

## Session 14 (2026-12-06 to 08): Batch B tested, exefs data patches, 0.2.11
- **#43, AMD (MilqueAndToast, RX 9070 XT, 26.11.2, `2be36d50`):** defaults: no difference from 0.2.10 in the matched
  battle actions (effects not compared one by one), ~6.5 GB both. Switches: no freeze in five runs, commit at most
  7.3 GB of 32 GB, no light patches on the second launch, 24 compute pipelines prebuilt, no new compute builds. A
  longer battle met two big shaders not seen in a battle before: 48340528 (10,774 after copying) and 02e56dfc
  (17,905; 28,816 after copying), AMD builds 24-60 s. Hitches of 240-280 ms fell in frames with new ordinary shader
  translations, not big compute builds (a guess from the frame lines). Black terrain tiles and units appearing after
  their rings on a cold start: the usual first-run behaviour, also on 0.2.10 (onerag90). Logs and videos on #43.
- **#43, NVIDIA (onerag90's RTX 3050 Ti laptop, 621.01; kajerwhom didn't answer):** defaults: 60 fps, commit flat at
  ~5.7 GB, big shaders skipped as they should be. Switches: see the NVIDIA 621.01 row in the driver table. Light
  patches: none on the second launch; shaders that finished building came back from the prewarm in 0.0-0.1 s.
- **Decided:** the Batch B defaults (0139, 0141, 0147, 0149's past-the-end fix) shipped in 0.2.11. The big-shader
  switches stay off; building them as a group before any runs isn't workable on NVIDIA as they are (minutes, 10+ GB).
  Next to try (guesses): one big build at a time (caps the peak, not the time); less copying for 02e56dfc
  (`LARECOMP_SCF_DUP` grows it from 17,905 to 28,816); why the second variant of each big shader builds 10-20x slower
  on NVIDIA.
- **0153, exefs data patches (#47):** see Mods above. Tested: unit tests (`make test-mods`: IPS / IPS32, runs, the
  header, section edges, cut files, names, load order, exefs-only mods); a test mod on the RX 9070 (16 zero bytes in
  main's .bss: applied; a file for another build id: skipped; the Mods tab switches on an exefs-only mod); da4vidpl:
  the Polish translation's patch loaded and he's satisfied (no explicit word yet that the accented letters are fixed).
  Independent review: fixed the Mods tab refusing exefs-only mods, `set_root` changing the romfs stack's paths, the
  exefs folder's parent for odd paths, a log line at the 256-file cap, a clean end without an end mark (as Atmosphere).
- **0154: 0.2.11 (2026-12-08):** 0153, Batch A (0123-0130), Batch B's defaults, the 0147 line, #33 (buffer textures)
  and #35 (AppImage without AVX2; both merged after the v0.2.10 tag). Release notes keep the slower-development line.
  Close #47 with the release link.
- **#44 RecompLauncher (asked for a `recomplauncher.json` in releases):** a launcher that runs the project's own
  setup on the player's files (`prepare`), checks a Switch dump by build id (`nup_build_id`, no keys), edits TOML /
  INI / JSON settings, backs up saves. It installs, updates and lists from GitHub releases only. Asked its developers
  (contact form, 2026-12-07) whether they'd support Forgejo releases. If yes: the JSON file in each release, and no
  update check when `RECOMPLAUNCHER=1` (their rule). Their guide was read as reference only.
- **New PRs:** #46 (MilqueAndToast: #34's Windows parts, Get AMD FSR row, shared installer, MSYS2 fetch script; AMD
  retested; the full DLSS install not tested); #42 (Native AA keeps ground indicators until temporal reconstruction:
  the dotted yellow tile edge of #41 in DLAA / FSR Native AA / XeSS AA; on by default there; AMD only, DLAA needs
  NVIDIA). #37 rebased with its CHANGELOG line, AMD retested, still waiting for NVIDIA. #34: MilqueAndToast says the
  two FSR DLLs are MIT; the Linux loader question stays open.
- **Waiting on contributors:** kajerwhom (NVIDIA; #37, #42 DLAA, #46 DLSS install, reworks of #38 / #39 / #40) has
  been quiet since 2026-12-05. Don't pile on more test requests until he answers.
- **Queue:** 236be602 ("barrier inside a branch at 3e8"); session 12's leftovers (issues 0.2.10 / 0.2.11 answer, #27,
  #2, the Linux `extracted` detection, #20 / #21); reviews of #46 and #42.
- Patch numbering continues at 0156 (0155: these notes).

## Session 13, end (2026-12-06): Batch B out for testing
- **Pushed:** 0122-0151 on `fe3h`. Test-request issue for the contributors posted (AMD: MilqueAndToast, NVIDIA:
  kajerwhom): test 1 without switches (0139 / 0141 / 0147 / 0149's past-the-end fix change every player's default),
  test 2 with `LARECOMP_SCF_BAR=1 LARECOMP_SCF_BRX=1 LARECOMP_SCF_DUP=1 LARECOMP_VK_BIG_CS=1` (memory, freezes,
  patches on a second launch, effects that look new).
- **Waiting on:** those results. If the big shaders still freeze NVIDIA / weaker PCs when structured, the default
  plan for them changes; otherwise next is building them as a group before any of them runs.
- **Next release:** Batch A (0123-0130) and, once tested, the default parts of Batch B; release notes need a line for
  0147 (big shaders were prebuilt and used after one `LARECOMP_VK_BIG_CS=1` session).
- **Queue after that:** 236be602 ("barrier inside a branch at 3e8"); session 12's leftovers (closing issues 0.2.10
  answers, #27, #2, the Linux `extracted` detection, #20 / #21); #38 once reworked, #37 after kajerwhom's NVIDIA test;
  #34 / #39 / #40 when reworked.
- **How the patches were found, for next time:** a test run reusing translations from an earlier run (same switch
  settings, so the same cache keys) can carry over prebuilt shaders that run without their switch; when a result
  only shows in some runs, compare which runs translated fresh and which loaded from the caches.
- Patch numbering continues at 0153 (0152: these notes).

## Session 13, later (2026-12-05 / 06): Batch B, the battle-effect compute shaders
Implemented; validated on the RX 9070 only (onerag90's PC), not accepted. The structuring steps are test switches, off
by default; 0139, 0141, 0147 and 0149's past-the-end fix change every player's default and need the contributors'
AMD + NVIDIA test before a release (the test-request issue).
- **Jump tables (0139-0142):** `brx_table_offset` searches 256 instructions back (was 32), a table ends at the next
  BRX's table; `LARECOMP_BRX_TABLES=0` = old. Programs over 64 KB count as known (0141). Compute local memory is
  sized when every LDL / STL address is immediate (`LARECOMP_CS_LMEM=0` = 1 KB as before; in the cache key).
  `LARECOMP_BRX_LOG=1` logs each table (entries, why it ended; with a warm cache add `LARECOMP_VK_NO_XLAT_CACHE=1`).
  `make test-translate-flow` runs branchy programs on the CPU in every mode (credit: circerio). Every big shader's
  tables are found now (6,574: 188 labels; 8,981: 215; 10,084: 3,246; 17,905: 1,704), but as a switch loop they
  still don't build in reasonable time (8,981: 106.6 s, +4.8 GB; the rest unfinished after 5.5 min, commit 19.5 GB).
  The 4,000-instruction skip stays; structuring is the lever.
- **What blocked the structurer (0142, kinds counted):** every refused battle compute shader has a BAR; five have
  nothing else. Then BRX, then "flow stacks differ" (code reached with different stack contents).
- **0143 `LARECOMP_SCF_BAR=1`:** a BAR is `barrier()` where the lanes are together (not predicated, no SSY pending;
  PBK / PCNT loops allowed). Battle and lighting looked normal. 0148 notes where barriers are (none of the battle
  shaders has one in a loop or a subroutine); 0146 notes a BAR after a BRX with no SSY (none found).
- **0144 `LARECOMP_SCF_BRX=1`:** each BRX whose table was read becomes a chain of tests on its target (`brx_t == pc`);
  no match ends the shader, as the switch loop's default. 0145: `LARECOMP_SCF_BRX=<hash>[,<hash>...]` limits it to
  listed shaders. Build times on the RX 9070: 3,760 instructions 76-100 s -> 1.4-3.2 s; 8,630 -> 2.5 s.
- **0149 `LARECOMP_SCF_DUP=1` (+ 0150, review fixes):** the branch graph's nodes are (instruction, stack contents)
  pairs; code reached with different contents (subroutines called from several places) is copied, at most 4 copies
  per instruction. Switch off: identical output (old-vs-new fuzz, 240,000 random programs). 10,084 (a856cf48, 5,827
  instructions copied) built in 2.1 s, 11,555 (324a846c, 6,346 copied) in 2.7 s; later second builds 17.8 / 21 s.
  Commit 6.6 GB and flat with every big shader running (only a minute logged). Also fixed (default path): a jump
  past the program's end indexed past the per-instruction arrays.
- **The bright light patches (solved):** with the switches and `LARECOMP_VK_BIG_CS=1`, yellow / blue light patches
  appeared on the map and in attack animations after an attack and stayed. Cause: the 8,630-instruction shader
  (10d9e7229fd3e611, shares its [scf] hash with the 3,971 one) ran while its partners (10,084 / 11,555) were still
  skipped or building, and its lights were never cleared. With all of them prebuilt, no patches; with them building,
  patches for a few seconds. Ruled out on the way: local memory sizing (`LARECOMP_CS_LMEM=0` still patched), barrier
  placement, the six other BRX shaders (lists D / E / F clean).
- **0147 (default): compute prewarm skipped the size check.** A session with `LARECOMP_VK_BIG_CS=1` recorded the big
  shaders in `cache/warm_cs.bin`; later sessions built and used them with the switch off (`warm_cs_find` handed them
  out before `compute_program`'s check). Now they're left out unless the switch is on. Probably in 0.2.10 too: a
  line for the release notes.
- **Before any of it becomes a default:** the contributors' test (AMD + NVIDIA; the NVIDIA laptop and the Deck froze
  on these shaders before); the big shaders built as a group before any of them runs (otherwise a fresh install's
  first battle shows the patches); 236be602 ("barrier inside a branch at 3e8") still keeps the switch loop;
  48340528 (11,513) not met in a battle yet; a longer memory check.
- 0151: these notes.

## Session 13 (2026-12-05): PR queue reviewed, testing moves to contributors
- **Decided: testing comes with the PR, not from the family's PCs.** Opt-in changes: merged on review plus the
  author's own test. Changes every player gets by default: AMD and NVIDIA, covered by the contributors testing each
  other's PRs (MilqueAndToast: RX 9070 XT; kajerwhom: RTX 3080, Ryzen 7 5800X3D) or by a test build. Linux-only:
  code review only (community-maintained). Maintainer: the release smoke test only. Written into CONTRIBUTING.md
  ("Pull requests and testing") and the PR template (0122). Gaps this leaves: older AMD, Intel, laptops; they come in
  as player reports, and a regression is reverted first.
- **Merged (merge commits, not squash: #34 contains #33's commit):** #33 (buffer textures, NVN target 10, get no
  attachment usage; clears VUID 00964 on the 32768-wide Prologue image), #35 (the Linux AppImage picks v2 or v3 game
  code; on Windows `select_game_cpu` only moved to `x86_v2.h`, unchanged). Build check passed.
- **Sent back, comments posted:**
  - #38 Monastery NPC mesh detail (kajerwhom): off by default, Windows only, gated on the 1.2.0 build id;
    `tools/patches.py` is in GAMELIB_SRCS, so players' game code rebuilds by itself. Asked: add to `PATCHES` instead
    of replacing it; FPS on vs off in a crowded Monastery (about 12 `ReadProcessMemory` calls per LOD check); the
    credit name (the handle only); rebase. Covers the mesh part of #21.
  - #37 borderless fullscreen (MilqueAndToast): reaches every Windows player (surface capabilities 2, exclusive
    fullscreen disallowed on every swapchain, Automatic included). Asked kajerwhom for an RTX 3080 test; a CHANGELOG
    line (it undoes 0.2.10's display-mode switch for fixed fullscreen sizes); rebase.
  - #34 Linux FSR3/4 (MilqueAndToast): stays a draft until ffx-vk-linux PR #1 is merged and pinned. Asked to split the
    Windows-touching parts (`addons.c`, the Get AMD FSR rows in `menu.mm`, `tools/fetch_ffx_sdk.sh`) for a Windows
    retest; load the bridge only when FSR is selected; re-check hashes at load; retry after a transient failure;
    credits. Open: whether AMD's licence allows its DLLs to run on Linux through a loader; out of the official
    AppImage until that's clear.
  - #39 debug overlay and hitch capture (kajerwhom; +9,851, two thirds vendored PresentMon, MIT): asked to split it
    (overlay + F8 report / Windows telemetry). The ETW session is stopped only by `atexit`, so a crash leaves it
    running until reboot; `debug_presentmon` is saved; reports go to a relative `build/`; the Makefile adds PresentMon
    on every platform; THIRD-PARTY-NOTICES, `Debug.cpp`, `nvmlShutdown`, tests; rebase.
  - #40 frame-rate modes (kajerwhom): **decided: split off the 40 fps option** (display only, no `tools/patches.py`,
    the default 60 path untouched). **90 / 120 / Unlimited stay parked** as his draft; he has a test list (30 and 60
    unchanged; an hour or more at 120 and Unlimited against 60: battles, EXP, ranks, combat arts, gambits, Divine
    Pulse, cutscene sync, Monastery activities, supports, menus, camera; dips below 60; another GPU vendor; logs and
    clips). Its generator patches must fall back instead of `assert`. Conflicts: #37 (`vk_present_draw`), #38
    (`PATCHES`).
- **Next merges:** #38 once fixed, #37 after the NVIDIA test; the others when reworked.
- **Upstream LAS sweep (done):** 579fdad (the 2026-11-13 fetch) .. 68fae10: 747 commits without merges, about 540
  in shared code, sorted by two helper reviews (renderer / the rest) and checked against our code. The sorted list:
  `C:\fe3h\upstream-sweep-2026-12\upstream-sweep-2026-12.md` (outside the repo). Don't copy upstream's `licenses/`
  or `tools/notices.py` wholesale: its new GPL / LGPL texts belong to the randomizer's seed generator.
- **Batch A (0123-0130), validated on the RX 9070 with the XInput pad; no game-code or shader rebuild:**
  - 0123: setup never writes through a link to the player's game files (O_EXCL; upstream ffabf28). Error path by
    review only (a file held open is hard to set up).
  - 0124 / 0125: menus: the F1 menu's left stick steps the cursor like the D-pad (it scrolled the list), one direction
    at a time, slower repeat (0.4 s, then 8 a second), everything released when the menu opens / closes and when a
    rebind starts / ends; the game re-reads the pad after the menu (upstream 619deb9, 2f33c27, 99831c7;
    `runtime/ui/pad_nav.h`). All menu tests good.
  - 0126 / 0127: the FFmpeg LGPL check greps the DLL / .so (the .pc never matched); fetch_zig downloads to `.part`.
  - 0128: `LARECOMP_VK_PIPELINE_CACHE=0` (empty driver cache), `LARECOMP_VK_SHADER_STATS=1` (driver statistics per
    pipeline, uncached), the refused program id logged. Both switches in `docs/BUILD-windows.md`.
  - 0129: log probes for NVN's copy mirror flag (never seen) and SetDepthClamp.
  - 0130: the generator starts with user shadow stacks off too, falling back to CFG off alone (upstream b8d35b2,
    without its gen.py lines: they'd change the game-code id). Implemented, not validated (upstream saw the crash on
    Windows on ARM only).
  - Independent review: fixed stale stick axes after the menu closed and a release race (the reset now happens on the
    event thread), `input_pad_poll` in the event loop too, the FFmpeg check failing open when no library is found.
- **Depth clamp:** FE3H calls SetDepthClamp(1) once, at the title, and never changes it (0131 logs changes).
  `LARECOMP_DEPTH_CLAMP=1` (0132) turns clamping on for the game's pipelines: no visible difference in the monastery
  courtyard (shadows compared side by side). Kept as a test switch, off by default; for a report of cut shadows or
  geometry cut open near the camera.
- **Buffer textures:** `LARECOMP_BUFTEX_LOG=1` (0133, start line 0134) found nothing read a buffer texture other than
  through bfetch (monastery + battle). The "over the GPU's limits" / "type mismatch ... target 10" lines came from an
  unused stand-in image, no longer made (0135). The `8x8x1 target 1` mismatch lines remain (a small 2D texture bound
  where a shader wants 1D / cube, most likely the game's placeholder; not looked into).
- **Battle-effect shaders, correction:** the two 3,971-instruction compute shaders took 76 s and 100 s each to build
  the first time on the RX 9070 (2026-12-05, commit +0.9-1.1 GB each), then came from the cache at once the next
  session (`large shader built in 0.0 s`). Expensive once per driver cache, not every session. The 6,500-17,900
  instruction ones are still skipped everywhere: the target of Batch B.
- **Testing in the build environment:** give MSYS2 commands with the switches
  (`LARECOMP_X=1 ./build/fe3hrecomp.exe > run-x.log 2>&1`), not batch files (they fail with DLL errors outside MSYS2).
  Batch files are for testers with a release zip. Every test switch logs a line when it's on.
- **Next:** Batch B (translator: BRX table reader c77520a / 1028efb, compute local memory 3aa1c02, then BRX inside
  our structurer for the battle-effect shaders; one shader rebuild; contributors test); Batch A goes out with the next
  release. Still open from session 12: closing issues 0.2.10 answers; #27, #2, the Linux `extracted` detection,
  #20 / #21; pipeline libraries (test only).
- Patch numbering continues at 0138 (0136 / 0137: these notes).

## Session 12, end (2026-12-05): 0.2.10 released, open queue
- **Decided (session 12): pipeline libraries stay a hidden test switch** (option 3 of three: per-driver defaults, a
  `VK_EXT_shader_object` path, or keep as is). Kept on the default path: the prewarm, 0105 (BRX programs cached and
  prewarmed) and 0106 (no wait for large compute shaders). Maybe revisited later; not before the open PRs.
- **0.2.10 released 2026-12-05** (tag `v0.2.10`, release page with notes, zip and `.sha256`): Output resolution (#31),
  Anisotropic Filtering and mip bias (#32), Sharp menus for FSR 1 / Bilinear / Integer Scaling (#29), all by
  MilqueAndToast; smoother repeat battles (0105 / 0106); one shader rebuild after updating (0105 and 0119 / 0120
  change TRANSLATOR_ID together, so once); upstream `ed211a7` (0120); musl's FMA in `licenses/README.txt` (1634e91,
  closes the licence item in "Open after 0.2.9"); the `[pace]` removal (0087); `[fp16snap]` names every shader (0119).
  Release notes in the usual format (`C:\fe3h\release-notes\release-notes-0.2.10.md`); the slow-development line
  kept. Prepare Shaders and pipeline libraries not mentioned.
- **Before a release, check merges:** `git --no-pager log --oneline vX.Y.Z..HEAD` against the CHANGELOG (found the
  licences commit missing this time).
- **Folders cleaned (2026-12-05):** patches 0083-0121 archived to `C:\fe3h\patches-archive\2026-12`, the first
  sessions' `fe3h-patches` to `patches-archive\early`; old logs, cache copies, `hang-stacks.txt`, the 0.2.9-test1 zip
  and the 2026-11-13 upstream sweep deleted. Kept: `test-gpl.bat` (project folder), `ref/totk-pc-recomp`,
  `make-update-test.sh`. Patch numbering continues at 0122.
- **Open after 0.2.10:**
  - The open PRs on the repo: reviewed in session 13.
  - A fresh upstream LAS sweep (the last one was 2026-11-13).
  - Issues that 0.2.10 answers: close them with the release link.
  - From "Open after 0.2.9", still open unless the PR queue says otherwise: #27 on the Steam Deck (waiting for
    reports), #2 on the GT 1030, the Linux `extracted` developer-setup detection, #20 / #21 (waiting on reporters).
  - Pipeline libraries (test only): `LARECOMP_VK_GPL=2` on the RX 9070 for the title-card freeze; the cross-mode
    hang; per-driver defaults or `VK_EXT_shader_object` if it's picked up again.
  - The battle-effect layer: the 3,971-instruction compute shader rebuilds 10+ s every session on the RX 9070 (from the
    cache at once on NVIDIA and the 6800 XT); the largest ones are still skipped on every GPU.

## Session 11 (2026-12-04): first-run shader stutter
- **TOTK PC Recomp studied** (private mirror, MIT; its translator Ryujinx 1.3.2, MIT): at install it finds every
  shader in the player's own RomFS, translates each one's default variant plus a shared list of variants players met
  (MacNativeGames, ~29,600 for TotK 1.4.3), and builds each vertex / fragment shader once as a pipeline library
  (VK_EXT_graphics_pipeline_library) only to fill the driver's disk cache; in play a new render state is a fast link,
  replaced by a full build in the background. Survives driver crashes during preparation (journal + skip list).
  **Decided:** no shared variant list for us (game-derived, like upstream LAS's file table we declined); our
  translation key is small (texture types come from the shader), so a default variant should cover most.
- **0089 (log only): where first-use build time goes.** Stats line per period (SPIR-V, modules, pipelines and how many
  took 10 ms+, compute, prewarm apart) and `[shader] totals` every 10 s. Cold run on the RX 9070 (our cache renamed,
  AMD's cache reset, monastery save + a battle, 193 s): translation 0.4 s, SPIR-V 2.6 s, modules 1.7 s, **353 graphics
  pipelines 34.9 s** (216 over 10 ms; 0.25-1.2 s each), compute 19.1 s (the 3,971-instruction shaders); waited 8.8 s,
  draws skipped: program 2,444, pipeline 6,783. Warm run: waited 0.8 s, ~325 skipped. **The driver's pipeline builds are
  the first-run stutter.** Earlier "cold" tests had AMD's own cache warm, which hid most of it.
- **0090 (log only): `[vk] pipeline libraries: ...` at startup.** RX 9070, RX 6800 XT, RTX 3050 Ti: pipeline libraries
  with fast linking and independent interpolation, shader objects, EDS3 blend / write mask: yes on all three.
- **0091: pipeline libraries behind `LARECOMP_VK_GPL=1` (=2: linked only, no full builds behind).** Per program a
  vertex (pre-rasterization, filled, single-sampled) and a fragment library; per state small vertex-input / colour-output
  libraries; linked on the drawing thread; recorded for the prewarm from a worker. Full builds as before for line mode,
  multisampled targets, per-sample fragment inputs, failures. Independent review: one real finding fixed (a failed
  background build was recorded, and the next prewarm would have left its draws skipped). Cold run (RX 9070, 156 s):
  pipeline skips 0, 338 links in 0.04 s total, but **the shader compile moved into the program build** (614 libraries
  33.3 s: AMD's driver compiles a library about as slowly as a pipeline): waited 5.8 s, program skips 8,455. Warm run:
  waited 0.3 s, 83 skipped. Seen: nothing wrong on screen; character parts missing during big stutters, as before
  (skipped draws).
- **Shaders in the game files (local analysis, details kept out of the repo):** found by the code / control markers
  set_shaders uses, plain in `romfs/DATA1.bin` (~1,900 code blocks, ~2,000 control sections) and the update's shader
  packages, zlib-compressed in DLC 1's archive and one terrain file; about 1,000 distinct. Each code block follows its
  control section; vertex and fragment shaders come in small groups (2 + 2 typical), so a precompile can pair within a
  group (spare combinations cost a little time; a wrong guess compiles in play as now).
- **0092: one library per shader**, shared by the programs using it (keyed by its SPIR-V; per-stage layouts with
  independent sets, the program layout too under the switch; programs with per-sample inputs keep full builds), the
  vertex and fragment libraries built in parallel in play (the fragment job at the head of the queue; one after the
  other in the prewarm). A failed library is retried once. Independent review: no correctness problems; fixed the
  queue position and the retry. "(N reused)" in the totals counts every program served by another's library, prewarm
  included. Cold run (RX 9070, AMD + our caches cleared, same route): 314 libraries 38.3 s (328 reused), waited 5.5 s,
  program skips 8,788 (0091: 614 libraries 33.3 s, 5.8 s, 8,455). The duplicates were already cheap through AMD's own
  cache, so play is not smoother: the cost is one compile per distinct shader (~0.1-1 s, ~300 on the route), which
  only preparing them before play removes. Warm run: waited 0.2 s, 79 skipped, 60 fps.
- **0093: `--prepare-shaders` (test, needs `LARECOMP_VK_GPL=1`).** Opens the Vulkan device with a hidden window, reads
  `extracted/romfs` and `extracted/dlc` (sound banks skipped), finds shaders by the code marker alone (as set_shaders:
  NVN header, then the shader program header's type and stage), de-duplicates them and pairs each fragment shader with
  the vertex shaders just before it in the file (at most 4). Each pair is translated with the default key (float
  inputs / outputs, no buffer textures, window origin mode 1 and depth mode 0 as FE3H sets them) and compiled into
  per-shader libraries on the workers, filling cache/xlat, cache/spirv, the pipeline cache and the driver's cache. Logs
  counts and time, then exits. Not covered: compute shaders, compressed files (DLC 1's ~30 shaders). Code read per
  shader: up to 64 KB, ending where the translator finds the code's end (play reads up to the control section's
  constant offset; the same end for every shader ending in EXIT + self-branch). Independent review: no correctness
  bugs; fixed memory kept per program (translations and modules freed after each) and a de-dup table that could fill.
  Implemented and compile-checked, not run yet. Test: clear both caches, prepare, then the same route; in play,
  "translated N (M cached)" shows the keys the precompile missed, and the library time and skips show what is left.
- **0093 run (RX 9070, AMD + our caches cleared):** prepare 69 s (files 30 s; 329 vertex + 717 fragment shaders,
  1,777 programs, 1,157 libraries, none failed). Then the same route: translations 409 found ready, 140 new; libraries
  in play 16.7 s (0092 cold: 38.3 s), waited 3.7 s (5.5), program skips 6,408 (8,788); compute 18 s (not covered).
  **No felt difference:** the shaders still built in play are the ones met on entering new areas. Several new vertex
  shaders in play carry the same hashes as prepared ones, so their keys differ (guess: integer vertex inputs, as bone
  indices of animated models). 0094 logs the keys to confirm.
- **0094 (log only, `LARECOMP_LOG_KEYS=1`):** each new translation's key where it differs from the precompile's default
  (vertex: integer inputs read; fragment: vertex outputs, integer targets, buffer textures).
- **0094 cold run (same route, monastery):** of 46 new translations in play, 25 vertex shaders were prepared but read
  integer inputs (a0 uint on most character shaders; 4 inputs such as a1 / a4 / a7 / a13 on skinned ones) and 7 fragment
  shaders were prepared but read buffer textures (keys e0, 1c0, 38, ...); the rest small (about 30 not in the data files,
  probably the program's own; 4 paired with another vertex shader). The pairing rule holds.
  **Decided:** vertex shaders that don't depend on the input formats (0096) rather than guessing them in the precompile.
- **0095: buffer-texture variants in the precompile.** A fragment shader with 1D texture slots is also prepared with every
  such slot a buffer texture (play's buffer_texture_mask when all of them are bound to buffers).
- **0096: raw vertex inputs behind `LARECOMP_VK_RAW_ATTRIBS=1` (off by default).** Every vertex input is declared
  `uvec4` and fetched with the unsigned-integer format of its component size (packed formats as one 32-bit word); each
  draw pushes a byte per input (push constants 16-47, beside the jitter) and the vertex shader decodes it (translate.c
  vattr: float bits as they are, integers, sign extension, unorm / snorm 8 / 16, half, 10:10:10:2, 11:11:10, 9:9:9:5;
  missing components 0, w 1 / 1.0). A vertex shader's translation then no longer depends on the formats (attr_kind stays
  0), so the precompile's default key is play's. The prewarm keeps its records per mode (cache/warm-raw.bin), since a
  record's translations belong to one mode. Generated GLSL checked with glslang. Independent review: decoding, push
  constants and the macOS path correct; fixed an unsupported-format fallback (a float format for a raw input) and the
  prewarm file shared between modes. Not run yet. To check: the look of
  characters (animated ones especially), UI, terrain, effects, portraits against the switch off, and frame rate on the
  weaker PCs; then the cold precompile test with it on.
- **0096 runs (RX 9070):** raw inputs alone (warm-ish caches): nothing wrong seen on characters, UI, effects or
  portraits; 59.8-59.9 fps. Cold precompile + play: no vertex shader from the data files built in play (the 25 integer-input
  ones were ready); translations 103 new / 458 cached; libraries in play 7.5 s (0093: 16.7 s), waited 3.3 s (3.7);
  compute 18.8 s (not covered). Left: compute shaders, ~70 small shaders not in the data files (probably the program's
  own), fragment shaders paired with those, one fragment shader with the same key in both logs (guess: code end read
  past the control section's constant offset). **Cost found:** the precompile took 143 s (67 s before; the 575
  buffer-texture variants explain only part) and some vertex shaders 1.2-1.7 s instead of 0.3-0.8 s: the decode was
  inlined at every component read.
- **0097: each raw input decoded once,** at the start of the vertex shader (vattr4, all four components), read as
  `va<i>[c]`. Generated GLSL checked with glslang. To check: precompile time and slow-build times back down.
- **Decided:** the precompile may rely on "a shader's control section sits right before its code" in the game files
  (FE3H-specific; marker-only search stays the fallback), for compute shaders and play's exact code length (0098).
- **0097 run (RX 9070, cold):** precompile 130 s (143 s with 0096); in play the slow builds were back to 0.26-0.47 s,
  libraries 6.0 s (0096: 7.5 s), waited 2.5 s (3.3), translations 98 new / 431 cached, compute 19.2 s. The biggest
  remaining burst (entering a battle: ~5,000 draws skipped in 2 s) came from small fragment shaders not in the data
  files the precompile reads (guess: the DLC's zlib-compressed data or the program itself).
- **0098: control sections in the precompile.** A shader's control section (u32 0x98761234, 0x850 bytes) found right
  before its code gives graphics shaders play's exact code length (the constant offset), and finds compute shaders
  (no code header): translated as compute_program does (default key and the all-1D-buffer-texture variant), the
  ones over 4,000 instructions skipped as in play, built with build_compute (which records them for the prewarm).
  Independent review: fixed a control section lost at a 64 MB chunk boundary and short shaders (constant offset below
  0x200) being dropped. Not run yet.
- **0098 run (RX 9070, cold):** the graphics side unchanged or better (libraries in play 5.6 s, waited 2.6 s), but of 166
  compute candidates only 1 built (165 not translated or not built) and none of the battle's compute shaders were among
  them: compute 18.5 s in play, as before. So in the files a compute shader's code does not start 0x850 bytes after its
  control section (that holds for graphics).
- **0099 (log only):** in play, where each compute shader's code starts relative to its control section (and the same
  for the first graphics programs, expected 0x850); in the precompile, why compute candidates fail.
- **0099 run (RX 9070, warm):** in play the offsets are meaningless (tens of MB, mostly negative, graphics too): the
  game keeps code and control sections in separate memory, so play can't show the file layout. The precompile log
  showed zeros where the compute code was expected (`unknown instruction 0000000000000000 at 0x8`): padding first.
  Seen in play: compute code addresses are all 0x100-aligned, and every constant offset is a multiple of 0x100.
- **0100 (test):** the precompile searches past the zeros: the first spot up to 0x1000 bytes further whose code ends
  within the 0x100 bytes before the constant offset. Logs how far each was found (in 0x100 bands) and how many were
  not found, to replace the search with the real rule. A guess.
- **0100 run (RX 9070, warm):** many more compute shaders translated, but the run stopped while the files were still
  being read (no summary lines); the last lines were two `switch loop kept: out of memory`. Some starts were 8 bytes
  off (a scheduling word read as an instruction at 0x8 / 0x18).
- **0101 (test):** a start must read as whole bundles (every 4th word a scheduling word with its top 5 bits clear,
  most others instructions); compute shaders over 4,000 instructions are counted as skipped before translation (they
  are skipped in play too); a progress line every 5 s while reading.
- **0101 run (RX 9070, warm):** finished in 20.6 s, memory steady, but only 22 compute starts passed (756 not found,
  10 built after de-duplication): the bundle check is too strict. The 22 sat 0x868 or 0x8c8 after their control
  section, both 8 past a multiple of 0x20.
- **0102 (log only):** candidates found by 0100's test are logged by file offset mod 0x100, split by whether the
  bundle check passes; only those that pass are built. Aim: a fixed alignment rule instead of the guesses.
- **0102 run (RX 9070, warm):** no alignment rule: the found starts spread evenly over all offsets mod 0x100, and most
  fail the bundle check, so the search is mostly finding things that aren't compute code. 21 of 28 built.
- **0103 (test, LARECOMP_CS_PROBE=1):** stop guessing. Play notes each new compute shader in cache/cs-probe.bin
  (a hash of its control section, its constant offset and its code's first 32 bytes: game code, local cache only,
  deleted after); the precompile looks for both in the files and logs only where they sit. The 0099 play logging
  (meaningless offsets) is removed.
- **0103 run (RX 9070):** 15 compute shaders noted in a monastery + battle run. 3 found in the files, each with its
  code 0x848 bytes after its control section (one also matched an earlier copy elsewhere): 8 bytes before where
  0098 looked, which explains the "unknown instruction ... at 0x8 / 0x18" failures. The other 12, all the battle's
  (the large ones too), are in neither form in the readable files: probably compressed, or in the program. A file
  scan can't reach them; play records them for the prewarm (cache/warm_cs.bin) as before.
- **0104:** the 0100-0103 search and probe removed; compute code read 0x848 bytes after its control section;
  compute shaders over 4,000 instructions skipped before translation.
- **0104 runs (RX 9070):** precompile: 144 compute shaders built (31 false matches on text, harmless), 130 s cold.
  Cold play: in-play compute 20.9 s, nearly all the battle's (not in the readable files); libraries 6.3 s; the
  monastery's compute only 0.8 s. Second play (prewarm): compute and libraries 0.0 s, waited 0.1 s, 60 fps except
  two dips the user saw (an arrow hit, a spell): frames of 141 / 79 ms with 40-70 ms of translation on the drawing
  thread. Those shaders have a BRX: never cached (maxwell_input_size 0), so translated again every session and never
  prewarmed - the large 3971-instruction one built for 10+ s again too. The precompile stays unable to reach the
  battle's shaders; the prewarm covers them from the second time on.
- **0105:** programs with a BRX are cached, keyed on their code plus the jump-table entries the translator reads
  (maxwell_brx_input); so prewarmed too. The precompile still skips them (it doesn't copy the constants). New
  TRANSLATOR_ID: every cache rebuilt once.
- **0105 run (RX 9070, second play after precompile + one play):** 0 translations and 0 libraries built in the whole
  session, waited 0.1 s; the user saw 58 fps at the arrow hit (47 before) and the spell (53 before). The two frames
  left (75 / 70 ms) are each ~50 ms of waiting for the 3971-instruction compute shader, which still builds for 10+ s
  every session on the large-shader thread (not served by the prewarm or the driver's cache: unknown why).
- **0106:** compute shaders over 2,000 instructions aren't waited for: skipped until built, as they were after the
  wait anyway.
- **0106 run (RX 9070, second play):** steady 60 fps through the monastery and the battle (the user watched the arrow hit
  and the spell): worst battle frame 22 ms, nothing translated or built in play. Accepted on the RX 9070 for a route
  played before (with the prewarm); the first time through a battle still builds its shaders (not in the readable
  files). Slow frames left (0.2-0.5 s) are at scene changes / loading, with no shader work.
- **0107 (test, with LARECOMP_VK_GPL=1):** the start screen's "Prepare Shaders" (under Play, shown when pipeline
  libraries are on and the game files are ready): the precompile on a thread of its own, a progress window over the
  start screen (reading the files: the first 15%, then built / to build), B / Esc cancels (what was built is kept),
  everything else waits meanwhile. A finished run writes cache/prepared (translator id + raw-inputs setting); the
  status lines say "Shaders prepared." or that they're built as you play. --prepare-shaders runs the same code and
  waits.
- **0107 run (RX 9070, our cache moved away, AMD's kept):** Prepare Shaders on the start screen: done in 27.8 s, 1777
  programs + 144 compute shaders, none failed; "Shaders prepared." shown after; cancel worked; Play then started
  normally and the monastery ran at 60 fps with the prepared libraries reused. The bar sat low and jumped at the end:
  the building happens while reading (reading was all 28 s).
- **0108:** the progress counts both together (reading 30%, building 70%, the jobs still to come estimated from the
  share of files read), never going backwards; the line while reading says how many are built so far.
- **0108 run (RX 9070):** the bar fills steadily. Accepted on the RX 9070.
- **0109:** labelled experimental ("Prepare Shaders (experimental)", and a note in its window): the battle's compute
  shaders and some graphics shaders aren't in the readable files, so a first battle can still stutter once (the
  prewarm covers it from the second time on). Still shown only with LARECOMP_VK_GPL=1.
- **Battle-effect layer (large compute shaders):** not touched by 0093. A precompile could build them on AMD before
  play (fresh builds took 75 s each on 26.11.2, then loaded from the driver's cache in 0.0 s), but a variant built in
  play still took 10+ s, NVIDIA's memory grew while building them and RADV took 10+ s: a separate, AMD-only test later.
- **RX 6800 XT (dist build of 0093-0109, same driver 26.11.2, "AMD proprietary shader compiler"):** with
  `LARECOMP_VK_GPL=1` the start screen stays black (0-1.6% CPU) and `--play` faults the GPU ("address read invalid").
  Raw inputs alone: plays, but cold pipeline builds took 1-67 s each (~5 min in all), draws skipped meanwhile (Byleth a
  black outline, ground missing for seconds). No switches: starts and plays. A save copied from the RX 9070 PC was
  reported corrupted there (it loads on the RX 9070); guess: language (en-US there, en-GB here), untested.
- **Steam Deck:** no reliable tester, and not officially supported (we build for Windows): no default changes there.
  **RTX 3050 Ti:** not tested yet.
- **RX 9070, project folder: plain starts black, `--play` faults the GPU** ("address read invalid 0xbeefdeadc000"),
  from 14:42, after the day's switched-on runs; release 0.2.9 and the dist build in a fresh folder fine. Found by
  elimination: **cache/vk_pipelines.bin saved by sessions with pipeline libraries on, loaded in a plain session**. The
  start screen keeps running (the X closes it, the GPU finishes its frames, no driver call stuck) but draws black; in
  play, the GPU faults. Each plain session saved what it had loaded, so a 6.7 KB file kept it going; the same size
  freshly written by a plain session works. Ruled out on the way: the ini, mods, save, game files, the hook-in layers
  (OBS, Sunshine/Apollo, Steam, Epic, RenderDoc), Windows compatibility entries, AMD's own cache folder (DxCache: 35
  small files). Tried and dropped (each a guess that a test then disproved): a marker for sessions that never got
  going, counted in frames handed over or finished, and a watchdog on stuck window images.
- **0110b: one pipeline cache file per device setup**: `cache/vk_pipelines-gpl.bin` with pipeline libraries on,
  `cache/vk_pipelines.bin` without. Run (RX 9070): plain, then switched on, then plain again: the plain starts both
  reached the start screen. **Accepted on the RX 9070.**
- **Open: with pipeline libraries on, the start screen draws black** unless the pipeline cache already holds the
  right pipelines: black with an empty cache and with one saved by a plain session; fine with the 43.7 MB cache from
  the morning's switched-on sessions (kept locally as `cache-hang`, the reference). Not the `prepared` marker (that
  alone: still black). The validation layer (`LARECOMP_VK_VALIDATION=1`) logged nothing in either mode (it is silent
  when nothing is wrong, so this doesn't prove it was active). Why: unknown. Note: with the switches on, a working and
  a black start screen leave the same log; ask what the screen shows.
- **So: pipeline libraries and Prepare Shaders stay test-only on AMD.** Prepare Shaders only seemed to work on the RX
  9070 because the start screen's pipelines came from that cache. Players without the switch see neither.
- **Next:** decide whether the shader preparation moves to plain mode (full pipelines, no pipeline libraries); the RTX
  3050 Ti test; on the RX 6800 XT a plain cold run (pipeline build cost against raw inputs) and the save check (try
  English UK); the battle-effect layer (the 3971-instruction compute shader rebuilds for 10+ s every session; the
  larger ones stay skipped) separately.
- **Decided (2026-12-04): preparation moves to plain mode** (full pipelines, no pipeline libraries), even if preparing
  takes longer, once it is confirmed to avoid the black start screen.
- **The catch:** a full pipeline bakes in state the game files don't hold (vertex formats and layout, render-target
  formats, blending; `PipeKey`), and play looks pipelines up by their real state. So preparing builds each program
  with a guessed state, and it only pays if the driver reuses its compile when the same shaders come back with
  another state. Unknown for AMD's driver; measured by 0113's probe. The prewarm record (`cache-hang/warm-raw.bin`,
  35 pipelines, start screen and title) only showed the kind of states: RGBA8 + D32S8 with blending most, then
  B10G11R11 / R32F / RGBA16F targets without depth; raw vertex inputs as 32-bit uint formats of 1-4 components.
- **0113 (test): Prepare Shaders in plain mode, `LARECOMP_PREPARE=1`** (pipeline libraries off). The same reading,
  pairing and translation as before; per program one full pipeline with a guessed state (`prep_guess_key`: every
  vertex input the shader reads as 4 x 32 bits, float, or uint with raw inputs, interleaved in stream 0; every target
  the fragment shader writes as RGBA8 with its channels, no blending; play's depth24-stencil8 format, D32S8 on AMD;
  single-sampled filled triangles), destroyed at once: what stays is in `cache/vk_pipelines.bin` (the plain file,
  0110b) and the driver's cache. Not recorded for the prewarm (a guess). The program's layouts are freed after.
  `cache/prepared` now names the mode too (`gpl 0/1`). **`LARECOMP_PREP_PROBE=1`:** every 8th program also built with
  other vertex formats and layout (2 x 16 bits, packed) and with RGBA16F targets, right after the guess; the log's
  `[prepare] probe, ...` lines give each variant's count, time and how many took 10 ms or more. Compile-checked (clang,
  no new warnings). Independent review: no correctness problems (guessed keys valid in raw and float modes; layouts
  freed in a valid order; GPL mode unchanged). To watch: every guessed pipeline lands in `cache/vk_pipelines.bin`,
  which can grow a lot for entries play may never use (note its size after the prepare). Not run yet.
  - **Test 1 (black screen):** plain mode, `cache` moved away and AMD's cache reset; start screen, Prepare Shaders,
    Quit, start again: the start screen must show (not black), then Play.
  - **Test 2 (reuse, the probe):** if the other-state variants average a few ms (against the guess's 250-1200 ms),
    the driver reuses compiles and a guessed state is enough; if they cost as much as the guess, it rarely helps and
    the next step is different (fewer baked states: dynamic vertex input / colour state, a bigger change to play).
  - **Test 3 (play):** after the prepare, the 0089 route (monastery + a battle) with AMD's cache kept; compare the
    `[shader] totals` pipelines (count, time, 10 ms+) with 0089's cold run (353 pipelines 34.9 s, 216 over 10 ms).
- **0113 run (RX 9070, our cache moved away, AMD's reset):** prepare 234 s (2,352 guessed pipelines, 616 ms each,
  1,449 s of worker time); `cache/vk_pipelines.bin` 143 MB. **Black screen: none** (plain mode isn't affected).
  **Probe: no reuse across states** - guessed state 604 ms each; other vertex formats 501 ms (266 of 294 over 10 ms);
  RGBA16F targets 614 ms (all 294 over 10 ms). AMD's driver compiles again for any state change, so a guessed state
  only helps when it matches play's exactly, which it almost never does. **Play (monastery only):** by 62 s, 157
  pipelines 30.1 s (145 over 10 ms), waited 5.1 s: no better than a cold run, and clearly worse than pipeline
  libraries with the precompile (0097: libraries in play 6.0 s, waited 2.5 s for the whole route). The user felt it as
  a step back from the morning.
- **Decided:** plain-mode preparation dropped (0114 removes 0113's code; its results stay here). The good results of
  the morning came from pipeline libraries: one compile per shader whatever the state, then a link in under 1 ms.
  Back to pipeline libraries, and fix the black start screen instead.
- **Leads for the black start screen (from the logs, not tested):** (a) the start screen draws none of the game's
  shaders, only its own few pipelines (menu, background, present), so the game's libraries aren't what is black: the
  difference is how the device is set up with pipeline libraries on, and what the pipeline cache holds for those few;
  (b) 0107's run this morning had pipeline libraries on with our cache moved away (AMD's kept) and its start screen
  showed: an empty cache of ours isn't black by itself, so something changed between then and 14:42 (AMD's cache
  reset? the 43.7 MB `cache-hang` holds start-screen pipelines built before then); (c) the GPU fault address
  `0xbeefdeadc000` looks like a filler value for an unbound or invalid resource (a guess: check AMD's meaning).
- **Found: the black start screen is ImGui's own pipeline** (RX 9070, pipeline libraries on, raw inputs, our cache
  moved away and AMD's reset, `--play`): the game drew normally, the F1 menu (the same ImGui pipeline) never showed.
  The whole start screen is one ImGui pipeline drawing into the window image, so "everything black" is that pipeline
  drawing nothing. It fits every earlier result: 0107's start screen showed because AMD's cache still held ImGui's
  pipeline compiled without libraries; the 43.7 MB cache held such a copy too; 0110b's black plain starts loaded the
  broken copy a libraries-on session had saved. The game's own pipelines (linked, and full builds) are fine.
- **0115 (test): ImGui's pipeline in our own build with pipeline libraries on** (imgui_glue.cpp `vk_imgui_pipeline`,
  passed to `ImGui_ImplVulkan_RenderDrawData` on the start screen and in the F1 menu; third_party/imgui untouched).
  The same state as ImGui's, with its shaders rewritten: ImGui passes colour and texture coordinates between the
  stages in a struct, which our translated shaders never do, and libraries-on mode changes how the driver joins the
  stages (independent interpolation). A guess at the cause. Our layout is defined like ImGui's, so its sets and push
  constants stay compatible. Logs `[vk] menus: ImGui's pipeline with plain varyings`. `LARECOMP_VK_IMGUI_PLAIN=1 / 0`
  forces it on / off in any mode. Compile-checked (clang++), not run yet. Test: libraries on, our cache moved away,
  AMD's reset: start screen visible, then F1 in play.
- **0115 runs (RX 9070, pipeline libraries + raw inputs, our cache moved away and AMD's reset):**
  - First play (Prepare Shaders 133 s, then monastery + battle): start screen and F1 menu drawn; libraries in play
    5.5 s, waited 2.3 s, battle compute built in play 16.2 s (0097's cold run: 6.0 s, 2.5 s, 19.2 s). The user saw two
    monastery spots (shaders not in the readable files) and dips at the arrow hit and the spell (the battle's compute
    shaders, built for the first time; the 3971-instruction one 10+ s): session 11's first-run state, not a regression.
  - Second play, nothing cleared (`run-0115-b.log`): monastery 60 fps with nothing translated; battle one 88 ms frame
    on entry (2 new translations: effects the first run, full of crits, never showed), otherwise worst frame 36 ms;
    the 3971-instruction compute shader still builds 10+ s every session, its effect skipped meanwhile. Quit to Start
    Screen + Play: the start screen came back. As session 11's steady run (0106).
  - **Accepted on the RX 9070 with pipeline libraries on.** Not seen: RX 6800 XT (which had the black screen too),
    RTX 3050 Ti.
- **Open: a plain start after pipeline-libraries sessions can hang** (RX 9070). After the 0115 runs, a plain start
  (`LARECOMP_VK_GPL` not set, by mistake) showed a black window that took no input (controller, F11); forcing our
  ImGui pipeline in plain mode (`LARECOMP_VK_IMGUI_PLAIN=1`) didn't help. Last session's capture of such a hang
  (`hang-stacks.txt`): the main thread inside AMD's shader compiler (`amdxc64.dll`, via `amdvlk64`) from
  `vk_frame_begin` while recording the start of a frame (`vkCmdBeginRendering`, the window image cleared). Guess:
  something AMD's own shader cache keeps from a libraries-on session is read back in a plain one (AMD's cache doesn't
  seem to tell the two apart; 0110b only split ours). Resetting AMD's cache cleared it every time today. Note also:
  ImGui still builds its own pipeline at startup even when ours is used, so a libraries-on session still compiles it.
  - Next time it hangs: two stack captures ~10 s apart (`gdb -batch -p <PID> -ex "thread apply all bt"`, PID from
    `ps -W | grep fe3hrecomp`); thread 1 in `amdxc64` both times = the driver's compiler stuck.
  - Until understood: one mode per series of tests on a PC, AMD's cache reset when switching. No player is affected
    (pipeline libraries are a test switch); it matters before they could ever become a default.
- **RTX 3050 Ti laptop (621.01, 1080p, `make dist` build with 0115, `test-gpl.bat`, its cache renamed):**
  - Run 1: start screen drawn (`[vk] menus: ... plain varyings`), Prepare Shaders 365 s (files 89 s; 1,777 programs,
    144 compute, none failed; RX 9070: 133 s), then the monastery only, at 50% / FSR 1 by mistake.
  - Run 2 (settings changed to DLSS Quality at Match display): monastery steady; the first battle on this PC skipped
    ~14,000 draws in 2 s on entry while 45 libraries built (9.7 s; shaders not in the readable files), then 60 fps.
    The 3971-instruction compute shader built in 0.2 s here (AMD: 10+ s every session).
  - Run 3 (the same route again): worst frames 30-35 ms in battle, 25 draws skipped on entry, nothing translated in
    play; the large compute shaders (8,981-11,555 instructions) skipped as everywhere. 12 x `legacy fallback: 3D
    camera appeared after menu draws` under DLSS, as in session 10 (nothing visible).
  - `cache/vk_pipelines-gpl.bin` ~200 MB here (RX 9070: ~51 MB): NVIDIA keeps more per pipeline.
  - **Accepted on the RTX 3050 Ti with pipeline libraries on**, as on the RX 9070: start screen, a first play with
    the known first-battle cost, a steady second play.
- **RX 6800 XT (26.11.2, "AMD proprietary shader compiler", not LLPC; no Resizable BAR: 256 MB host-visible VRAM;
  `make dist` build with 0115), in this order:**
  - Plain start, cold (`cache` renamed, AMD's reset): character selection, opening battle, a bit of the monastery.
    Played; first-time pipelines very slow on this compiler (521 s of build time in total, single pipelines tens of
    seconds; 82 pipelines 184 s at one point; battle compute 140 s), two freezes (9.3 s at t~55, 6.9 s), mostly
    objects missing while they build. The 0105/0106 default path in plain mode on AMD: works (first run only).
  - Pipeline libraries (`test-gpl.bat`), run 1: start screen drawn (0115), **Prepare Shaders 1,391 s (~23 min**;
    RX 9070 133 s, RTX 3050 Ti 365 s), then the route: a 9.7 s freeze entering the first battle (2,554 draws skipped).
  - Run 2: battle steady at 60 fps, worst logged frame 450 ms; the 3971-instruction compute shader came from the cache
    at once (RX 9070: 10+ s every session). **But a frozen picture for several seconds on the battle's title card**
    while the dialogue audio played and the game kept producing frames (not in the log as a long frame; nothing built
    then). Not seen in the plain run. Guess: some fast-linked pipelines draw wrong on AMD (as ImGui's did, 0115) and
    the picture stays stale until the full build behind the link lands, which takes seconds on this compiler (well
    under 1 s on the RX 9070). Test: `LARECOMP_VK_GPL=2` (links only) on the RX 9070, where it would then never clear.
  - Then two plain starts: both hung black (with our cache, and with it emptied), AMD's cache not reset. **After
    resetting AMD's cache (and ours): the start screen came up.** So the cross-mode hang comes from AMD's own shader
    cache, on both AMD cards (RDNA 2 and 4): something a libraries-on session leaves there hangs a plain one.
  - Pipeline libraries stay a test switch: the cross-mode hang, the title-card freeze, and a 23-minute prepare on this
    card all stand in the way of a default.
- **Release checks, plain mode, with 0119 (the held 0088) and 0120 (upstream `ed211a7`), passed:**
  - RX 9070, AMD's cache reset, `cache` renamed: run 1 builds 160 pipelines in play (22.5 s), the usual first-run
    stutter, steady at 59.8 fps after about a minute. Run 2: prewarm 93 programs / 146 pipelines in 0.0 s, 12 new
    pipelines (3.6 s, all at the first battle's cutscene), then 59.8 fps with worst frames ~20 ms.
  - RTX 3050 Ti (`make dist` zip) and RX 6800 XT: the same picture (no logs kept).
  - Released as 0.2.10. Pipeline libraries and Prepare Shaders stay test-only.
- **Next:** see "Session 12, end".

## Session 10, later (2026-12-03): #32, #31, #29 merged
- **Merged on `fe3h`, in the agreed order:** #32 (`603a0ff`, after the `LARECOMP_MIP_BIAS=0` line was confirmed in
  the log), 0087 (`0275988`), #31 (`217098c`), #29 (`2a870ad`). All by MilqueAndToast, squash-merged with a
  Co-authored-by line. Not released yet: the CHANGELOG's Unreleased section has all four player-facing entries.
- **Inherited 30 fps pacing fallback removed (0087):** `vk_pace_frame`, the stretched GPU timings, the pace part of the
  stats line, `LARECOMP_PACE` and `LARECOMP_LOG_PACE`. The game now always gets the real GPU times (it doesn't use
  them for its frame rate, session 08). RX 9070: no `[pace]` lines; 59.8-59.9 fps at normal settings; 150-300%
  only as slow as the load (300% at 1440p: ~22 fps), back to 60 at once.
- **Held: `[fp16snap]` zero hash (0088).** Computes the hash for every fragment shader (branchless ones never got
  one). The generated GLSL doesn't change, but any translate.c change changes TRANSLATOR_ID, so every player's
  cache/xlat is rebuilt once (stutter on the first run): ship it with the next translator change, like the held-back
  Batch 1 item. The patch file stays in the project folder.
- **#31 retested on `944211c`, then rebased (`f85ed6a`):** exclusive fullscreen at 1920x1080 without drop-outs
  (~100 s; `SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS` = 0 on Windows); 2560x1440 no longer offered in a window;
  `[display] Output applied (...)` per change; the F1 menu keeps its position after a change.
  - Accepted side effect: in exclusive fullscreen the desktop stays at the game's mode while Alt+Tabbed. The Output
    resolution description says so; Automatic avoids it.
  - Tested on the RX 9070 only (the author: RTX 3070). Windows only; not tried with several monitors.
- **#29 rebased onto #31 (`8952930`):** the same change set as the tested `46ace4e` (all 703 added / removed lines
  identical). Tested together with #31 on the RX 9070: FSR 1 at 50% with Sharp menus, then exclusive 1920x1080 and
  back to Automatic during a battle: the UI followed at once (scene 960x540, UI 1920x1080), text sharp, the unit
  card visible throughout (#31's description had it vanish for a frame without #29).
  - One-time: 65 draws skipped for ~1 s as the battle loaded (`[skip] program` / `pipeline`; a short stutter).
    Likely the first build of pipelines only #29 makes (battle UI at output size with FSR 1). Should not come back;
    look again if it does.
  - Not tested: Steam Deck / Linux with #29's spatial modes.
- **Test note:** `[vk] pipeline cache: saved ...` after `window closed` appears only when the cache grew during the
  session. A missing line doesn't mean an unclean exit (checked in device.c, `sz != pcache_saved`).
- **Next session (done in session 11): shader compile stutter on first sight (new players stutter through
  their whole first run; prewarm only covers what this PC has seen).** Look at how TOTK Recomp builds shaders at install (private
  mirror `mirrors/totk-pc-recomp`, cloned read-only to `C:\fe3h\ref\totk-pc-recomp`; other recomps do the same, names
  to collect). Questions: where its shaders come from at install time; full pipelines or only shader modules; how it
  handles render state not known in advance (graphics pipeline library / shader objects?); time and size of the
  step; its licence (check before borrowing anything). For FE3H, first find out whether its shaders can be found in
  the game files ahead of time (format notes stay out of the repo). A pipeline list recorded from the game may count
  as game-derived: decide before relying on one. Outcome wanted: the approach that fits and a first small, testable
  step.
- **Then:** the release (all of the above; version to decide; held at the user's request), and #20 / #21 when their
  PRs come.

## Session 10 (2026-12-02)
- **Licences (0083):** licenses/README.txt now lists musl's software FMA (tools/gamelib_fma.c, from #11; musl MIT +
  FreeBSD BSD 2-clause). Its licence text already shipped as gamelib-src/MUSL-FMA-LICENSE.txt; only the overview
  lacked it. Closes the licence item in "Open after 0.2.9".
- **PR #29 (Sharp menus for FSR 1 / Bilinear / Integer Scaling): reviewed and validated on AMD and NVIDIA
  (2026-12-03, `46ace4e`, rebased onto `1634e91`).** At the cut the scene is seeded into the output-size attachment
  through SMAA / FSR 1 EASU / RCAS (or nearest for Integer Scaling), then UI draws at output size; cold-start menu
  gating simplified (no 3D camera this frame = pure menu, any upscaler). Review follow-ups done: 16 post_pipeline
  slots with an overflow log, 1 px tolerance in `ui_enlarges`, guarded fitted-crop divisions, a log line per
  promotion kind with the guest format. Kept on purpose: the colour copy back on a fallback after seeding (the cut
  draw and clears can write the attachment without counting as draws).
  - **Correction:** our review point "clears don't mark the frame dirty" was wrong: CMD_CLEAR_COLOR / CLEAR_TEXTURE /
    CLEAR_DEPTH_STENCIL already call `ups_ui_touch()` (also in 0.2.9); only the internal `clear()` doesn't.
  - RX 9070 (26.11.2, 1440p): FSR 1, Bilinear, Integer Scaling at 50% with Sharp menus: text and HUD sharp; SMAA
    and Sharpening change the scene's edges only; a battle with spell effects without soft frames or `legacy
    fallback`; FSR 4 / FSR 3 unchanged. Every promotion (menu, spatial, temporal) logged guest VkFormat 37
    (R8G8B8A8_UNORM), so the own-view / raw-view difference can't change colours.
  - RTX 3050 Ti (621.01, 1080p, D24_UNORM_S8_UINT: blit depth path): DLSS Quality and FSR 1 at 50%, title,
    monastery, battle: text sharp. 12 x `legacy fallback: 3D camera appeared after menu draws` around a battle
    transition under DLSS (same check as 0.2.9; nothing visible).
  - Test note: Sharp menus only engages when the image is enlarged; at Internal resolution 100% or above nothing is
    promoted, and SMAA / sharpening differences are hard to see on a supersampled image.
  - Merge after #32 and #31 (may need a small rebase).
- **PR #32 (mip LOD bias for temporal upscalers + Anisotropic Filtering setting): validated.** Bias log2(render /
  output) on jittered scene draws only (sampler variants cached, max 448 extra); Anisotropic Filtering Off / 2x-16x,
  live, default Off; also adds the missing samplerAnisotropy feature check.
  - RX 9070 (26.11.2, 1440p): FSR 4 and FSR 3 at Quality / Balanced / Performance, XeSS Quality; no new shimmer
    (monastery courtyard, battle map), 59.8-59.9 fps, commit flat 7.1-8.1 GB.
  - RTX 3050 Ti laptop (621.01, 1080p, make-dist test build): DLSS Quality, same; Anisotropic Filtering very visible
    with FSR 1, subtle under DLSS (the bias already samples sharper mips).
  - Asked for `LARECOMP_MIP_BIAS=0` (the bias is always on with temporal upscalers) and CHANGELOG entries; merge
    after a quick check that the switch turns it off.
  - Test note: Intel's DLL loads only if XeSS is chosen at startup; switching to XeSS mid-session runs FSR 1
    (`fallback: AMD FSR 1 (6 chosen, ...)`), easy to mistake for a XeSS test.
- **PR #31 (live output resolution, Windows): reviewed and tested on the RX 9070 (26.11.2, 1440p).** Settings > Video
  Output resolution (Automatic or a display mode, then Apply); in a window it sizes the window, in fullscreen it is
  exclusive fullscreen at that mode (refresh nearest the desktop's); rollback on failure; `output_resolution` in the ini.
  Also: Windows startup goes through window_output_apply (same result with `auto`), the F1 menu is refitted by
  fractions on every display change (all platforms; touches #5's move/resize code), choice-row arrows step only on
  mouse release.
  - Works: windowed sizes, Automatic, the size across Quit to Start Screen + Play, XeSS / FSR 4 and Sharp menus
    following each change (one ~115 ms frame).
  - **Exclusive fullscreen drops to the desktop every few seconds, at any size** (also 2560x1440; borderless is
    fine): SDL minimizes exclusive-fullscreen windows on focus loss by default, and something on the desktop takes
    focus briefly (not identified). Log signs: pairs of `vk acquire blocked` when a mode change is involved,
    otherwise `wait` dropping to ~3 ms per 2 s while minimized. `SDL_VIDEO_MINIMIZE_ON_FOCUS_LOSS=0`: no drop-outs
    (85 s at 1920x1080). Asked for `SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0")` on Windows.
  - The native size in a window can't fit (title bar): 2560x1440 windowed became 2576x1449 / 2519x1417.
  - Asked also: label in capitals, CHANGELOG + README in the players' section, a log line for each successful apply
    with its reason. To test on the next revision: Alt+Tab in exclusive fullscreen with the hint, the F1 menu refit.
  - Merge order agreed in the PRs: #32, then #31, then #29 rebased onto both.
- **Issues:**
  - #20 ultrawide: MilqueAndToast's WIP branch `codex/issue20-widescreen-hud` (21:9, 32:9, 16:10; edge-anchored HUD
    at 1:1; Prologue to Chapter 2 tested). No PR yet.
  - #21 draw distance: MilqueAndToast's pop-in fix in a PR on their own fork; new contributor kajerwhom plans a PR
    against 0.2.9 (NPC retention, full NPC mesh detail, vegetation retention, model-detail distance; all off by
    default). #20 and #21 change the game's rendering (camera, culling, LOD): check their PRs for anything derived
    from game code.
  - #30 HDR: a question; kajerwhom posted a long-term plan (lighting first). Nothing for us.
- **Test builds for the laptop (no build environment):** `make dist` on the desktop from the PR branch, extract the
  zip over the laptop's release folder (game files, game code and the DLSS bridge stay; same game-code ID, no
  rebuild), back with the 0.2.9 zip.

## Session 09, end (2026-11-26): 0.2.9
- **#26 (FAT32-split dump), fixed by 0078, validated on the RX 9070:** NXDumpTool stores files over 4 GB as a folder
  of parts (`DATA1.bin/00`, `01`, 4,294,901,760 bytes each). romfs_build.c joins a folder whose name has a dot and
  whose files are exactly `00`, `01`, ... (no subfolders), checks the joined length, and logs `[romfs] joined a split
  file`; romfs_check_clean flags a romfs that still has such a folder. Seen: 2 parts joined to 6,936,719,456 bytes,
  no dirty warning, title screen and a save load. Reporter confirmed the cause and closed the issue.
- **#2 (Barthomero, GT 1030 2 GB, i5-2400, 1366x768, v2 game code):** GPU-bound, not CPU-bound: monastery 30 fps with
  `wait` 7-10 ms per 2 s; battle 21-25 fps with `wait` 1,000-1,250 ms per 2 s (`wait` = time in vkWaitSemaphores).
  Suggested Internal resolution 75% + FSR 1, Anti-aliasing off, Smooth portrait edges off.
- **PR #22 (world-overlay shimmer) merged (750d211)** after `fca4efe`: `LARECOMP_UPS_LATE_CUT=0` (logged once)
  restores the old cut; the FSR 4 -> FSR 3 fallback now qualifies (requested upscaler stored); `LARECOMP_UPS_TRACE=1`
  logs `[ups] late cut frame N active A kept K jittered J eligible_after E` and warns once per frame on a qualifying
  draw after the cut. Validated on the RX 9070 (native FSR 4 Ultra Performance, 1440p): shimmer gone, no overlay
  flicker with Sharp menus off and on; trace over the monastery, a cutscene and the Prologue: active on all but the
  first frames after a load, 141,507 kept draws all jittered, 0 eligible after the cut, no warning; with the switch
  off the log line shows and the shimmer is back. Independent review before the revision: no correctness problems.
  NVIDIA: RTX 3050 Ti with FSR 4 chosen (FSR 3 running) kept the rings steady.
- **PR #27 (#15, Linux Steam Game Mode crackling) merged (14bab41):** PulseAudio for the first stream when
  `SteamGamepadUI=1` and `GAMESCOPE_WAYLAND_DISPLAY` is set and no `SDL_AUDIO_DRIVER` is given; falls back to SDL's
  default if it fails; logs `[audio] SDL audio driver:`. Tested by MakaiHanta (OneXFly F1 Pro); Windows unchanged
  (RX 9070). **Not tested on the Steam Deck**, which also matches both signals; way back:
  `SDL_AUDIO_DRIVER=pipewire %command%`. MakaiHanta also saw the game code rebuilt in Game Mode after a Desktop Mode
  build: probably a different start folder (the `extracted`-next-to-the-program developer setup), not this PR.
- **PR #23 (FSR 3 when FSR 4 is unavailable) merged (72187cd)**, validated on the RTX 3050 Ti (621.01, 1080p): with
  FSR 4 chosen the log shows `no FSR 4 provider in the DLL` / `FSR 4 unavailable: FSR 3 instead`, FSR 3 ran through
  the opening, name entry and the Prologue, the Settings line shows; DLSS afterwards fine.
- **PR #28 (FSR 4 title screen sharp from a cold start) merged**, validated on the RX 9070: with FSR 4 + Sharp menus on,
  the cold title logs `[output-ui] menu: scene 1707x960, UI attachment 2560x1440` before any provider check and is
  sharp; FSR 4 then runs natively in play; Sharp menus off: the title is soft at the render size as before. Author's
  test: RTX 3070.
- **PR #29 (Sharp menus for FSR 1 / Bilinear / Integer Scaling) held for after 0.2.9:** stacked on #28; its main
  commit (05917f5, 684 lines) reworks the shared output-UI path the temporal upscalers use. Needs an independent review
  and AMD + NVIDIA tests with each scaler (and temporal ones for regressions).
- **0.2.9 released 2026-11-26:** XeSS (#18), older CPUs (#11), Integer Scaling (#24), #22, #23, #27, #28, Game Files
  fixes (#25), Cyrillic (#25), split dumps (#26). The v0.2.9-test1 pre-release and its tag are deleted. Release notes
  in the 0.2.6-0.2.8 format (intro, Updating, a section per feature, Upscalers, Fixes, thanks, the slow-development
  line, Known issues, Reporting a problem). Release steps: `make -j$(nproc)`, `make dist`, push, tag, release page;
  `make deps-windows`, `tools/fetch_zig.sh` and `make gen-helper` are one-time setup, only rerun if `make dist` asks.
- **README updated after the release (0082):** tested hardware (RTX 3050 Ti, CPUs without AVX2, handhelds), the
  skipped large battle-effect shaders are on every GPU (not only NVIDIA / Deck), Frame rate, Integer Scaling, Sharp
  menus and text, FAT32-split dumps, credits for MilqueAndToast and the Baloo 2 font.
- **Open after 0.2.9:**
  - #29 (Sharp menus for FSR 1 / Bilinear / Integer Scaling): independent review, then AMD + NVIDIA tests with each
    scaler and the temporal upscalers for regressions.
  - #27 on the Steam Deck in Game Mode: wait for reports (way back: `SDL_AUDIO_DRIVER=pipewire %command%`).
  - #2: Barthomero to try Internal resolution 75% + FSR 1, AA off, Smooth portrait edges off on the GT 1030.
  - Linux: an `extracted` folder next to the program is still taken as a developer setup (#25, and likely
    MakaiHanta's rebuild in Game Mode): raise with the Linux contributor.
  - Licences: #11 added `third_party/musl-fma`, but `third_party/notices/README.txt` doesn't list musl; check whether
    it ships in the zip and list it before the next release.
  - #15 and #25 to close with the release link; #20, #21 waiting on reporters.

## Session 09, later (2026-11-25)
- **Game Files fixes, validated (RX 9070, release folders):** 0073 (exefs/ + romfs/ side by side first; never search
  inside mods/ or dlc/; own copy picked: used as it is, else "That's FE3H Recomp's own copy"), 0074 (#25: only the data
  root's own exefs / romfs / dlc count as the own copy, so a dump in `extracted/<name>/` is copied; DLC found before the
  old copy is removed). Seen: a dump folder with mods inside sets up; the own copy builds only; a dump in
  `extracted/My dump/` sets up and stays untouched.
- **#25 (Linux AppImage):** the reporter's dump was in `extracted/Fire Emblem Files/` next to the program. linux.c treats
  an `extracted` folder next to the program as a developer setup (data root there, and no log file): a folder name
  players pick. For the Linux contributor. "??????": the start screen's font ranges were Latin only (0x20-0xFF); the
  name entry's too (the Russian translation's default name). 0075: Cyrillic in the name entry / overlay fonts (system
  fonts, GetGlyphRangesCyrillic) and merged into the start screen's Baloo 2 from a system font (Segoe UI, Tahoma,
  Helvetica, DejaVu Sans, Noto Sans; logged `[launcher] Cyrillic:`). Not covered: the Settings window's Baloo 2 font,
  the controller's on-screen keyboard. Under Proton: only if the prefix has Segoe UI or Tahoma (guess).
- **PR #24 (Integer Scaling), validated on the RX 9070 (1440p, fullscreen and windowed):** exact 4x / 2x / 1x with
  centred borders (Internal resolution is a share of the window: 50% of a 1662x1008 window is 831x467, 2x fills the
  width), Match display unchanged, Dynamic / 150% / 200% smooth, live resize, restart, window screenshots match the
  screen. Waiting on a menu-text change (the "does nothing at Match display" hint), then squash-merge.
- **PR #23 (FSR 3 when FSR 4 is unavailable), reviewed:** the bug is real (after the first frame neither FSR 4 nor
  FSR 3 ran: bilinear); fix checked against fault / missing DLL / mid-session Get AMD FSR. Asked to keep the "needs a
  supported AMD Radeon GPU" status line. To test: RTX 3050 Ti with FSR 4 chosen.
- **PR #22 (character-edge shimmer), reviewed, not tested:** delays the cut for depth/stencil-tested scene draws after
  a good frame with output UI. Concerns: per-draw eligibility vs. per-frame draw order (the old soft/sharp overlay
  flicker), output-UI fallback frames (battle effects) switching it off for the next frame, only with Sharp menus on.
  To do: RX 9070 test (Prologue heel, large battle with moving cursor, spell effects), then independent review.
- **Issues:** #20 ultrawide and #21 monastery draw distance: game-side, long-term; asked #21 about an existing emulator
  mod or cheat (romfs mods and Atmosphere cheats work here).
- **Evening:** #11 accepted (Barthomero, i5-2400: the v0.2.9-test1 pre-release builds and plays, 23 fps in battle at
  30 fps / Match display 1366x768 / Bilinear / SMAA, "a bit worse than Eden"; logs asked for, to see whether it's
  CPU-bound) and squash-merged (faba4aa); #24 squash-merged (26743d5) with the restored "do nothing at Match display"
  hints (text only, the RX 9070 test stands). #23 `fba419b`: the supported-Radeon line again when AMD's DLL lists all
  its providers and none is 4.x; still to test on the RTX 3050 Ti. #22 reworked (`91cb1e7`, `197ce27`): no longer tied
  to Sharp menus; author traced 6,802 Rivalry frames (12-22 draws kept before the cut, none eligible after it) and
  forced output-UI / XeSS failures (one frame on the old cut after a failure); still to test on the RX 9070 (native
  FSR 4), then an independent review. #20: 5120x1440 shows 16:9 with bars; lustrousdragon offers to test.

## Session 09 (2026-11-25)
- **PR #11 (non-AVX2), validated on the RX 9070 PC (Ryzen with AVX2) from a release folder:** installed over 0.2.8
  without a rebuild (`[cpu] game code x86-64-v3 (automatic)`); `LARECOMP_FORCE_X86_64_V2=1` built
  `extracted/.gamebuild-v2` -> `fe3hgame-v2.dll` in 353 s and played ~2.5 min with battle effects at 59.8-59.9 fps;
  back to automatic: the old `fe3hgame.dll` loaded, no rebuild (both builds are kept). The v2 CPU cost can't show here
  (60 fps cap). **Pre-release v0.2.9-test1** (tag on 5653d8b, the pr11 package renamed; it still reports 0.2.8) for
  Barthomero (#2). Merge once it's confirmed on a CPU without AVX2.
- **PR #18 (Intel XeSS) squash-merged (0b0104e)**, with 5b19a22 (vertical jitter handed over unflipped, as for FSR /
  DLSS) and 87395a6 (Sharp menus and text before the first 3D scene for XeSS and FSR 3: `ui_seen_scene`, reset on
  reboot via `ups_ui_new_guest_boot`; FSR 4 left out on purpose: AMD's DLL doesn't prove FSR 4 runs). Validated on the
  RX 9070 (26.11.2, 1440p): Get Intel XeSS, every quality level incl. Native, switching XeSS <-> FSR 4 in play, a
  battle, Quit to Start Screen + Play, title screen sharp from a cold start with XeSS and FSR 3; no shimmer difference
  from FSR 4 by eye; Intel's DLL not loaded unless XeSS is chosen. Author's test: RTX 3070 (fresh release, download,
  XeSS after restart). `libxess.dll` reports XeSS-SR 2.0.2 (SDK 3.0.2). Not tested: RX 6800 XT, Intel Arc. Asked the
  author about the same cold-start handling for FSR 4 (its title screen stays soft, as in 0.2.8).
- **Start screen, Game Files (launcher.mm), two bugs found, not fixed yet:**
  - `find_game` takes the first folder holding `nx` in sorted order, so `mods/` comes before `romfs/` (Fodlan Reborn
    has `romfs/mods/nx`): a folder with mods inside gets "Only the update's files". Fix: look for exefs/ + romfs/
    directly in the picked folder first; never search inside mods/ or dlc/.
  - Picking the program's own `extracted` folder is refused on purpose (setup deletes it first) but says "No game
    files found in that folder". Fix: say it's FE3H Recomp's own copy and no folder is needed.
  - Note for tests: to rebuild only the game code, don't pick a folder; Set up game files with none picked builds.
- **Large compute shaders on AMD 26.11.2:** 72b9c85b00 / 72b9c90800 (3,971 instructions, just under the 4,000 limit)
  took 75-76 s each to build fresh (commit +0.9-1.3 GB), and each was built a second time; the next session loaded
  them from the cache in 0.0 s, but a "buffer-texture compute variant" then took over 10 s. Same scenes log
  `[output-ui] legacy fallback: compute dispatch after output UI` (x12, x3), as seen once in the 0.2.8 test.

## Session 08, end (2026-11-25): 0.2.8 released, open queue
- **0.2.8 released 2026-11-23:** Frame rate 30 / 60 (0070), start-screen message for missing builder files (0065,
  #13 closed), `licenses` folder (#14, 0066, 0067), Opus decoder request dropped (0063), #16 (sRGB view usage), #17
  (Linux launcher exit with validation), #19 (no build paths in the zig runtime). #16 + #19 validated on the RX 9070
  from a fresh release folder (game code built with the packaged zig, FSR 4 + Sharp menus and text). No shader or
  game-code rebuild in this release.
  - Seen in that test, not from these PRs: `[output-ui] legacy fallback: compute dispatch after output UI` about a
    dozen times in one scene. Watch for it in other logs; unknown whether 0.2.7 had it.
- **PR #11 (non-AVX2):** rebased onto 0.2.8 at `5653d8b` (duplicate zig commit dropped, uses #19). Next: our test -
  install over 0.2.8 without a rebuild, `LARECOMP_FORCE_X86_64_V2=1` through a battle, back to v3 - then a
  pre-release for Barthomero (#2, i5-2400). Full first build + gameplay without AVX still unverified.
- **PR #18 (Intel XeSS):** welcome (decided). Rebased at `a151ad4`; Intel's DLL loads only when XeSS is chosen at
  startup, "(restart required)" shown otherwise. To do: test on AMD (RX 9070 / RX 6800 XT); no Intel Arc here (say so
  in the notes). MilqueAndToast plans a hotfix: Sharp menus and text not active on the title screen with FSR 3 / XeSS.
- **New PRs (not reviewed yet):** #22 character-edge shimmer with temporal upscalers (for #9; FSR 4 tested through
  OptiScaler on an RTX 3070, real AMD test wanted), #23 keep FSR 3 when FSR 4 is unavailable, #24 integer scaling in
  Video settings (scope trimmed by its author).
- **#15 (Linux audio crackle, OneXFly F1 Pro, Steam Game Mode):** `SDL_AUDIO_DRIVER=pulseaudio %command%` fixes it
  for the reporter (found by MilqueAndToast, who is looking at making it the default where needed). Linux is
  community-maintained. Also: with an `extracted` folder next to the program, the Linux build writes no log file
  (linux.c treats it as a developer setup) - one for the Linux contributor.
- **New requests (not triaged):** #25 Cyrillic not supported, #20 ultrawide resolutions, #21 draw distance / LOD in
  the monastery.
- Still parked: above 60 fps (the game's own frame timer); removing the inherited `vk_pace_frame` fallback that logs
  "the game's 30 fps mode" but does nothing in FE3H.

## Session 08, day 2 (2026-11-22)
- **0065 start screen (#13), validated (RX 9070, release folder):** when the builder is missing, gamebuild_missing()
  names the first missing file in the log and the start screen says "Files of FE3H Recomp are missing", or "The
  download was extracted without its folders" when lasgen.exe / zig.exe sit next to the exe (#13's cause: an
  extraction without paths). Other build failures unchanged.
- **Licences (#14 merged; 0066, 0067):** `licenses/` folder in the release (third_party/notices: Unicorn 2.1.4 GPL 2,
  Python 3.12.9 + libffi + bzip2, PyInstaller, shaderc / glslang / SPIRV-Tools, SDL 3, GCC 16.2.0 runtime,
  winpthreads, Capstone moved in) with README.txt naming each one's licence and source; VMA in
  THIRD-PARTY-NOTICES.txt. **Decision:** follow upstream LAS Recomp - link the exact published sources, no source
  archives attached to releases, unless that becomes a problem. lasgen is described as a separate program (its GPL
  parts don't reach fe3hrecomp.exe). libiconv: used by SDL 3 on Windows, LGPL 2.1+.
- **PR #11 (non-AVX2, single package):** reviewed (own pass + independent review). Asked for: CPU check before
  pre-main code (constructor(101), C++ initializers built for v2), the unsupported-CPU box always shown, why the
  custom FMA beats zig's, an SDE run without AVX (-nhm / -wsm), gamebuild.h comment. Verified: v3 id byte-identical,
  CPUID checks correct, all game-code names converted. Then: our test (upgrade over 0.2.7 without rebuild,
  LARECOMP_FORCE_X86_64_V2=1, back to v3), pre-release for Barthomero (#2).
- **Frame rate (#13 asked for 30):** FE3H sets present interval 2 early in boot (30 fps on the Switch); we never
  applied it, so it has always run at 60. It times itself by elapsed time: same recorded durations at 30 and 60.
  **0070, validated (RX 9070):** Settings > Video > Frame rate, 60 (default, decided: stays) or 30 (as on the
  Switch: the game's interval applied, objects.c present_interval_wait), `frame_rate` in the ini, live;
  `LARECOMP_PRESENT_INTERVAL=game|<n>|0` overrides it. In the CHANGELOG's Unreleased section.
  - Ruled out: `LARECOMP_PACE=30` (0068, dropped) - FE3H ignores the timing-counter 30 fps fallback inherited from
    LAS; that fallback (`vk_pace_frame`) does nothing here but still logs "the game's 30 fps mode": remove later.
  - Ruled out: `LARECOMP_VSYNC_HZ` (0071, dropped) - FE3H never requests the vsync event (vi.c's timer never starts),
    so it isn't the 60 fps limit. hle/framepace.c's hooks are Link's Awakening addresses, inert here.
  - **Parked: above 60 fps.** The limit is the game's own frame timer (target ~16.67 ms). Next step when picked up:
    find it in the generated code (a loop on GetSystemTick + Sleep / YieldThread; analysis local only), then a test
    switch for its target and the same speed checks; watch for other 60 fps assumptions.
- Open on the repo: #13 (30 fps answer pending a release), #9 (MilqueAndToast investigating), PR #11 (waiting on
  changes), #2 (waiting on #11).

## Session 08 (2026-11-21)
- **#12 FFmpeg Opus decoder (0063):** the Windows deps recipe asked for `opus` in `--enable-decoder` but builds without
  swresample, so it was never built (configure warning; LAS maintainer: leftover, LASRecomp#867). Removed from the
  decoder list, parser kept. Validated: deps rebuilt without the warning, the opening movie plays with sound (RX 9070).
  Not in the CHANGELOG (no difference for players). macOS deps script not checked.
- **#13 "game code didn't build" (RX 5500 XT, 0.2.7):** the log says `the game code builder is missing` (find_tools:
  lasgen, zig, gamelib-src or fe3hrecomp.dll.a not found); the 0.2.7 zip has them all, so the player's copy is
  incomplete (guess: antivirus quarantine or a bad extraction). Asked them to check the files, Protection history, and
  re-extract. To do: the start screen shows "about 2 GB free" for every failure; when the builder is missing it should
  say so, and the log should name the missing file. (`gamelib-src/hle_symbols.txt` is 0 bytes: normal, empty in the
  source too.)
- **PR #11 (draft, MilqueAndToast): x86-64-v2 build for CPUs without AVX2 (#2).** Software FMA from musl (MIT +
  FreeBSD notice; compatible), matches hardware FMA on 72,000 cases, 6-8% more CPU per frame on a modern CPU. Asked for
  one package instead of a separate download (the updater always fetches the standard zip): pick the target by CPU at
  game-code build time, AVX2 path unchanged (same GAMELIB_ID), both zig runtimes shipped (`zig/rt`, `zig/rt-v2`), the
  exe / DLLs checked to run on v2, a logged env var to force v2, runtime objects depending on the target only (not
  `.gamelib-id`). Then SDE, then a pre-release for Barthomero (i5-2400). Waiting on their reply.
- #9 (DLSS edge shimmer): theirs to investigate; traced to the game's low-resolution stencil. Nothing for us yet.

## Current state (2026-11-21, session 07)
**Released 0.2.6 and 0.2.7 (2026-11-21)**; 0.2.7 only adds the Sharp menus and text setting (0062). Development slows down for a few weeks (noted in the changelog and release notes).
- **PRs:** #6 zig_slim.sh quoting (Jack), #7 output resolution in Video settings (MilqueAndToast), #8 output-resolution
  UI (MilqueAndToast, Codex-assisted; squash-merged as opt-in). #9 (MilqueAndToast): character-edge shimmer with the
  temporal upscalers, open, theirs to investigate.
- **#8, output-resolution UI** (0.2.6: `LARECOMP_OUTPUT_UI=1` only. 0.2.7: Settings > Video "Sharp menus and text",
  `output_ui` in the ini, off by default, live toggle; `LARECOMP_OUTPUT_UI=1` / `=0` overrides it for a session;
  VK_EXT_shader_stencil_export enabled wherever offered so a mid-session toggle gets the fast copy): after the cut, supported UI / late overlays
  draw into output-size colour + depth/stencil attachments (upscale.c `ui`, ui_depth.c), synced back to the game's
  images at present. Depth copies: blit where the format has BLIT_DST (NVIDIA D24S8), else a fullscreen pass with
  shader stencil export (AMD D32_SFLOAT_S8_UINT, format 130: no BLIT_DST), else 8 bit-plane draws
  (`LARECOMP_UI_DEPTH_BITPLANES=1` forces them). Fallback reasons in the overlay and log (`[output-ui]`).
  Validated: RX 9070 FSR 4 (stencil export; menus, battle, reboot to the start screen, 60 fps, commit ~7.7 GB); RTX
  3050 Ti DLSS 1080p (blit). Seen once on the laptop: `legacy fallback: copy from promoted attachment` for ~2 s (the
  game copied from the promoted image); safe, told the author. Review notes: off path unchanged; enabling it turns on
  VK_EXT_shader_stencil_export only when requested.
- **Edge flicker with FSR 3 / 4 / DLSS (issue, fixed: 0058 + 0059):** bottom row / right column flickered while
  moving. Measured from a screen recording (edge row 5-105 vs ~15 inside; FSR 1 clean). Debug frames with
  `LARECOMP_UPS_SHIFT` (F9 dumps, build/pass_*.png) found two causes: the viewport jitter's clip edges (bottom row
  empty, filled white later, into bloom) and, independently, the 1706.67-wide viewport in a 1707 image (right column
  empty even with no shift). Validated: RX 9070 debug frames (all edges filled in every pass) and play; RTX 3050 Ti
  DLSS play. 0058 is a translator change: every shader rebuilt once (release notes say so). Independent review of
  0058: no bugs; follow-ups folded in (offset only when non-zero, jitter in the [draw] log, comments).
- **Set up NVIDIA DLSS again (0056):** validated on the RTX 3050 Ti from a release folder: a fault during play
  (`LARECOMP_NGX_FAULT_TEST=eval`) and a blocked start (`=hard` with the guard file deleted first: a driver already
  proven "ok" isn't guarded, by design).
- Old issue #17 (steady grey line, RTX 3060 laptop, 1x, FSR 1) is a different case: integer scale, so 0059 doesn't
  touch it. Still parked.

## Session 06 (2026-11-17)
**Released 0.2.5 (2026-11-17)** with everything below; all seen working on the RX 9070:
- **Background dimming** toggle (Jack, PR #4, squash-merged): Video > Display, `bg_dim` in the ini, default on.
- **Settings window move / resize** (Jack, PR #5, squash-merged): drag the title row, resize from the corners; size
  and place per session; title row always on screen. `LARECOMP_MENU_DRAG_DEBUG=1` shows the drag areas in red.
  Known risk: the OS cursor (resize arrows) is set from the render thread, while SDL wants cursor calls on the main
  thread. Fine on Windows 11; may misbehave on Linux / macOS. Jack may move it to the event loop later.
- **Name entry** (issue #3, fix posted by JoonJoon, who declined credit; 0050, 0052): the default name UTF-16 ->
  UTF-8 (was "???" for Korean), length cut and counted in characters. Hangul merged into the name entry's font from
  a system font (Malgun Gothic on Windows; `FE3H_KOR_FONT`) only with the game in Korean: at the menu's first frame,
  or rebuilt when the name entry opens in Korean (the menu's fonts outlive Quit to Start Screen + Play). Not on macOS
  (Metal: init only). The controller's on-screen keyboard (osk.mm) stays ASCII-only. Seen: English (Byléth, 6 / 8) and
  Korean after switching language in the menu.
- **Ctrl shortcuts in the menu** (0051): Ctrl / Shift / Alt / Super are passed to ImGui as ImGuiMod_* events; before,
  Ctrl+V / C / X / A / Z never worked in text fields. Paste seen working.
- **CONTRIBUTING.md** (0049): contributions are accepted under the MIT licence.
- **Game files check with SHA-256** (0054): romfs_check_clean also compares the SHA-256 of DATA0.bin and
  patch4/INFO0-2.bin (DATA1.bin by size). Seen on the RX 9070: no warning on the clean copy; one changed byte in
  INFO2.bin flagged on the start screen and in the log. Not seen against a real bad extraction (the player's Yuzu
  copy is gone), so whether it would have caught that one is unproven.
- **Solved: RX 6800 XT freeze** (cause: the player's Yuzu-extracted game files; a fresh Ryujinx extraction boots and
  plays. The old check passed it: right file count and sizes). History: (Reddit player, Ryzen 7 5700X + RX 6800 XT, driver 26.10.1; every version 0.1.9-0.2.4).
  Start screen fine; after Play the game stops right after `bsd:u cmd 1`, before the thread (prio 33) and audio setup
  that follow on our PCs. CPU ~0.2%. `[hang]` dumps: the main thread and one helper (prio 43) pass events back and
  forth slowly; the game waits for a condition, not a crash. Same GPU and driver work on our 5800X + 6800 XT. Their
  early romfs reads are smaller (read 4: 3 KB vs 9 KB; read 8: 1192 vs 1198 KB): a changed or differently extracted
  file is the lead (a guess). Asked them for a `LARECOMP_LOG_FILES=1` log and how they dumped / extracted; compare
  with our own run (`LARECOMP_LOG_FILES=1 ./build/fe3hrecomp.exe --play > run-files.log 2>&1`). Their log also showed
  `[boot] started again (try 1)` (something in our address range): routine retry, set aside for now.

## 0.2.4 (2026-11-14): what went in
- Open from 0.2.3 (below): the Steam Deck with the new UI sizes; NVIDIA without resizable BAR; quick taps confirmed
  by players; Linux write tracking (opt-in).
- **Settings window spacing** (1440p screenshots, 2026-11-13, 0.2.3): implemented in 0026 (page panel margin
  16 x 12 scaled, panel into half the bottom padding, Controls headings as opt_section). Seen at 1440p on the
  RX 9070: "much better".
  - Was: rows, section labels and the Game Files buttons flush on the panel's left edge; panel ending ~20 px above
    the window's edge; bindings table up to the scrollbar; Controls (Bindings, Menu) in large gold headings while
    other tabs use small grey capitals.
- **Batch 3** (session 05, patches 0020-0025, 0028-0029; implemented and compile-checked):
  - Validated on the RX 9070 PC (XInput controller, 1440p, 2026-11-13): rumble works; crash dialog with
    `LARECOMP_TEST_CRASH` (segv, fatal; 0028 shows it with a console too); a 90 s run with a battle, 59.8 fps,
    commit ~7.2 GB. The dialog came up behind the fullscreen game: 0029 minimizes our fullscreen windows first and
    makes the box topmost (not seen yet).
  - Not validated: several controllers (no second one here), saves failing (rare), movies' memory (no measurement).
  - Movies ac3db2c + 7a6eb6e: extractor packet / decoder buffers freed (movie.c not compiled here: no ffmpeg headers).
  - nfp:user 340031b: minimal amiibo service, "no tag".
  - Saves 366d6a7: a failed open / write / flush / resize / commit drops that save, keeps the committed one, warns once
    (plat_notice). Scratch copy outside the save folder when the working copy can't be made.
  - Crash dialog: runtime/crash_explain.c (cases: another version, get_terminate, GPU driver, Vulkan, out of memory,
    game code). Test: `LARECOMP_TEST_CRASH=<frame>:<segv|terminate|fatal>`.
  - Rumble 5a01c37 a9efd75 72eda9e 72b2df9 d7ef1d9: HID 201/202/204/205/206/211, native handle layout, UI-thread
    poll (250 ms effects renewed every 100 ms while frames come), off with the menu open / unfocused / host tests.
    Setting `rumble`, `rumble_strength`. The kernel prerequisite (upstream #88, timed condvar wait returns without
    the mutex) we have already.
  - Several gamepads 8a0797f without its LED code: all opened, a button press switches, an axis past 24000 switches
    only while the current pad is at rest, removal falls back.
  - Independent review (session 05): no serious bugs. Fixed: a file held open across a Commit could mark a later
    save failed (commit generation); fsync EINVAL / ENOTSUP counts as done; crash dialog matches driver names on the
    module's file name only (a user folder like Sigdel contains "igd"); start screen opens each pad once; Windows
    scratch temp file removed if it can't be opened. Known limits, left as upstream: a failed file in a multi-file
    Commit doesn't drop the others; more than 16 files between Commits go to scratch (lost, with the warning); a
    scratch-copied file reads back the old committed one; Handheld (0x20) vibration handles are not mounted; Linux
    plat_notice shows its SDL box off the main thread.
  - **Deferred:** upstream's confirm / back button convention (needs pad_nav, and the Deck is where it matters: no
    Deck tester). Only as an opt-in if ever.
- **Temporal upscalers** (Jack's PR, merged session 06; follow-up 0031-0032): FSR 3 / FSR 4 / DLSS, default stays
  FSR 1. Follow-up (implemented, compile- and link-checked here, not run): Hookshot's model for vendor files - AMD's MIT
  API headers vendored (third_party/fidelityfx), AMD's DLL and NVIDIA's SDK fetched by tools/fetch_*_sdk.sh after
  their licence is accepted, never committed or shipped; make dist builds DLSS=0 and checks for NVIDIA symbols and
  vendor files. DLSS now through NVIDIA's nvsdk_ngx_d.lib (not the driver's exports) with
  runtime/platform/ngx_msvc_shim.c (13 MSVC runtime symbols, weak) and empty libmsvcprt.a / libOLDNAMES.a stand-ins
  (build/ngx-stub). Linux build fixed (guarded runs were outside _WIN32). Jack's own test: RTX 4090, direct-call DLSS.
  - Validated on the RX 9070 (26.8.1, 1440p, 2026-11-14): AMD's DLL offers FSR 4.1.2 / 3.1.6 / 2.3.4; FSR 4 and FSR 3
    run at every quality level, 60 fps. A quality change crashed inside AMD's DLL (caught: FSR 1 for the rest of the
    run) until 0035 (new context per render size): fixed there, cycled both ways several times. The build without SDKs
    and the menu messages (0033) work; the DLL copy step needed 0034. FSR 4 Native adds ~1 GB commit.
  - Known: the game's UI is drawn at the render size, so below Native menus and text are soft (0036 says so in the
    menu). Drawing the UI at the output size is the real fix: to discuss with Jack, not for the first release.
  - DLSS through NVIDIA's library validated on the RTX 3050 Ti laptop (driver 621.01, 1080p, 2026-11-14): super
    sampling available, every quality level and DLAA, quality changes, ~3.5 min without a fault. Needed 0039: MinGW's
    CFG dispatch pointer pointed into .rdata (fault "executing" during Init_with_ProjectID; 0038 logs where a caught
    fault happened). The first DLSS frame stalls ~6.5 s (feature creation / model load).
  - To validate: RX 6800 XT (FSR 4 -> FSR 3 fallback); the MSYS2 link with the SDK (guess: msvcprt / oldnames are the only missing default libs there);
    UI sharpness on Performance (the UI is drawn at the render size, then composited); a build without SDKs; Linux.
  - Get AMD FSR / Get NVIDIA DLSS (0041-0044). Validated 2026-11-14 from release folders: Get AMD FSR on the RX 9070
    (FSR 4.1.2 without a restart); Get NVIDIA DLSS on the RTX 3050 Ti laptop (bridge built there, DLSS after a
    restart). The first laptop try faulted (0xC000001D, illegal instruction) inside the bridge: tools/zig_slim.sh had
    built the shipped zig's runtime for the desktop's CPU (no -mcpu on the probe link). 0044 builds it for the game's
    CPU and stops make dist on AVX-512 in it. A fresh game-code build from a 0044 release worked on the RX 9070
    desktop and on the Ryzen 7 5800X (no AVX-512) + RX 6800 XT. That PC (driver 26.10.1) also gets FSR 4.1.2 from AMD's
    DLL: no FSR 3 fallback there; the menu no longer says "RX 9000". Design: Settings > Video rows under
    the Upscaler (runtime/addons.c, menu.mm addon_rows). Licence first (downloaded, shown, or opened in a browser),
    then the pinned files from raw.githubusercontent.com with curl.exe, each checked by size + SHA-256. AMD's DLL is
    used without a restart (ffx_retry_check). DLSS: the exe no longer links NGX at all; runtime/dlss/ is our bridge
    (fe3h-dlss.dll, plain-C API, FE3H_DLSS_API_VERSION 1), built on the player's PC with the shipped zig (dlss-src/ in
    the release; zig_slim.sh keeps the headers runtime/dlss/sys.h names) and by make where the SDK was fetched; used
    from the next start. Cross-linked here with zig 0.17 (x86_64-windows-gnu): links once the objects and NVIDIA's lib
    come before the runtime (else __local_stdio_printf_options clashes) and MSVCRT / OLDNAMES / msvcprt / uuid.lib
    are -NODEFAULTLIB. To validate: make (MSYS2 clang bridge) on the RTX 3050 Ti; make dist (zig_slim.sh links the
    bridge too where the SDK is); Get AMD FSR on the RX 9070 from a release folder; Get NVIDIA DLSS on the laptop
    from a release folder (zig's runtime: are the CFG pointers there, and fine?); Cancel; offline; read-only folder.
- d92cc2a (BRX jump-table targets) as a single test for the hung AMD compute
  shaders (translator change: every shader rebuilds once).
- Waiting on others: the 16 GB player's confirmation of the 0xC000012D fix; ImJacksLackOfBeetus's pull request for
  the temporal upscalers (asked 2026-11-13: full source, SDK versions, how DLSS reaches the driver, licence).

## Session 05 (2026-11-14)
- **0.2.4 (2026-11-14):** Batch 3 (0020-0030) and the upscalers (Jack's PR + 0031-0046: Get AMD FSR / Get NVIDIA
  DLSS, the DLSS bridge, the zig runtime for the game's CPU). Known: UI soft below Native with a temporal upscaler.
- **0.2.3 (2026-11-13):** UI scaling (0004-0006, 0016) and upstream Batch 2 (0007-0014).
  - UI: ui_scale (launcher.mm; layout 1 at 1080 lines, half the growth above, `LARECOMP_UI_SCALE`), body text
    ui_body_px (27 px x ui_scale where larger, else 0.2.2's 39 px x h/1080 up to 29 px: the Deck, 800 lines, keeps
    29 px since no Deck tester has seen the new sizes); shared popup helpers; descriptions at body size; headings / DLC
    trimmed; bindings rows; F1 menu on the same scale. Seen at 1440p on the RX 9070 ("much better"); 4K and the Deck
    not seen.
  - Batch 2: fence sequences 37b7ff6, quick taps 88d141a, restart wait 968da34 (not for the updater's restart),
    generator without CFG 2aae01f, upload ring fallback + memory heaps log (ce34064 5024f72 519dfe1 7069cc5 da0bd09
    c8501c7; unlike upstream only for heaps under 2 GB, i.e. no resizable BAR), pipeline cache saved every 3 min
    (5e6e0c3 / 086a205, no tags), Linux zig -target 7d6c9d6, Linux write tracking f502242 (opt-in:
    `LARECOMP_WRITE_TRACKING=1`). Independent review: no bugs; three small follow-ups folded in.
  - Validated on the RX 9070 (7-minute run with a battle and a reboot to the start screen): ring stays device-local,
    heap lines, cache loaded / saved at 3 min, commit 7.3-7.6 GB, 59.8 fps. Not validated: quick taps (no log),
    restart wait and CFG (rare conditions), NVIDIA without ReBAR, Linux.
- **0.2.2 (hotfix, 2026-11-13):** large compute shaders skipped on every GPU (AMD's driver hung on them in battle
  and commit grew to 21-37 GB; see the driver table), and `[mem]` / large-build lines in the log. The 0.2.3 plan
  (UI scaling, Batch 2) moved unchanged.
- **Open:** why fresh builds of these shaders hang on AMD 26.8.1 when the prewarm builds them in under 0.5 s (cache?).
  Ruled out: edge clamp. If they can be made to build, they could come back on AMD (they fix a missing battle layer).

## Session 04 (2026-11-13)
- **Released 0.2.1** (2026-11-13; the 0.2.0 → 0.2.1 update prompt seen on the RX 9070): upstream sweep Batch 1, the updater, the dialogue-box line fix and Smooth
  portrait edges (both ImJacksLackOfBeetus, rebuilt from his write-ups), the thread-stack commit fix.
  - Batch 1 (from upstream LAS Recomp, by topic): pipeline key colour formats past ncolor (3921201; old warm.bin
    records cleaned on load), texture pool slots emptied when a texture is finalized (1d50e96; FE3H finalizes
    textures still in hundreds of slots; a small lock, slot read once), licence notices in the package
    (THIRD-PARTY-NOTICES.txt, FFmpeg's LGPL), settings.ini CRLF / BOM, one write per log line + cached getenv
    (9026f36), no abort() box (bc26a48), last three logs kept, UTF-8 code page manifest (bcf999a). All seen working on
    the RX 9070.
  - Edge clamp (`ecl`, translate.c; flag in rscale[slot + 1].w, exec.c binding 18; `LARECOMP_EDGE_CLAMP=0`):
    translator change, every shader translated once again. Line gone at 2x on the RX 9070; `wait` per 2 s unchanged
    with it off (~825 ms at 2x either way).
  - Smooth portrait edges: Video tab, off by default (an enhancement: the Switch has the steps too). Seen working by
    pixel diff (only the diamond's edge changes); hard to see at 1440p.
- **Upstream sweep (session 04):** fork point 466fee6 (2026-10-22); 553 upstream commits since, sorted into ~75
  topics by two helper reports (kept outside the repo). Batch 1 done (above). Batch 2 next: upload ring sysmem
  fallback + memory budget log (NVIDIA without ReBAR), quick taps lost, restarted-process exit code (Steam), CFG on the
  generator spawn, fence-sequence fix 37b7ff6, periodic pipeline-cache save, Linux zig `-target` + write tracking.
  Batch 3: rumble, several gamepads, confirm/back convention (Deck), plain-words crash dialog, failed saves don't
  crash, movie leaks, nfp stub; libc HLE + MXCSR rounding change the game code (one release). Big projects (each a
  decision): render / recorder threads, dynamic-resolution rework, dynamic vertex input, CPU/GPU overlap, build cache.
  Not taken: upstream's per-file game-data table (hashes of publisher files).
- **Held back from Batch 1:** draws that store to the heap marking it GPU-written (ed211a7, one line): goes with the
  next translator change.
- **Temporal upscalers (DLSS / FSR 3 / FSR 4, ImJacksLackOfBeetus):** write-up received, code not yet (his tree has
  no git; `upscale.c` only in excerpts). Before shipping: DLSS SDK licence check (it calls the driver's NGX exports
  directly, signatures probed), a safe fallback to FSR 1 if a driver changes them, review, AMD (FSR) and NVIDIA
  (DLSS) tests. Experimental build after 0.2.1.

## Before session 04 (2026-11-13)
- **Released:** 0.2.0 (2026-11-13): NVIDIA blocky units fixed (fp16 snap) and full-screen passes at the internal
  resolution (`rscf`, `LARECOMP_RSCF=0` off; texture flagged in exec.c binding 18 when it has the render target's
  size and scale), both by ImJacksLackOfBeetus (credited); `[settings] language:` log line; repo links moved to
  git.onerag90.de/recomps/fe3h-recomp. Before it 0.1.9 (2026-11-10: mods, English (UK), clean-copy warning,
  crast1's frame limiter, Linux audio and movies).
- **Hosting:** GitLab is gone (account blocked); issues and MRs there couldn't be moved, and their numbers in older
  CHANGELOG entries refer to the old tracker. New contributors register on the Forgejo server (manual approval).
- **Linux:** MR !2 (nvanadium1) merged 2026-11-10: `make appimage`, data folder `~/.local/share/fe3hrecomp`, log
  `fe3hrecomp.log`. Community-maintained. Not shipped as a download in 0.2.0: still needs a Steam Deck tester, and
  the Mods tab on Linux is untested (Add a mod uses the system folder picker: needs xdg-desktop-portal or zenity;
  Open mods folder uses xdg-open). Nick was told the new address.
- **Waiting on others:**
  - MR !5 (crast1): half to float with `unpackHalf2x16` (one monastery shader ~7 ms on a 6900 XT with the integer
    version); NVIDIA stays on integer ops. Asked: hardware path by default only on AMD drivers, others integer;
    `LARECOMP_H2F=hw|soft`. Was waiting on that change when GitLab went away; needs resubmitting on Forgejo.
  - Thin grey line along the right and bottom edges (RTX 3060 laptop, 1080p fullscreen, 1x; old issue #17): one
    pixel, scales with render resolution, not our SMAA or present pass. Parked; not reproduced on the RTX 3050 Ti yet.
  - Startup crash on an RTX 5070 Ti: base romfs had 3,794 files (clean: 3,696). Asked for a clean re-extract.
  - Russian translation report (2026-11-11): the mod loaded fine in the player's log; told to use English (UK).
    Consider making the Mods tab's Language row harder to miss.
- **Small cleanups:** the `[fp16snap]` line can print hash 0000000000000000 (scf_hash not set yet for that shader;
  fix held as 0088 until the next translator change, see session 10, later).
  (LAS's unused update check was replaced by the updater in 0.2.1.)
- **Ideas, not started:**
  - Non-AVX2 fallback (player request): the game code builds with `GENARCH=-march=x86-64-v3`; the lifted code is
    portable C, so v2 works in principle, but FMA becomes software `fma()`. Measure fps with
    `GENARCH=-march=x86-64-v2` first; if acceptable, choose by CPU at first launch; needs a pre-Haswell tester.
  - A "no DLC found" warning / DLC picker on the start screen; reading .nsp / .xci directly (needs prod.keys and
    update patching: about 1.5-2 weeks, tabled); porting more of upstream LAS's fixes by topic.
- **Diagnostic switches in the build** (for testers): `LARECOMP_KIL_DEMOTE`, `LARECOMP_TEX_LOD0`, `LARECOMP_NO_A2C`,
  `LARECOMP_VK_D24=0`, `LARECOMP_NAN_SCRUB=0`, `LARECOMP_VK_BIG_CS`, `LARECOMP_VK_GMEM_LAZY`, `LARECOMP_LIMITER_SPIN=1`,
  `LARECOMP_UI_SCALE`, `LARECOMP_VK_RING_BAR=1` / `LARECOMP_VK_RING_SYSMEM=1` (the upload ring's memory),
  `LARECOMP_WRITE_TRACKING=1` (Linux), `LARECOMP_INPUT` (logs short presses too), `LARECOMP_OUTPUT_UI=1`,
  `LARECOMP_UI_DEPTH_BITPLANES=1`, `LARECOMP_JITTER_VIEWPORT=1`, `LARECOMP_EXACT_SCALE=0`, `LARECOMP_UPS_SHIFT=x,y`
  (fixed jitter, no upscaler), `LARECOMP_NGX_FAULT_TEST=init|create|eval|ffx|hard`.
