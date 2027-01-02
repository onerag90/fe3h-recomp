# Changelog

Releases: https://git.onerag90.de/recomps/fe3h-recomp/releases

## Unreleased

Updating requires one full game code rebuild (the object cache now also checks each compiled file, and older caches
can't be checked). Rebuilds after that reuse the cache again.

### Game code builds
- **Faster game code builds:** a full build takes around a third less time on a tested Windows PC (about 7.5 to
  5 minutes). The gain depends on your hardware. (#94, by MilqueAndToast)
- Rebuilds now check the cached game code for damaged or mismatched files and recompile only those. Fixed a rebuild
  reusing outdated code when another program (such as antivirus or OneDrive) held the cache open, and a failed
  rebuild retrying with the same damaged file. (#95, by MilqueAndToast)

### DLC
- The start screen no longer counts packed or empty DLC packs that the game skips. Settings > Game Files names the
  affected packs and shows how to fix packed DLC, missing or empty romfs folders and other common folder mistakes.
  (#96, by MilqueAndToast)
- DLC set up by very old versions (romfs.bin) keeps working until the extracted pack is complete: the old image is
  only removed once the game opens a matching folder. (#97, by MilqueAndToast)

### Mods and cheats
- **Mods:** enabled mods now load data-only `.pchtxt` patches. Settings > Mods shows which patches are ready and why a
  file will be skipped, and Add a mod accepts folders with just `exefs`. If you already have mods with `.pchtxt` files
  switched on, check them after updating: those files now apply. (#100, by MilqueAndToast)
- **Cheats:** simple always-on master codes now take effect before the game reads its startup values.
  (#99, by MilqueAndToast)

## 0.4.0 (2026-12-31)

Updating requires a one-time game code rebuild. Thanks to the new object cache (below), rebuilds after that are
much quicker.

### Start screen and menus
- **A new look for the start screen:** Play, Settings and the other items are parchment bars, the selected one lavender
  with a violet glow and a small twinkling star. The game files' state is one line in a ribbon along the bottom (a
  warning takes its place, with the explanation when you point at it), and a newer version shows as a chip in the upper
  right. The title and your own background picture (if you added one) stay.
- **Settings and the in-game menu (F1)** in dark violet with a thin gold frame: text-only tabs with a gold underline and
  your controller's LB / RB (or Q / E) at their ends, rows on fine lines with a violet, gold-edged selection, the
  description in a framed panel under the row's name, and a hint row with your controller's own button names.
- Pop-ups (updates, the first Play's questions, Delete game files, the AMD / NVIDIA / Intel licence window, name entry,
  the on-screen keyboard) and the progress panels have the same look; the start screen's buttons are no longer ImGui's
  blue.
- **New fonts:** Source Sans 3 for text and EB Garamond for titles, tabs and settings rows, in place of Baloo 2. Source
  Sans 3 has Cyrillic of its own. `LARECOMP_FONT_WEIGHT=<0.8..2.5>` draws the menu text lighter or darker (1.7 by
  default).
- Settings rows show their names as written ("Output resolution") instead of in capitals.
- **Linux AppImage:** EB Garamond is now included (the title fell back to another font there).
- The new look hasn't been tested on Linux, the Steam Deck or macOS yet. If something looks wrong there, please open
  an issue with a screenshot.

### Performance
- **Much faster game code rebuilds:** the parts of the game code that didn't change are kept from the last build and
  reused (about 200 MB next to the game files). On our test PCs a full build took 6 and 16 minutes; a rebuild after
  adding cheats took 23 and 30 seconds, and updates that change only part of the game code should be similarly quick. The first
  build after this update is still a full one. Setting up the game files again keeps it (Delete game files removes it).
  `LARECOMP_GAMEBUILD_CACHE=0` builds everything from scratch.

### Controls
- The mouse pointer hides when you use a controller. Move the mouse, click or scroll to bring it back.
  Settings and name entry still show the pointer. (#87, by MilqueAndToast)

### Setup
- **Finds the game files in more folder layouts:** when the chosen folder holds several copies (two dumps, or the base
  game next to the update), setup now picks the 1.2.0 one instead of the first it sees. Choosing the romfs or exefs
  folder itself works too. DLC packs are found in folders named the way dump tools name them
  ("... [010055D009F79003][v0]"), not only in a "dlc" folder.
- **Says what's wrong:** "found romfs, but no exefs" (and the other way round), or that the base game and the update
  were extracted separately. When it's done it says how many of the 6 DLC packs it found, and fe3hrecomp.log lists
  every folder it considered and which packs are missing.

### Fixes
- Opening Nintendo eShop or turning on Online no longer freezes the game. Both features remain unavailable.
  (#92, by MilqueAndToast)
- **Cheats on the start screen:** opening Settings > Game before Play could leave cheats unchecked for the whole
  session: cheats that can't be on together (Exp x2 and x4) could both be switched on, and a cheat that needed a
  rebuild didn't say so. The list is now read again once the game has started, keeping your choices.
- A cheat could disable a game fix even when switched off. The game now skips only the conflicting instructions
  and flags the affected cheat in Settings > Game and fe3hrecomp.log. (#91, by MilqueAndToast, following up #85)
- Fixed a small resource leak when the game sets up notifications for audio devices, network requests
  and amiibo scans. (#93, by MilqueAndToast)

## 0.3.2 (2026-12-30)

No game code rebuild needed.

### Fixes
- Fixed a crash while walking around the monastery in Part II ("FE3H Recomp stopped because of an error"): the game
  starts the Switch's text filter now and then, and that needs a system file which a PC doesn't have. The game now gets
  an empty stand-in for it. (#90)

## 0.3.1 (2026-12-30)

Updating requires a one-time game code rebuild.

### Fixes
- Fixed a game code rebuild failure with cheats such as Better Sunday Motivation in `cheats.txt`. (#84, by MilqueAndToast)
- **Game files check and crash dialog:** checking game files no longer skips the core archive checks when extra or
  missing files are present in `romfs/`, and the crash dialog now points to unclean game files instead of saying they
  aren't the problem when a crash happens on a modified or damaged copy. (#88, by MilqueAndToast)
- **Linux:** fixed a crash when closing the game during play with Vulkan validation enabled. (#89, by MilqueAndToast)
- **Setup:** when building the game code fails, the log now names the actual compiler or linker error, so the cause
  can be found from the log alone.

## 0.3.0 (2026-12-29)

### Performance
- Faster resource loading and shorter hitches during some battle transitions. Updating requires a one-time game
  code rebuild. `LARECOMP_LIBDEFLATE=0` restores the game's decoder. (#72, by MilqueAndToast)
- **Windows, NVIDIA and AMD:** the shaders for battle effects are built in the background as soon as the game starts, so
  they're ready for the first battle. Before, the largest could take over a minute on AMD, with effects missing until
  then. `LARECOMP_CS_PREBUILD=0` turns the background build off; `LARECOMP_SCF_BAR=0 LARECOMP_SCF_BRX=0` goes back to
  the old form of the large ones. Not on yet on the Steam Deck, Linux and Intel graphics.
- A short hitch the first time some battle effects appear is gone.
- After an update that changes how shaders are made, the game no longer keeps building the old version's shaders at every
  launch. They're set aside in `cache/previous`, in case you go back, and deleted at the next such update.
- **Sharp menus and text:** less work each frame in menus, by reusing images instead of making new ones. (#69, by
  MilqueAndToast)
- **Vulkan and audio:** lower CPU overhead while drawing frames and updating audio. (#78, by MilqueAndToast)
- **Vulkan:** groups texture uploads to reduce waits during loading. (#80, by MilqueAndToast)
- **Vulkan:** skips redundant texture uploads and barriers during loading, reducing CPU work and upload traffic.
  (#83, by MilqueAndToast)
- **AMD's Windows driver (Vulkan):** faster rendering, especially at high resolutions. `LARECOMP_H2F=soft` restores the
  previous conversion method. Other drivers and Wine/Proton can opt in with `LARECOMP_H2F=hw`.
  (#77, by MilqueAndToast, based on [crast1's earlier MR !5](https://git.onerag90.de/recomps/fe3h-recomp/src/commit/66047d1de426102da43605acef335553416992c1/docs/PLATFORM_NOTES.md#L1628-L1630))
- **NVIDIA (Vulkan, experimental):** `LARECOMP_H2F=fscs` turns on a faster rendering mode for testing. Use this instead
  of `hw`, which can make foliage flicker on NVIDIA. Off by default. (#81, by MilqueAndToast)

### Settings
- **Windows frame rate:** Try experimental 90 or 120 FPS for smoother gameplay if your PC can keep up.
  Requires game version 1.2.0. The default 60 FPS mode is unchanged. The battlefield cursor and the cameras you turn
  with the stick or mouse are timed for the higher rates. (#59, by kajerwhom)
- **Dynamic internal resolution** now follows the selected frame rate. Previously, choosing 30 fps could lower
  resolution to 50% even while the game held a steady 30 fps. (#74, by MilqueAndToast)
- **Monastery NPC mesh detail** (Windows) no longer stops working after you've walked around the Monastery for a while.
- **V-Sync** (Settings > Video): Auto, the default, works as before. On waits for the display. Off can reduce stutter,
  but the picture may tear; where the graphics card doesn't offer it, On is used. (#73, by MilqueAndToast)

### Fixes
- **Windows:** **Apply resolution** now works while you move the mouse or use a controller. The menu keeps
  showing the size you chose while the change takes effect. (#82, by MilqueAndToast)
- **Setup** checks that your `exefs` folder is from version 1.2.0 and says so if it isn't. Before, one from the game
  without its update was accepted, and DLC, some mods and some settings then didn't work. If you're already set up with
  one, you can keep playing, and the start screen tells you.
- **Vulkan:** Dynamic internal resolution no longer drops during shader rebuilds at launch (such as after a driver or
  game update) or bursts of background shader compilation, where CPU load could push resolution down to 50% before
  gameplay started. (#75, by MilqueAndToast)
- **Vulkan:** fixed an internal graphics memory setup error. (#79, by MilqueAndToast)
- **Vulkan:** fixed a timing issue that could cause the renderer to use an outdated or already freed texture while
  loading or changing scenes. (#76, by MilqueAndToast)

## 0.2.14 (2026-12-22)

### Performance
- **Windows:** less stutter in battles, where Windows could stretch the game's very short waits to a millisecond or
  more. Off by default on PCs with 4 or fewer CPU threads, where it showed no clear benefit. `LARECOMP_SHORT_SLEEP=0`
  turns it off, `=1` on. (#71, by MilqueAndToast)
- More shaders are remembered between sessions, so places you've already visited stutter less after a restart. (#70, by
  MilqueAndToast)

### Settings
- **Native dynamic resolution** (Settings > Video, on by default, as on the Switch): the game lowers its own 3D
  resolution when the graphics card falls behind; now you can turn that off. It's always off while FSR 3, FSR 4, DLSS or
  XeSS is running, because it could stop FSR 3 from working. (#61, by MilqueAndToast)
- **F1 > Debug** (off by default): a simple or detailed performance overlay, and reports about stutters, saved with F8
  or automatically. (#58, by kajerwhom)

### Upscalers
- **Sharp menus and text** can now be used at outputs above 4K, if the graphics card supports it. (#68, by
  MilqueAndToast)

### Setup
- **DLC:** the start screen and Settings > Game files say when some packs are missing ("1 of 6 DLC packs"), and no
  longer count a pack folder without its `romfs` folder, which the game skips.

### Steam Deck / Proton
- Get AMD FSR, Get NVIDIA DLSS and Get Intel XeSS are greyed out and say that these downloads don't work there. Before,
  they failed when pressed. AMD FSR 1 needs no download.
- Settings > Game files now says that update checks don't work there and links to the release page, and the start
  screen no longer offers them. Before, the check failed as if you were offline.

### Log
- The log always starts with the version, and says when the Windows version runs under Wine or Proton. Before, the
  version only appeared when the update check ran.

### Linux (community-maintained)
- **AMD FSR 3** (3.1.6) upscaling and Native AA on supported graphics cards, without Windows DLLs or Wine. (#54, by
  MilqueAndToast)

## 0.2.13 (2026-12-16)

### Setup
- **Steam Deck / Proton:** the Windows version can now build the game code when running through Proton.
  Previously it could fail with `manifest_create Unexpected`. Tested under GE-Proton in a Linux virtual machine, not
  yet on a Steam Deck. (#50, by MilqueAndToast)

### Settings
- **Spanish (Latin America)** and **French (Canada)** are available for game text under Settings > Game > Language.
  (#64, by MilqueAndToast)

### Fixes
- **Vulkan:** Closing the game while it is still drawing is now handled more safely. (by MilqueAndToast)
- **Linux / Steam Deck (Mesa RADV):** fixed a crash when the first battle starts with Mesa 26.3.1. (#48, by
  MilqueAndToast)

### Linux (community-maintained)
- **Sharp menus and text** is available in Settings > Video. It draws supported menus, text and HUD at output
  resolution. (by MilqueAndToast)
- Settings > Video shows only the upscalers the Linux build has (None - Bilinear, Integer Scaling, AMD FSR 1), and
  Internal resolution sets the render size. (#54, by MilqueAndToast)

## 0.2.12 (2026-12-10)

### Display
- **Fullscreen with a chosen Output resolution** (Windows): the game now stays borderless at your desktop's
  resolution and fits the picture inside it, so the display no longer switches modes when you choose a size, Alt+Tab
  or press F11. Tested on AMD and NVIDIA. (by MilqueAndToast)

### Settings
- **Monastery NPC mesh detail** (Windows, Settings > Video, off by default): keeps Monastery characters on their
  most detailed model at a distance; applies after a restart, at little cost in our test. The game code is rebuilt
  once after updating. (by kajerwhom)

### Upscalers
- The yellow tile borders on battle maps are no longer dotted in the native-resolution anti-aliasing modes (DLAA,
  FSR 3 / FSR 4 Native AA, XeSS AA). (#41, by MilqueAndToast; DLAA checked on an RTX 4090 by loveandpiece36)
- **Windows:** with AMD FSR 1 selected, Settings > Video offers Get AMD FSR, so FSR 3 / 4 can be installed before
  choosing them. (by MilqueAndToast)

### Controls
- The start screen and the F1 menu follow your A and B face-button bindings for Confirm and Back. (#49, by
  MilqueAndToast)
- The on-screen keyboard follows your A and B face-button bindings for typing and deleting, and shows the buttons to
  press. (#49, by MilqueAndToast)

### Setup
- When the game code doesn't build, the start screen no longer always says to free up 2 GB: it says so only when the
  disk is full, names the compiler's cache problem seen under Wine / Proton (Steam Deck), and otherwise points to the
  log. (#50)

### Linux (community-maintained)
- The AppImage always keeps its game files, saves, settings and log in `~/.local/share/fe3hrecomp`, whichever folder
  it's started from. Before, starting it from a folder that held an `extracted` folder used that folder instead, so
  saves seemed to disappear or change. (#48)

## 0.2.11 (2026-12-08)

### Mods
- **Data patches in a mod's `exefs` folder** (`.ips` files, as for Atmosphere) are applied now, such as the ones some
  translations include. Patches that change the game's code still can't apply, and the log says which files were
  skipped. A mod with only an `exefs` folder can be switched on in the Mods tab. (reported and tested by da4vidpl)

### Controls
- **Menus with a controller:** the left stick moves the cursor one row at a time in the F1 menu too (it used to scroll
  the list), a held direction scrolls slower, and nothing stays "held" after closing the menu or changing a binding.
  (from the base project, LAS Recomp)

### Fixes
- Setting up the game files can no longer damage your own copy of the game when one of its files is open in
  another program: setup stops with an error instead. (from LAS Recomp)
- After one session with the test switch `LARECOMP_VK_BIG_CS=1`, the very large battle-effect shaders were built and
  used in every later session too, even with the switch off. Now they're only used while it's on. This was probably
  in 0.2.10 as well.
- Shader translation: jump tables are read further back and local memory is sized for some compute shaders.
  No visible change is expected; a few shaders are translated again once after updating.
- Buffer textures no longer request an image use some GPUs don't allow (reported by Vulkan's validation; no visible
  problem known). (by MilqueAndToast)
- From LAS Recomp: if the game code setup can't start with a Windows protection on, it retries with it off (seen on
  Windows on ARM).

### Linux (community-maintained)
- The AppImage also runs on CPUs without AVX2, choosing the right game code for the CPU. (by MilqueAndToast)

### For testers
- The very large battle-effect shaders can be built with test switches (`LARECOMP_SCF_BAR=1`, `LARECOMP_SCF_BRX=1`,
  `LARECOMP_SCF_DUP=1`, `LARECOMP_VK_BIG_CS=1`), all off by default. On NVIDIA they still take minutes and a lot of
  memory to build, so they stay off for now.
- New log and test switches: `LARECOMP_VK_PIPELINE_CACHE=0`, `LARECOMP_VK_SHADER_STATS=1`, `LARECOMP_DEPTH_CLAMP=1`,
  `LARECOMP_BUFTEX_LOG=1`, `LARECOMP_BRX_LOG=1`.

## 0.2.10 (2026-12-05)

### Settings
- On Windows, choose an **Output resolution** in Settings > Video and select **Apply resolution**.
  Choose **Automatic** for a resizable window or borderless fullscreen. In fullscreen with a chosen size, the
  display keeps that resolution while you Alt+Tab. (by MilqueAndToast)
- Adjust **Anisotropic Filtering** in Settings > Video while you play to keep paths and floors clearer
  at shallow viewing angles. (by MilqueAndToast)

### Upscalers
- **Sharper textures** at lower render resolutions with AMD FSR3/4, NVIDIA DLSS and Intel XeSS.
  If fine patterns shimmer in motion, launch with `LARECOMP_MIP_BIAS=0`. (by MilqueAndToast)
- **Sharp menus and text** now also works with AMD FSR 1, None - Bilinear and Integer Scaling: menus, dialogue
  and the HUD are drawn at your display's resolution whenever the game image is enlarged, and SMAA and Sharpening
  apply only to the game image. (by MilqueAndToast)

### Performance
- **Smoother battles from the second time on:** the battle-effect shaders that weren't kept before are now saved in
  the shader cache and built in advance at the next start, like the rest. Large effect shaders no longer hold up the
  frame for a moment while they're built. Tested on an AMD RX 9070, an RX 6800 XT and an NVIDIA RTX 3050 Ti.
- **The shaders are rebuilt once after updating**, so the first start stutters more than usual until they're done;
  it's back to normal from the second start. On some AMD cards this first time is much slower (on an RX 6800 XT,
  objects were missing for a while and the game paused for several seconds twice).

### Fixes
- From the base project, LAS Recomp: when a draw writes to game memory, copies of that memory kept for vertex data
  are now refreshed instead of going stale. No visible problem from this is known in FE3H.

### Download
- **Licences:** `licenses/README.txt` now also lists musl's software FMA, which the build for CPUs without AVX2
  includes.

### Log
- The log no longer shows `[pace] ... the game's 30 fps mode` lines: that leftover from the base project did nothing
  in FE3H and has been removed, with its `LARECOMP_PACE` and `LARECOMP_LOG_PACE` switches.
- `[fp16snap]` lines now name each fragment shader by its hash.

## 0.2.9 (2026-11-26)

### Compatibility
- **Older CPUs:** FE3H Recomp now runs on CPUs without AVX2 (for example Intel Core 2nd / 3rd generation, such as the
  i5-2400, or AMD before Ryzen). When it builds the game code it picks a version your CPU can run; on CPUs with AVX2
  nothing changes and the game code isn't built again. (by MilqueAndToast; issue #2, tested on an i5-2400 by
  Barthomero)

### Settings
- **Integer Scaling** (Settings > Video > Upscaler): shows the game at the largest whole-number zoom that fits the
  window, with black borders where needed, for sharp, even pixels. For example at 1440p, Internal resolution 50% is
  shown at exactly 2x. With Dynamic resolution, or when the picture is larger than the window, it scales smoothly as
  before. "Bilinear" is now called "None - Bilinear". (by MilqueAndToast)

### Upscalers
- **Intel XeSS** is now an upscaler option (Settings > Video). Like AMD FSR and NVIDIA DLSS, Intel's files aren't
  included: choose XeSS and use **Get Intel XeSS** to download them, then restart the game. Tested on AMD and NVIDIA
  GPUs; not yet on Intel Arc, so tell us how it runs there. (by MilqueAndToast)
- **Sharp menus and text** now also works on the title screen with AMD FSR 3, AMD FSR 4 and Intel XeSS (before,
  menus there stayed at the lower render resolution until the game had shown its first 3D scene). (by
  MilqueAndToast)
- **AMD FSR 4 chosen on a GPU that can't run it** (for example NVIDIA): the game now keeps running AMD FSR 3, and
  Settings again says "AMD FSR 4 needs a supported AMD Radeon GPU: FSR 3 is used instead." Before, FSR 3 ran for one
  frame and then the picture was only stretched, without any upscaler. Tested on an RTX 3050 Ti. (by MilqueAndToast)
- **Less shimmer on world overlays with temporal upscalers** (AMD FSR 3 / FSR 4, NVIDIA DLSS, Intel XeSS): effects
  drawn onto the 3D scene, such as the rings at units' feet on battle maps, now go through the upscaler with the
  scene and no longer shimmer at low internal resolutions. If you see overlays flicker or look wrong, the
  environment variable `LARECOMP_UPS_LATE_CUT=0` turns this off; please tell us in an issue. Tested on an AMD RX 9070
  with FSR 4 and on NVIDIA with DLSS and FSR 3. (by MilqueAndToast)

### Fixes
- **Game Files: "Only the update's files"** for a complete copy of the game when the chosen folder also held a `mods`
  folder (for example from an emulator): a mod's folder was taken for the game's own files.
- **Game Files: choosing FE3H Recomp's own `extracted` folder** said "No game files found in that folder". It now
  uses the game files already there (and builds the game code if needed), or says that it's FE3H Recomp's own copy.
- **Game Files: game files kept inside FE3H Recomp's `extracted` folder** (for example `extracted/My dump/exefs`) were
  refused with "No game files found in that folder". They're now set up like any other folder; only FE3H Recomp's own
  `exefs`, `romfs` and `dlc` folders there count as its own copy. (Reported in issue #25.)
- **Cyrillic letters** show on the start screen (folder and mod names were "??????") and in the name entry window,
  where names can now be typed in Cyrillic, e.g. with a Russian translation mod. They come from a font on your PC
  (Segoe UI on Windows, DejaVu Sans or Noto Sans on Linux). The controller's on-screen keyboard is still Latin letters
  only. (Reported in issue #25.)
- **Game files dumped to a FAT32 microSD card** (for example with NXDumpTool): the game's biggest file (6.9 GB) is
  stored there in two parts, which made the game hang right after Play. Setting up the game files now joins the parts
  by itself. If your game files were set up from such a dump before, the start screen now says so: set them up again
  from your dump. (Reported in issue #26.)
- **Linux, Steam Game Mode: crackling sound** on some handhelds (reported on a OneXFly F1 Pro). In Game Mode the game
  now plays sound through PulseAudio, which fixed it there, and falls back to the usual driver if that doesn't work.
  Not yet tested on the Steam Deck: if the sound is worse there, add the launch option
  `SDL_AUDIO_DRIVER=pipewire %command%` and tell us in an issue. (by MilqueAndToast; issue #15, tested by MakaiHanta)

## 0.2.8 (2026-11-23)

### Settings
- **Frame rate: 30 or 60** (Settings > Video). The game runs at 30 fps on the Switch; FE3H Recomp has always run it at
  60, and that stays the default. 30 can be steadier on slower PCs. The game plays at the same speed either way. It
  applies right away.

### Fixes
- **"The game code didn't build"** when part of FE3H Recomp itself is missing: the start screen no longer asks for
  2 GB of free space. It says which files are missing (the log names them), or that the download was extracted
  without its folders, which is the usual cause. (Reported in issue #13.)

### Download
- **Licences:** the download now has a `licenses` folder with the licence of every component it includes (and where
  to find their source), and Vulkan Memory Allocator is credited in `THIRD-PARTY-NOTICES.txt`. (Capstone's notice by
  MilqueAndToast.)
- Smaller fixes with no visible change, by MilqueAndToast: the Windows FFmpeg build no longer asks for an Opus decoder
  it can't include, the bundled compiler's runtime no longer contains paths from the build PC, Vulkan validation
  errors on some textures are gone, and the Linux launcher closes cleanly with Vulkan validation on.

## 0.2.7 (2026-11-21)

### Upscalers
- **Sharp menus and text** is now a setting: Settings > Video, under Upscaler quality (experimental, off by default),
  instead of the `LARECOMP_OUTPUT_UI=1` launch switch. It works right away, without a restart. With AMD FSR 3 / 4 or
  NVIDIA DLSS below Native it draws the game's menus, text and HUD at your display's resolution, so they stay sharp.
  (The switch still works and overrides the setting for that session.)

## 0.2.6 (2026-11-21)

Development is slowing down for the next few weeks. Issues and pull requests are still welcome, but replies will take
longer than usual.

### Fixes
- **NVIDIA DLSS after a crash:** if DLSS crashed and switched itself off, Settings > Video now offers **Set up
  NVIDIA DLSS again** under the Upscaler. It fetches DLSS's files again, rebuilds the bridge and tries DLSS once more
  from the next start; if it crashes again, it switches itself off again. Before, the only ways back were a driver
  update or deleting files by hand.
- **Flickering line along the bottom and right edges** with AMD FSR 3 / 4 or NVIDIA DLSS while the camera moves. At
  render sizes that aren't whole pixels (most upscaler quality levels, and AMD FSR 1 at 75% or Dynamic) the right-most
  column of the picture was also missing. The game's shaders are rebuilt once after updating, so the first start
  stutters more than usual.

### Upscalers
- **Sharper menus and text with AMD FSR 3 / 4 and NVIDIA DLSS (experimental, off by default):** below Native, menus,
  text and the HUD can be drawn at your display's resolution instead of the lower render resolution. To try it, start
  the game with `LARECOMP_OUTPUT_UI=1` set: in a batch file next to `fe3hrecomp.exe`, `set LARECOMP_OUTPUT_UI=1` on one
  line and `fe3hrecomp.exe` on the next; on the Steam Deck / Linux, launch options `LARECOMP_OUTPUT_UI=1 %command%`. Tested on AMD and
  NVIDIA; tell us how it looks on yours. (by MilqueAndToast)

### Settings
- **Output resolution** is shown in Video settings next to the size the game renders at, under Internal resolution
  and Upscaler quality. (by MilqueAndToast)

### Building
- `make dist` works in a folder whose path contains a space. (by Jack)

## 0.2.5 (2026-11-17)

### Fixes
- **Name entry with non-ASCII letters:** the default name now shows as the game gives it (it was "???" in Korean,
  for example), and the length limit counts letters, not bytes, so Korean names get all 6 characters. With the game
  in Korean, Hangul is taken from a font on your PC (Malgun Gothic on Windows). The controller's on-screen keyboard
  is still Latin letters only. (Reported with a fix in issue #3.)
- **Ctrl+V, Ctrl+C, Ctrl+X, Ctrl+A and Ctrl+Z** work in the name entry and the menu's text fields (Ctrl was never
  passed on to them).
- **Game files check:** besides the file count and sizes, the contents of the small files the game reads at start
  are now compared with a clean 1.2.0 copy. A copy that looked complete but was extracted wrongly made the game wait
  forever after Play; it now gets the "Not a clean 1.2.0 copy" warning on the start screen. If you see it, extract
  the game again from your own dump.

### Settings
- **Background dimming** (Video > Display, on by default): turn it off to see the game undimmed behind the menu,
  e.g. while comparing upscaler settings. (by Jack)
- **Move and resize the in-game Settings window** with the mouse: drag the title row to move it, a corner to resize
  it. The title row always stays on screen; the size and place last until the game is closed. (by Jack)

## 0.2.4 (2026-11-14)

### Upscalers (by Jack)
- **AMD FSR 3, AMD FSR 4 and NVIDIA DLSS** as Video > Upscaler choices (Windows), with **Upscaler quality** (Native,
  Quality, Balanced, Performance, Ultra Performance). Native is anti-aliasing only: DLAA with DLSS, Native AA with FSR.
  The default stays AMD FSR 1. If a temporal upscaler can't run or fails, the game falls back to FSR 1 by itself, and
  a crash guard keeps a faulting driver or DLL from taking the game down.
- **Get AMD FSR / Get NVIDIA DLSS:** the vendors' files can't be included, so the game fetches them for you. Pick
  FSR 3 / 4 or DLSS in Settings > Video and a row appears under it: it shows the vendor's licence, and if you accept,
  downloads the files from the vendor's GitHub page, checks them and puts them next to `fe3hrecomp.exe`. FSR 3 / 4
  work right away; DLSS (the game builds a small bridge to it, `fe3h-dlss.dll`, on your PC) after a restart.
  Nothing is downloaded unless you accept. The game itself contains no NVIDIA code.
- `--upscaler-overlay` shows the target and render sizes and which upscaler ran.
- **Known:** with FSR 3 / 4 or DLSS below Native, the game's menus and text are softer than with FSR 1, because the
  game draws them at the lower render size. To be addressed in a later version.

### Controllers
- **Rumble.** The controller vibrates when the game makes it rumble. Settings > Controls has Rumble (on by default)
  and Rumble intensity (25 / 50 / 75 / 100%). It stops while the menu is open or the window is in the background.
- **Several controllers:** the game follows the one you're using. Press a button on another connected controller and
  it takes over (prompts and rumble too); unplugging it falls back to another one.

### Fixes
- **A save that can't be written no longer crashes the game.** If the save folder is read-only or the disk is full,
  that save is skipped, your last good save is kept, and a warning says so once.
- **Crash dialog in plain words:** it says what kind of problem it was (graphics driver, Vulkan, out of memory,
  another version's files, the game's code) and what to try, above the details for a bug report.
- Movies release their memory properly when one ends or is skipped.
- amiibo: the game's amiibo check gets a proper "no amiibo" answer instead of a placeholder.

### Settings
- The pages have a margin inside their panel (rows and buttons no longer touch its left edge, the bindings table
  stops before the scrollbar), the panel reaches closer to the bottom, and the Controls tab's headings match the
  other tabs.

### For testers
- `LARECOMP_TEST_CRASH=<frame>:<segv|terminate|fatal>` crashes on purpose at that frame, to see the crash dialog.
- The log: `[rumble] unavailable: ...` once when a controller can't rumble; `[input] gamepad: <name> (switched)` when
  the game moves to another controller; `[save] SAVE FAILED ...` with the reason.

From LAS Recomp; thanks to peiikai and its contributors (gitarre1234rr5, hjqcan). The upscalers are Jack's
(ImJacksLackOfBeetus) work.

## 0.2.3 (2026-11-13)

### Start screen and menu
- **Sized for desktop resolutions.** Settings, Game Files, the update window and the in-game menu (F1) were about
  twice the size they needed at 1440p and above. Text now grows much more gently with the resolution; the Steam Deck
  and small windows keep their sizes. `LARECOMP_UI_SCALE` (e.g. `0.85` or `1.15`) makes it smaller or larger.
- **Update window:** its buttons fit the box again, it sits clear of the title, and its heading names the new version.
- Option descriptions are the same size as the options; headings no longer repeat the tab's name; the DLC section is
  one line (hover it for the content IDs); the button binding table's rows are shorter.

### Fixes
- **A quick tap on a controller button or key always reaches the game.** Very short presses (common with Bluetooth
  controllers) were sometimes missed, so a menu needed a second press.
- **Steam and launchers:** when FE3H Recomp has to restart itself at launch (Windows now and then puts something in
  the memory range the game needs), the first process now waits for the game instead of ending, so Steam no longer
  thinks the game closed. The log says why it restarted.
- **Game files setup on PCs with Control Flow Guard forced on** (Windows Security > Exploit protection): the tool that
  builds the game code is now started with it off, instead of stopping at about 10%. If Windows still stops it, the
  start screen says so instead of asking for free space.
- **GPUs without resizable BAR** (many NVIDIA cards, older AMD ones): uploads move to system memory when the GPU's
  small shared window fills up, instead of stopping the game with an out-of-memory error.
- **Shader cache:** the driver's pipeline cache is saved every few minutes while you play, not only when the game
  closes normally, so a crash no longer throws away the shaders built in that session.
- A rare hang waiting on the GPU (a fence that could name work that was never submitted) is fixed.

### For testers
- The log lists each GPU memory heap (size, budget, use) at start, a minute in and every 10 minutes, and when an
  allocation fails; and "[vk] pipeline cache: loaded / saved".
- Linux: `LARECOMP_WRITE_TRACKING=1` turns on page write tracking (Linux 6.7+; the vertex cache and faster texture
  checks); untested with FE3H so far. The game code setup on Linux no longer needs the system's C library headers
  (SteamOS).

Several of these come from LAS Recomp; thanks to peiikai and its contributors (huangjianqin, Maganra).

## 0.2.2 (2026-11-13)

### Fixes
- **AMD GPUs: memory use climbing in battles, and "The application was unable to start correctly (0xC000012D)" on
  16 GB PCs.** The very large battle-effect shaders made AMD's driver use more and more memory while it built them (up
  to ~14 GB extra within minutes of a battle). They're now skipped on every GPU, as on NVIDIA and the Steam Deck; a
  battle effect can miss a layer. `LARECOMP_VK_BIG_CS=1` builds them anyway. 0.2.1's thread fix was only part of
  this. Thanks to the player who kept reporting it with logs and screenshots.

### For testers
- On Windows the log now shows the game's memory commit every 10 seconds (`[mem]` lines), and how long each large
  shader took to build.

## 0.2.1 (2026-11-13)

### Updates
- **Updates from the start screen.** On first start, FE3H Recomp asks whether to check for new versions. If you say
  yes, it looks for the newest release each time it starts (only that request is sent, which carries your IP address
  and the version number) and offers it in the lower right corner. **Update now** downloads it, checks it against its
  published checksum, replaces the program files and restarts. Your game files, mods, saves, settings and cheats stay
  as they are. Change it any time in **Settings > Game files > Updates** (with **Check now**). From this version on;
  0.2.0 has to be updated by hand once.

### Fixes
- **"The application was unable to start correctly (0xC000012D)" after playing a while on PCs with 16 GB of RAM.**
  Every game thread reserved 256 MB of Windows' memory commit up front; with 40+ threads that filled the limit. Thread
  stacks now take memory only as they use it (commit size about half of before). Thanks to the player who reported
  it with a log and screenshots.
- **No more thin vertical line in dialogue boxes above 1x.** UI art at the edge of its texture picked up a colour
  from the texture's opposite edge at higher resolutions. `LARECOMP_EDGE_CLAMP=0` turns the fix off. Found and
  written by ImJacksLackOfBeetus.
- **Fewer repeated shader builds.** Pipelines for depth-only passes were built again for each earlier pass's colour
  formats, and the shader prewarm couldn't match them. Your existing shader cache is cleaned up once on first start.
- **Possible crashes or wrong textures after scene changes.** When the game freed a texture that was still listed in
  its texture tables, those entries pointed at freed memory. They're now emptied.
- **Folders with non-Latin names** (Cyrillic, CJK, some accents) for the game files or the program now work on Windows.
- **`fe3hrecomp.ini` edited in Notepad** now keeps its text settings (language, anti-aliasing...): Windows line
  endings broke them.
- **One crash dialog instead of two:** Windows' own "abort() has been called" box no longer follows ours.
- **The last three logs are kept** (`fe3hrecomp.1.log` to `.3.log`), so starting again doesn't overwrite the log of a
  problem.
- A small hitch every 2 seconds on Windows from writing the log is gone.

### Video
- **Smooth portrait edges** (Video tab, off by default): the diamond-shaped unit portraits on the battle map get a
  smooth edge instead of the small steps the game's own mask leaves (also on the Switch). Subtle; easiest to see at
  4K. Found and written by ImJacksLackOfBeetus.

### Other
- The release package now includes the licence notices of the code built into it (Ryujinx, FSR 1, SMAA, Dear ImGui)
  and FFmpeg's licence.
- Several of these fixes come from upstream LAS Recomp (peiikai and contributors).

## 0.2.0 (2026-11-13)

### Fixes
- **NVIDIA: blocky battle-map units and ground on the right side of the screen.** The game passes
  each pixel's position through half-precision math, which keeps no fraction from x = 1024 up; NVIDIA rounds those
  values where AMD truncates, so pairs of pixels collapsed into 2x2 blocks. Positions are now snapped
  so every GPU lands on the right pixel. `LARECOMP_FP16_SNAP=0` turns it off. Thanks to ImJacksLackOfBeetus, who
  found the cause and wrote the fix.
- **Sharper full-screen effects at 2x and above.** Lighting and later full-screen passes read the texel under each
  pixel instead of the middle of its block, so they keep the internal resolution. `LARECOMP_RSCF=0` turns it
  off. (ImJacksLackOfBeetus)
- The log names the language the game is given (`[settings] language: ...`), for mod and translation reports.

### Linux
- **AppImage packaging** (community-maintained, no support promised): `make appimage` builds
  `FE3H-Recomp-<version>-linux-<arch>.AppImage`; this release doesn't include a download. The data folder is now
  `~/.local/share/fe3hrecomp` and the log `fe3hrecomp.log` (no longer LAS Recomp's names). See docs/linux.md.
  (nvanadium1)

## 0.1.9 (2026-11-10)

### Mods
- **Data mods load from their own folders.** Put a mod in `mods/<name>/romfs/` next to the game files (the same
  layout as Yuzu / Ryujinx mods; a mod's files for a DLC pack in `mods/<name>/dlc/<content id>/romfs/`) and list its
  folder name in `mods/load_order.txt`, one per line, later lines winning. The game files themselves stay untouched.
  On the start screen, **Settings > Mods** lists the mods, turns them on and off, orders them, adds a mod's folder,
  names conflicts, and offers the English (US / UK) a translation needs.
  Mods that each ship their own update index are merged, and the log names conflicts between mods. Code mods (exefs)
  can't apply to the recompiled game. Tested with Fodlan Reborn (and its DLC patch) and a Russian translation.
- **English (UK) language.** The game has US and European English text; Settings > Language now offers both
  (English is now English (US)). Translation mods that replace the European English text, such as the Russian one,
  need English (UK).
- **Warning when the game files aren't a clean 1.2.0 copy** (extra or edited files, e.g. a mod installed into them),
  on the start screen and in the log. Mods belong in the mods folder instead.

### Performance
- **The frame limiter no longer keeps a CPU core at 100%.** The game waits for each frame by yielding in a loop, which
  kept one core fully busy. It now sleeps until just before the frame is due. On two Linux PCs crast1 reports a steady
  60 fps at 2x instead of the high 30s / mid 40s; on Windows (already at 60) frame rates are unchanged.
  `LARECOMP_LIMITER_SPIN=1` brings back the old wait. (MR !4, crast1)

### Linux
- **Sound effects no longer sound metallic on PipeWire.** PipeWire takes audio in large chunks, so the audio renderer
  made several frames at once and the game's own effects (echo, reverb) read their input a frame too late. With such
  devices, frames are now made at the audio clock; Windows and Proton are unchanged. The log's `[audren] device` line
  says which way is used (`paced 0` / `paced 1`). (MR !1, crast1)
- **Movies play.** Linux couldn't read a movie's file name, so every movie was skipped. (MR !3, crast1)

## 0.1.8 (2026-11-07)

### Fixes
- **NVIDIA: the game's memory use climbing to ~8 GB.** The very large battle-effect shaders that 0.1.7 started
  building made NVIDIA's driver use a lot of memory: on a 16 GB laptop, Windows ran out after about 20 minutes and
  froze on Alt+Tab. They're skipped again on NVIDIA (and other GPUs apart from AMD on Windows), as in 0.1.6; a battle
  effect can miss a layer there. `LARECOMP_VK_BIG_CS=1` builds them anyway.
- **DLC:** a pack folder holding an `.nsp` / `.nca` instead of the extracted files is left out (it hung the game at
  start), and the start screen removes the packs' old `romfs.bin` along with the base game's.

## 0.1.7 (2026-11-04)

### Controls
- **The soft reset (L + R + Start + Back) no longer opens the menu.** Back + Start opened this project's menu, so the
  game's soft reset kept getting caught by it. The combo now leaves the menu alone while L or R is held, and a new
  toggle (Controls > Controller > Back + Start opens this menu) turns it off entirely; F1, Esc and the controller's
  Home / Guide button still open the menu.

### Game files
- **The game data is no longer stored twice.** The setup copied your `romfs` folder and then built a `romfs.bin`
  image from it, the same data again. The game now reads the folder directly (ported from LAS Recomp, which made the
  same change), DLC included. The start screen deletes the old `romfs.bin` once your game files check out, and a DLC's
  old `romfs.bin` is deleted the first time the game looks for DLC. Nothing to set up again.

### Performance
- **Steam Deck: no more ~10 fps everywhere.** Some shaders read the game's memory directly, so the whole 3.2 GB of it
  was handed to the GPU driver as one block. The Deck's driver (also on Linux with an AMD GPU) re-checks every page of
  such a block each time work is sent to the GPU: ~22 ms each time, several times a frame. With that driver, and on
  AMD integrated GPUs on Windows, the memory is now handed over in 16 MB pieces, each the first time the game uses it,
  and only those pieces are checked (ported from LAS Recomp's approach). Other GPUs are unchanged.
  `LARECOMP_VK_GMEM_LAZY=1` turns the pieces on anywhere (for testing), `=0` off.

### Fixes
- **The battle map paths' fix, done the way the hardware does it.** 0.1.6 brought the dirt paths back by swapping the
  rows of the 2x2 pixel groups shaders compare. The actual mistake was elsewhere: shaders can ask which way is up, and we
  always answered as if the image's origin were at the bottom, while FE3H draws from the top. The answer is now right
  and the swap is gone; the paths look the same. A scan of every shader in the monastery and two battles found no
  other shader using these operations. `LARECOMP_QUAD_FLIP` is gone; `LARECOMP_YDIR=0` gives the old answer (no paths).
- **Battle effects: the very large compute shaders are built now** (some effects had been missing a layer). They were
  skipped because GPU drivers took minutes on them, if they finished at all; as structured code (0.1.5) the largest,
  almost 18,000 instructions, builds in under a quarter second. They're built on their own thread, so the first time an
  effect appears it can still miss a layer for a moment. `LARECOMP_VK_BIG_CS=0` skips them again. Not on the Steam
  Deck (or Linux with an AMD GPU) for now: its driver takes many seconds over each, and the game closed while it
  was building them. `LARECOMP_VK_BIG_CS=1` builds them there anyway.

### For testers
- Diagnostics from chasing NVIDIA's blocky battle-map units (not fixed yet): `LARECOMP_KIL_DEMOTE=1` (discarded pixels
  stay as helpers), `LARECOMP_TEX_LOD0=1` (textures read without mip selection) and `LARECOMP_NO_A2C=1` (no alpha to
  coverage; its use is logged as `[a2c]`). None of them changed the blocks on an RTX 3050 Ti, and neither did 32-bit
  depth (`LARECOMP_VK_D24=0`) or `LARECOMP_NAN_SCRUB=0`.
- The log names the graphics driver (`[vk] driver: ...`).

## 0.1.6 (2026-11-02)

Update by unzipping over your existing folder: no new game code setup needed. Shaders are translated again once after
updating, so expect some pop-in the first time you see each area.

### Image quality
- **Sharpening on every resolution, and a setting for it (Video > Sharpening: Off / Low / Default / High).** AMD FSR 1's
  sharpening used to run only after upscaling a lower internal resolution, so Match display, 2x and above reached the
  window unsharpened and looked softer than in emulators, which sharpen there too. It now also runs at 2x and above,
  where the image is shrunk to the window with an averaging filter instead of a single bilinear tap. At Match display
  Default still leaves the image unsharpened (character outlines looked jagged); Low and High sharpen there too.
- **150% and 200% internal resolution:** supersampling relative to your display (on a 1440p screen, 150% renders at
  2160p), shrunk to the window. The smoothest edges at any screen size, for GPUs with headroom; Match display has only
  SMAA, which FE3H's thin character outlines get past.

### Fixes
- **Battle maps: dirt paths and other ground decals are back.** The game paints them over the terrain in a full-screen
  pass that works out which way the ground faces from neighbouring pixels, and skips decals on surfaces facing away. Our
  shaders read those neighbours with the rows the wrong way up, so the ground seemed to face down and every decal was
  skipped (paths missing, terrain flatter than on hardware). `LARECOMP_QUAD_FLIP=0` goes back to the old behaviour.

### For testers
- `LARECOMP_QUAD_FLIP=0` goes back to the old quad swizzles (the ground decals disappear again).

## 0.1.5 (2026-11-02)

Update by unzipping over your existing folder: no new game code setup needed. Shaders are translated again once after
updating, so expect some pop-in the first time you see each area.

### Speed
- **Structured shader code is on by default.** Shaders are translated as normal if / loop code instead of one jump
  table, which keeps their branch stack out of slow memory: the battle lighting pass took about 1.8 ms instead of
  3.05 ms on an RX 9070. `LARECOMP_SCF=0` goes back to the jump table if a shader looks wrong.

### Fixes
- **NVIDIA GPUs: black squares over characters are gone.** A few shaders produced invalid numbers (NaN) on GPUs that
  flush tiny values to zero, and the game's blur effects spread each one into a black block. On those GPUs, shaders
  now write 0 instead (`[nan]` line in the log); `LARECOMP_NAN_SCRUB=0` turns it off.
- **NVIDIA GPUs: the hard shadow line across walls and floors is gone.** The character shadow pass works with
  half-precision numbers; far from the shadow map they overflowed to infinity on NVIDIA (AMD stops at the largest
  half value), which put everything past a certain plane in shadow. Overflowing halves now stop at the largest value
  on every GPU.

### Known issues
- **Some battle effects may be missing a layer:** a few very large compute shaders are still skipped.

### For testers
- `LARECOMP_NAN_SCRUB=find` cleans NaN / infinity in every fragment shader and names the shaders that produced them
  in the log (`[nan] fs <hash> ...`); `LARECOMP_NAN_SCRUB=1` cleans everywhere, `=<hash>[,<hash>...]` only the listed
  shaders, `=0` turns cleaning off.
- `LARECOMP_SCF_ONLY=<hash>[,<hash>...]` limits structured code to the listed shaders; `LARECOMP_SCF=0` turns it off.

## 0.1.4 (2026-11-01)

Update by unzipping over your existing folder: no new game code setup needed. Shaders are translated again once after
updating, so expect some pop-in the first time you see each area.

### Fixes
- **Faster battles:** the battle lighting shader spent most of its time converting half-precision numbers, which the
  shader translator did with a slow branching routine. A branchless version gives the same results bit for bit; on an
  RX 9070 the lighting pass went from about 5.6 ms to about 2.7 ms, roughly a quarter less GPU work per battle frame.
  Every shader that uses half-precision math benefits.
- **Steam Deck / Proton:** under Wine, page write tracking could make the renderer's submissions to the GPU very slow
  (about 28 ms each on one Deck, 4-7 fps even with resolution lowered). The renderer now measures this while running
  and switches tracking off when it slows things down; the log says so (`[vk] page write tracking off: ...`). The
  `LARECOMP_NO_WRITE_WATCH=1` launch option should no longer be needed; `LARECOMP_WRITE_WATCH=1` keeps tracking on.
- **Crash at start with the update's files only:** setting up from the 1.2.0 update on its own (without the base game)
  passed the checks and then crashed when starting. Setup now says "Only the update's files" and explains what to
  choose instead; an existing copy like that shows as not ready.
- **Crash at start with an empty DLC folder:** a DLC folder without its romfs data was still offered to the game,
  which then aborted. Such folders are now left out (and logged).

### Known issues
- **NVIDIA GPUs:** black squares can appear over characters, and a hard shadow line across walls and floors in the
  monastery. Under investigation.

### For testers
- `LARECOMP_SHADER_STATS=<hash>|all` logs instruction counts per shader.
- `LARECOMP_GLSL_OVERRIDE=<file>` builds a fragment shader from an edited copy of its translated GLSL (for timing
  experiments).
- `LARECOMP_GPUPROF_DRAWS=1` (with `LARECOMP_VK_PROF=1`) times every draw and lists the most expensive fragment
  shaders.
- `LARECOMP_SAVE_MSL=1` saves each translation variant of a shader in its own file.
- Shader local memory is now sized from the shader header instead of a fixed 256 words.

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
