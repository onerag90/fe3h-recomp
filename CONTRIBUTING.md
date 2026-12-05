# Contributing

This is a personal fork of [LAS Recomp](https://github.com/peiikai/LASRecomp) for *Fire Emblem: Three Houses*,
shared as-is. Issues and pull requests about running *Three Houses* are welcome here; anything about LAS Recomp
itself or *Link's Awakening* belongs [upstream](https://github.com/peiikai/LASRecomp).

## The one hard rule: no Nintendo files

Nothing owned by Nintendo may ever be committed or attached to an issue or pull request:

- no copies of the game in any form, and no DLC
- no extracted game files (`extracted/`), no generated code (`generated/`), no fonts
- no game assets of any kind: textures, models, music, movies, text, level files
- no logs, dumps or captures that contain recompiled game code or shader sources made from it

Screenshots and short clips of the game in bug reports are fine.

## Reporting a problem

Open an issue at https://git.onerag90.de/recomps/fe3h-recomp/issues. The bug report template is filled in for you: it
asks for your hardware, what happened, and `fe3hrecomp.log` from the program's folder (the session that just ended;
attach it before playing again). For a question, pick the "Question" template instead.

## Pull requests and testing

This is a spare-time project, and the maintainer doesn't re-test every pull request on several PCs. The testing comes
with the pull request: say what you tested it on, and what you couldn't test.

- **New options are off by default.** Defaults match the original game; enhancements are something players turn on.
  An opt-in change is merged after review plus your own test on your hardware.
- **Changes every player gets by default** (rendering, presentation, timing, default settings) need testing on both
  AMD and NVIDIA before they're merged. If you only have one, say so: another contributor or a test build covers the
  other.
- **Changes to the game's own logic or timing** (hand-written patches in `tools/patches.py`) need long play sessions
  in the areas they touch, compared with the current build. Patches must fall back to the stock code when the game
  build or instruction doesn't match, not stop the build.
- **Linux-only changes** are reviewed but can't be tested by the maintainer; the Linux build is community-maintained.
- **Keep pull requests small:** one change each. A large one is easier to review split into parts.
- **Rebase on the current `fe3h` branch** before asking for review.

## Licence of contributions

FE3H Recomp is under the MIT License (see `LICENSE`). By opening a pull request, or posting code in an issue for it
to be used, you agree that your contribution is released under that licence and may be included, changed and shipped
with the project. Only send code you wrote yourself or code under an MIT-compatible licence, and say where any
borrowed code comes from. Contributors are credited in the CHANGELOG.
