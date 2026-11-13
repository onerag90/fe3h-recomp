## FE3H Recomp 0.2.0

The blocky battle-map units on NVIDIA GPUs are fixed, and full-screen effects look sharper above 1x.

**Updating:** unzip over your existing `FE3H Recomp` folder (your game files, saves, settings and caches stay). You don't need to run the game code setup again. The first start rebuilds the shaders, so it takes a little longer than usual.

### NVIDIA: blocky units fixed
On NVIDIA GPUs, units, ground and water on the battle map could look blocky, mostly on the right side of the screen. The game stores each pixel's position at a precision that loses detail from the middle of a 1080p screen onward, and NVIDIA rounds those values differently from AMD. Positions are now adjusted so every GPU lands on the right pixel. Thanks to ImJacksLackOfBeetus, who found the cause and wrote the fix, and to everyone who reported it with screenshots.

Tested on an RTX 3050 Ti at 1x. If you still see blocky areas, especially at 2x or above, please report it with your log and a screenshot.

### Sharper effects at 2x and above
Lighting and other full-screen effects now keep the internal resolution instead of working in 1080p-sized blocks, so edges and thin details are sharper when rendering above 1x. Also by ImJacksLackOfBeetus.

### Smaller changes
- The log now names the game's language (`[settings] language: ...`), which helps with translation reports. Reminder: translations that replace the European English text, such as the Russian one, need **Settings > Game > Language** set to **English (UK)**. The Mods page offers to switch it for you.
- Project links now point to the project's new home, https://git.onerag90.de/recomps/fe3h-recomp. Issues opened on the old GitLab page couldn't be moved; if yours is still open, please open it again there.

### Linux (building from source)
Thanks to nvanadium1, the source now builds a Linux AppImage (`make appimage`), and the Linux data folder and log use FE3H Recomp's own names. There's no AppImage download yet; the Linux build is community-maintained.

### Known issues
- **On NVIDIA GPUs and the Steam Deck, a battle effect can be missing a layer,** because the largest effect shaders are skipped there.
- **Above 1x internal resolution a thin vertical line can show in dialogue boxes;** it's in the game's art.

### Reporting a problem
Attach `fe3hrecomp.log` from the program's folder using the bug report form. It holds no game code. If mods are on, say which ones.
