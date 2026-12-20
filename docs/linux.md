# FE3H Recomp on Linux (x86-64, aarch64)

Status: builds and runs natively on Linux x86-64 (Vulkan), with your own game files. The AppImage is built in Ubuntu
22.04 containers and carries everything it needs to recompile the game's code on your machine; no Wine or Proton is
involved. aarch64 is **experimental**: cross-compiled, its start screen checked under emulation, the game itself
untested on real hardware - community reports decide (see "Testing on ARM" below).

**The Linux build is community-maintained.** The project owner can't test it and can't promise support for it; Linux
bug reports need someone on Linux to reproduce them.

## Running the AppImage

    chmod +x FE3H-Recomp-<version>-linux-x86_64.AppImage
    ./FE3H-Recomp-<version>-linux-x86_64.AppImage

Needs: a distribution with glibc 2.35 or newer (Ubuntu 22.04, Debian 12, Fedora 36, Arch, ...), a Vulkan 1.3 driver
(Mesa RADV / ANV / NVK / Turnip / Asahi Honeykrisp, or NVIDIA's) and, on x86-64, an x86-64-v2 or newer CPU.
The start screen asks for the folder holding your own copy of the game (version 1.2.0, `exefs/` and `romfs/`) and
sets it up.

**Set up game files** copies your files and then recompiles the game from them with the bundled generator and a native
Linux Zig. That is a one-time job (about 15 minutes on a 12-thread machine, most of it compiling; longer with fewer
cores). On x86-64 the app uses v3 game code (`fe3hgame.so`) when the CPU and OS support it and v2 code
(`fe3hgame-v2.so`) otherwise. Both libraries can stay next to the copied files. Your own files aren't changed.
Setup needs about 2 GB free while it works, plus the space for the game files themselves (about 12 GB).

Everything the app writes lives in `~/.local/share/fe3hrecomp` (`$XDG_DATA_HOME/fe3hrecomp`): game files
(`extracted/`), the built game code (`fe3hgame.so` or `fe3hgame-v2.so` with its `.id` file), saves, settings
(`fe3hrecomp.ini`), shader caches and imported fonts. Started without a terminal, the log is
`~/.local/share/fe3hrecomp/fe3hrecomp.log` (from a terminal it prints there instead). `LARECOMP_DATA_ROOT=<dir>` uses
another folder.

Controllers work as on the other systems (SDL3's gamepad support, bundled): Xbox, PlayStation (DualShock 4,
DualSense), Switch Pro / Joy-Con, 8BitDo and other pads through the kernel's drivers, plugged in or paired while the
game runs; the button prompts follow the controller. For SDL's own drivers (rumble, LEDs and gyro on PlayStation /
Switch pads) the user needs access to `/dev/hidraw*`, which most distributions give with Steam's udev rules
(`steam-devices`, or Steam installed); without them the controller still works through the kernel driver. Started from
Steam with Steam Input on, the game sees Steam's virtual Xbox controller (Xbox prompts).

If the AppImage won't start with a FUSE error, install your distribution's `fuse3` package (the AppImage runtime needs
`fusermount3`), or run it as `./FE3H-Recomp-<version>-linux-x86_64.AppImage --appimage-extract-and-run`.

**DLC:** put each pack's extracted romfs in `extracted/dlc/<content id>/romfs/` in the data folder (the same layout as
on Windows). The start screen shows how many packs it found.

**Mods:** they go in `extracted/mods/` in the data folder (`~/.local/share/fe3hrecomp/extracted/mods/` for the
AppImage), next to the game files as on Windows; Settings > Mods on the start screen lists them.

### Audio: metallic / robotic sound effects
Source builds from before the renderer pacing fix (see "Differences" below) can play hollow, metallic sound effects on
PipeWire; `SDL_AUDIO_DEVICE_SAMPLE_FRAMES=256` works around it. AppImages include the fix and need nothing.

## Building from source

The x86-64 source build targets v3 by default. You can build for a v2 CPU with `make GENARCH=-march=x86-64-v2`.
The AppImage detects the target automatically. Set `LARECOMP_FORCE_X86_64_V2=1` when launching the AppImage
to test its v2 game code on a v3 CPU.

Ubuntu / Debian packages (other distributions: the same libraries under their names; SDL3 3.2 or newer):

    sudo apt install clang lld make pkg-config python3-venv libsdl3-dev libavformat-dev libavcodec-dev \
        libavutil-dev libswscale-dev libvulkan-dev libshaderc-dev libvulkan-memory-allocator-dev glslc vulkan-tools

Then from the repo root:

    python3 -m venv tools/venv && tools/venv/bin/pip install lz4 capstone unicorn
    make -j         # the start screen only (no game code yet): set up the game files there, or put extracted/ here
    make gen        # once: recompile the game from your own game files
    make -j         # -> build/fe3hrecomp and the game code library build/fe3hgame.so

Run `./build/fe3hrecomp` from the repo root: with `extracted/` in the starting folder it uses that folder for
everything (dev mode) instead of `~/.local/share/fe3hrecomp`.

`ARCH` picks the target, separately from the OS: the generated code differs per arch (aarch64 runs the guest's
FP/SIMD as inline asm, like Apple Silicon; x86-64 lowers it to C with `-march=x86-64-v3`, like Windows). `make gen`
passes the matching `--simd`. A cross build (`ARCH=aarch64` on an x86-64 machine, `SYSROOT=<arm64 root filesystem>`)
keeps its own `generated-aarch64/` and `build/aarch64/`. Distributions that name shaderc's library
`libshaderc_shared.so` need `SHADERC=-lshaderc_shared`.

## AppImages

Needs git, make and podman, and for aarch64 QEMU user emulation with binfmt (`sudo apt install git make podman
qemu-user qemu-user-binfmt`). Everything else is built in the containers. On Windows, WSL2 with Ubuntu 24.04 works
the same way (`wsl --install -d Ubuntu-24.04`); clone into the Linux home folder, not `/mnt/c` (slow, and Windows Git
may turn the scripts' line endings into CRLF). Step by step: README, "Making the Linux AppImage".

    make appimage                # this machine's arch -> build/dist/FE3H-Recomp-<version>-linux-<arch>.AppImage
    make appimage ARCH=aarch64   # cross-compiled from x86-64
    make appimages               # both

Everything is built in Ubuntu 22.04 containers (`tools/linux/Containerfile`), so the result runs on glibc 2.35+:
SDL3, an LGPL-only FFmpeg (only the movie codecs, as on Windows / macOS) and shaderc from pinned sources
(`tools/linux/build_deps.sh`), then the game against them (`tools/linux/package.sh`). aarch64 is cross-compiled in
the amd64 container against the arm64 image's root filesystem (`build/linux/aarch64/sysroot`). The game code generator
helper (`tools/linux/gen_helper.sh`, PyInstaller) is frozen in a container of its own arch.

The AppImage holds `fe3hrecomp`, `lasgen/` (the game code generator), `zig/` (the native Linux compiler), `gamelib-src/`
(the headers and entry file the game code is compiled against), the window icon and the start screen font. Not
bundled: glibc, libstdc++, the Vulkan loader and the GPU drivers (always the system's). No game files, game code or
fonts.

`make smoketest` checks an AppImage on this machine in three launches: setup from this checkout's `extracted/` (the
game code built with the bundled generator and compiler), the start screen, and the game itself (title screen). It
needs `extracted/` in the checkout and `python3` with Pillow for the screenshot check. The result is
`build/smoke/report.txt`; exit status 0 means ready for release.

## Differences from Windows / Proton

- The game code is built **natively**: the bundled `zig` compiles `fe3hgame.so` on your machine. No Wine is involved,
  so the Wine limitation that stops Windows self-building recomps (`NtLockFile`) does not apply.
- Platform layer `runtime/platform/linux.c`: the guest window is one read/write mapping (`MAP_NORESERVE`); crashes
  are caught with `sigaction` on an alternate stack.
- The HLE / service / reset tables are ELF sections found through the linker's `__start_` / `__stop_` symbols.
- Renderer: the Windows Vulkan backend unchanged.
- Upscalers: Bilinear, Integer Scaling, AMD FSR 1, and native MIT-licensed AMD FSR 3 (3.1.6, compiled from AMD
  FidelityFX SDK v2.4.0 MIT sources — no Windows DLLs or Wine required; built automatically for AppImages, or run
  `tools/linux/build_fsr3.sh` before `make` for source builds; pass `LINUX_FSR3=0` to disable).
- Without the user's Switch fonts the game text uses DejaVu Sans (TrueType; the game's font engine can't use CFF
  fonts such as Noto Sans CJK).
- Pages: 4K and 16K kernels (Asahi) work; 64K-page kernels (some ARM servers) are not supported.
- Audio renderer pacing (`renderer_tick`, runtime/services/audio.c): frames are rendered at the audio clock, one per
  frame's time (5 ms), not back to back whenever SDL's queue is below target. PipeWire takes 1024-frame periods, so
  each pull drained ~5 renderer frames, rendered in one burst; the game's own effects (aux send / return rings of 4
  frames per lap) got no time to run between them and their returns were read a lap (20 ms) stale, a comb filter:
  the metallic sound above. ~10 ms periods (WASAPI on Windows; Wine's PulseAudio driver, so the Windows build under
  Proton) drained 2 frames at a time, within the ring. Frames still go back to back while the queue is below half its
  target (startup, a stall). The log's `[audren] device` line says which way is used (`paced 0` / `paced 1`).
- Movies play: the Linux platform layer now reads the movie's file name (before, every movie was skipped).

## Testing on ARM (aarch64): what to report
The aarch64 AppImage is experimental: built on x86-64, only its start screen has run (emulated): reports from real hardware
(Asahi Linux, Snapdragon laptops, Raspberry Pi 5 and other boards) are what tells whether it works. Please include:

1. **Distribution and kernel**: `cat /etc/os-release | head -3; uname -r; getconf PAGESIZE`
2. **GPU and Vulkan driver**: `vulkaninfo --summary` (package `vulkan-tools`); at least the devices section with
   `deviceName`, `driverName` and `driverInfo`.
3. **What happened**: start screen? extraction? in game? where it stopped, any visual problems (screenshots help).
   With a controller: its model, and whether it works (the log names it: `[input] gamepad: ...`).
4. **The log**: `~/.local/share/fe3hrecomp/fe3hrecomp.log` (or the terminal output when started from a terminal).
   A crash writes `*** signal ...` and a backtrace there; attach the whole file.
5. **A crash backtrace with gdb** when the log's isn't enough:

       ./FE3H-Recomp-<version>-linux-aarch64.AppImage --appimage-extract    # -> squashfs-root/
       cd ~/.local/share/fe3hrecomp
       gdb -batch -ex 'handle SIGSEGV nostop noprint pass' -ex run -ex 'thread apply all bt 20' \
           --args ~/squashfs-root/usr/bin/fe3hrecomp > gdb.txt 2>&1

   (Adjust the `squashfs-root` path to where you extracted it. The game itself uses SIGSEGV for memory watches, hence
   the `handle` line; a real crash still ends in the backtrace. Attach `gdb.txt`.)
