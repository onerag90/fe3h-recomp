FE3H Recomp: licences of the bundled components
================================================

FE3H Recomp's own code is under the MIT licence (LICENSE, next to fe3hrecomp.exe). Its source:
https://git.onerag90.de/recomps/fe3h-recomp

The release also ships the components below, unmodified, under their own licences. This folder holds their licence
texts; a few are elsewhere in the release, as noted. Where a licence asks for the source, it is at the link given.
If a link stops working, ask on the issue page and we will provide that source. The scripts that fetch and build
them (pinned versions, checksums) are in our repository: tools/build_deps_windows.sh, tools/lasgen.spec and the
Makefile's gen-helper target. The DLLs from MSYS2 trace back to https://packages.msys2.org, which links each
package's source.

Next to fe3hrecomp.exe
- FFmpeg 9.0.2 (avcodec, avformat, avutil, swscale DLLs): LGPL 2.1 or later - ../FFmpeg-LGPL-2.1.txt.
  Source: https://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz (built by tools/build_deps_windows.sh in our repository).
- GNU libiconv 1.19 (libiconv-2.dll): LGPL 2.1 or later - the same licence text as ../FFmpeg-LGPL-2.1.txt.
  Source: https://ftp.gnu.org/gnu/libiconv/ (the binary is MSYS2's: https://github.com/msys2/MINGW-packages).
- SDL 3.4.18 (SDL3.dll): zlib licence - SDL3-LICENSE.txt. Source: https://github.com/libsdl-org/SDL
- shaderc (libshaderc_shared.dll), with glslang 16.3.0 and SPIRV-Tools inside it: Apache 2.0 and the licences listed
  in glslang's - shaderc-LICENSE.txt, glslang-LICENSE.txt, SPIRV-Tools-LICENSE.txt.
  Source: https://github.com/google/shaderc, https://github.com/KhronosGroup/glslang,
  https://github.com/KhronosGroup/SPIRV-Tools
- GCC runtime 16.2.0 (libstdc++-6.dll, libgcc_s_seh-1.dll): GPL 3 with the GCC Runtime Library Exception 3.1 -
  GCC-COPYING3.txt, GCC-COPYING.RUNTIME.txt. Source: https://gcc.gnu.org (binaries from MSYS2's gcc package:
  https://github.com/msys2/MINGW-packages).
- winpthreads (libwinpthread-1.dll), part of mingw-w64: winpthreads-COPYING.txt.
  Source: https://github.com/mingw-w64/mingw-w64
- Fonts: Baloo 2 and EB Garamond, SIL Open Font License - ../Baloo2-OFL.txt, ../EBGaramond-OFL.txt.
- Code built into fe3hrecomp.exe (Ryujinx, FSR 1, SMAA, Dear ImGui, Vulkan Memory Allocator): ../THIRD-PARTY-NOTICES.txt.

The game code generator (lasgen folder)
A separate program that FE3H Recomp runs to build the game code from the player's own files: our generator (tools/*.py
in our repository, MIT) packaged with PyInstaller, with what it needs. The GPL of some of its parts (PyInstaller's
bootloader, Unicorn) applies to this program; its source is our repository plus those projects' published sources:
- PyInstaller 6.22.3 (its bootloader): GPL 2 with the bootloader exception - PyInstaller-COPYING.txt.
  Source: https://github.com/pyinstaller/pyinstaller/tree/v6.22.3
- Python 3.12.9 (python312.dll, its standard library): PSF licence - Python-LICENSE.txt. Inside it: libffi 3.4.4
  (libffi-LICENSE.txt) and bzip2 1.0.8 (bzip2-LICENSE.txt). Source: https://github.com/python/cpython/tree/v3.12.9
  VCRUNTIME140.dll / VCRUNTIME140_1.dll: Microsoft's Visual C++ runtime, redistributed under Microsoft's terms.
- Unicorn 2.1.4 (unicorn.dll): GPL 2 - Unicorn-COPYING.txt, Unicorn-CREDITS.txt.
  Source: https://github.com/unicorn-engine/unicorn/tree/2.1.4
- Capstone 5.0.9 (capstone.dll): BSD 3-clause, with code from LLVM - Capstone-LICENSE.txt, Capstone-LLVM-LICENSE.txt.
  Source: https://github.com/capstone-engine/capstone/tree/5.0.9
- python-lz4 4.4.5: BSD 3-clause - lasgen/_internal/lz4-4.4.5.dist-info/licenses/LICENSE.

The compiler (zig folder): Zig, MIT - ../zig/LICENSE. Source: https://github.com/ziglang/zig

The game code build files (gamelib-src folder)
Our source files for the game code, compiled on the player's PC. One of them comes from another project:
- Software FMA from musl (gamelib_fma.c, used by the game code built for CPUs without AVX2): musl's MIT licence, with
  code from FreeBSD (BSD 2-clause) - ../gamelib-src/MUSL-FMA-LICENSE.txt. Adapted from the musl sources bundled with
  Zig 0.17.0. Source: https://musl.libc.org
