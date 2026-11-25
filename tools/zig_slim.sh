#!/bin/bash
# usage: tools/zig_slim.sh <game code flags>: the Windows release's compiler, build/zig-slim/ (shipped as zig/), made
# from tools/fetch_zig.sh's build/zig/. The full zig compiles the MinGW C runtime and its own runtime library from
# ~4000 source files on the player's machine at the first link; here they are built once, ahead of time, and only
# what building the game code reads is kept:
#   zig.exe, lib/std/std.zig (how zig finds its lib folder), the headers the game code and the DLSS bridge include
#   (from the compiler's dependency lists of probes; the bridge: runtime/dlss/sys.h), rt/ = the runtime libraries a
#   `zig cc -shared` link uses and rt/link.rsp = that link's flags and libraries (runtime/gamebuild.c and
#   runtime/addons.c link with `zig lld-link @rt/link.rsp -LIBPATH:rt`).
# Checked at the end: a probe compiled and linked with the slim copy and an empty cache builds nothing from source;
# with NVIDIA's SDK in third_party/DLSS, fe3h-dlss.dll is also built the way Get NVIDIA DLSS builds it (not shipped).
set -euo pipefail
cd "$(dirname "$0")/.."
Z=build/zig
O=${ZIG_SLIM_OUT:-build/zig-slim}
W=$O-work OA=$PWD/$O
[ -x $Z/zig.exe ] || { echo "tools/fetch_zig.sh first (the compiler)"; exit 1; }
rm -rf $O $W
mkdir -p $W/cache $O/lib/std $O/rt
# Keep the library path in the same namespace as the checkout, including when it is on a mapped build drive.
export ZIG_LIB_DIR="$(cygpath -w "$PWD/$Z/lib")"
export ZIG_GLOBAL_CACHE_DIR="$(cygpath -w "$PWD/$W/cache")" ZIG_LOCAL_CACHE_DIR="$(cygpath -w "$PWD/$W/cache")"
mkdir -p $W/tmp
export TMPDIR="$(cygpath -w "$PWD/$W/tmp")" TMP="$(cygpath -w "$PWD/$W/tmp")" TEMP="$(cygpath -w "$PWD/$W/tmp")"  # (MSYS's /c/... TMPDIR: not for zig)
flags=()  # (the game code's flags as gamebuild.c add_cflags passes them to zig)
for f in "$@"; do
    case $f in -march=*) c=${f#-march=}; flags+=("-mcpu=${c//-/_}") ;; *) flags+=("$f") ;; esac
done
cpu=()  # (the CPU the runtime is built for: the game's, never this machine's - zig builds its libc and compiler_rt
for f in "${flags[@]}"; do case $f in -mcpu=*) cpu+=("$f") ;; esac; done  # for the link's target CPU, native if none)
fma_src=
if [[ "${cpu[*]}" == "-mcpu=x86_64_v2" ]]; then fma_src=tools/gamelib_fma.c; fi

# 1. the headers: what the generated C (cpu.h, simd.h) and tools/gamelib_entry.c include
printf '#include "cpu.h"\n#include "simd.h"\n' > $W/probe.c
$Z/zig.exe cc "${flags[@]}" -Iruntime -c $W/probe.c -o $W/probe.o -MD -MF $W/probe.d
$Z/zig.exe cc "${flags[@]}" -Iruntime '-DGAMELIB_ID="0"' -c tools/gamelib_entry.c -o $W/entry.o -MD -MF $W/entry.d
fma_deps=()
if [[ -n "$fma_src" ]]; then
    $Z/zig.exe cc "${flags[@]}" -c "$fma_src" -o $W/fma.o -MD -MF $W/fma.d
    fma_deps+=("$W/fma.d")
fi
printf '#include "sys.h"\n' > $W/dlss.c  # (the bridge, compiled as runtime/addons.c does it)
$Z/zig.exe cc -O2 -fno-sanitize=undefined -Iruntime/dlss -c $W/dlss.c -o $W/dlss.o -MD -MF $W/dlss.d
n=0
for h in $(cat $W/probe.d $W/entry.d $W/dlss.d "${fma_deps[@]}" | tr ' ' '\n' | tr -d '\r' | sed -nE 's|^(.*/)?build/zig/lib/|lib/|p' | sort -u); do
    mkdir -p "$O/$(dirname "$h")"
    cp "$Z/$h" "$O/$h"
    n=$((n + 1))
done
cp $Z/zig.exe $Z/LICENSE $O/
cp $Z/lib/std/std.zig $O/lib/std/

# 2. the runtime: a probe DLL importing from the exe, linked the way the full zig does it (-v: its lld-link line)
# Pass -s on the Zig link that builds the runtime inputs, so they don't embed build-workspace debug paths.
printf 'LIBRARY lasrecomp.exe\nEXPORTS\nprobe_host\n' > $W/host.def
printf 'void probe_host(void);\n__declspec(dllexport) void probe(void) { probe_host(); }\n' > $W/dll.c
if [[ -n "$fma_src" ]]; then
    printf '__declspec(dllexport) double probe_fma(double x, double y, double z) { return __builtin_fma(x, y, z); }\n' >> $W/dll.c
fi
ZA=$PWD/$Z/zig.exe
(cd $W && "$ZA" dlltool -d host.def -l host.a -m i386:x86-64 && "$ZA" cc "${flags[@]}" -c dll.c -o dll.o &&
    "$ZA" cc "${cpu[@]}" -s -shared -o probe.dll dll.o host.a -v 2> link.log) || { echo "tools/zig_slim.sh: probe link failed ($W/link.log)"; exit 1; }
line=$(grep '^lld-link ' $W/link.log | tail -1 | tr -d '\r')
[ -n "$line" ] || { echo "tools/zig_slim.sh: no lld-link line in $W/link.log"; exit 1; }
: > $O/rt/link.rsp
for t in $line; do
    case $t in
        lld-link) ;;
        -OUT:*|-PDB:*|-PDBALTPATH:*|-DEBUG|-IMPLIB:*) ;;  # (gamebuild.c: -OUT; no debug info, no import library)
        -*) echo "$t" >> $O/rt/link.rsp ;;
        *ubsan_rt*) ;;  # (the sanitizer runtime of an unoptimized link: the game code is built with -O1)
        *.lib|*.obj)
            if [[ $t == *cache* ]]; then  # (paths relative to the folder the probe linked in)
                p=$(cygpath -u "$t"); [[ $p == /* ]] || p=$W/$p
                cp "$p" $O/rt/
                basename "$p" >> $O/rt/link.rsp
            fi ;;
    esac
done
echo "-NOIMPLIB" >> $O/rt/link.rsp

# 3. check: the probe again with the slim copy and an empty cache
rm -rf $W/cache2
export ZIG_LIB_DIR="$(cygpath -w "$OA/lib")"
export ZIG_GLOBAL_CACHE_DIR="$(cygpath -w "$PWD/$W/cache2")" ZIG_LOCAL_CACHE_DIR="$(cygpath -w "$PWD/$W/cache2")"
$O/zig.exe cc "${flags[@]}" -Iruntime -c $W/probe.c -o $W/probe2.o
$O/zig.exe cc "${flags[@]}" -Iruntime '-DGAMELIB_ID="0"' -c tools/gamelib_entry.c -o $W/entry2.o
fma_objs=()
if [[ -n "$fma_src" ]]; then
    $O/zig.exe cc "${flags[@]}" -c "$fma_src" -o $W/fma2.o
    fma_objs+=(fma2.o)
fi
(cd $W && "$OA/zig.exe" lld-link "@$(cygpath -w "$OA/rt/link.rsp")" "-LIBPATH:$(cygpath -w "$OA/rt")" \
    -OUT:probe2.dll dll.o host.a "${fma_objs[@]}") || { echo "tools/zig_slim.sh: the slim zig's link failed"; exit 1; }
# the DLSS bridge with the slim copy, as runtime/addons.c builds it (only where NVIDIA's SDK was fetched)
$O/zig.exe cc -O2 -fno-sanitize=undefined -Iruntime/dlss -c runtime/dlss/msvc_shim.c -o $W/msvc_shim.o
if [ -f third_party/DLSS/include/nvsdk_ngx.h ]; then
    $O/zig.exe cc -O2 -fno-sanitize=undefined -Iruntime/dlss -Ithird_party/DLSS/include -c runtime/dlss/fe3h_dlss.c \
        -o $W/fe3h_dlss.o
    (cd $W && "$OA/zig.exe" lld-link -OUT:fe3h-dlss.dll fe3h_dlss.o msvc_shim.o \
        "$(cygpath -w "$PWD/../../third_party/DLSS/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib")" "@$(cygpath -w "$OA/rt/link.rsp")" \
        "-LIBPATH:$(cygpath -w "$OA/rt")" -NODEFAULTLIB:MSVCRT -NODEFAULTLIB:OLDNAMES -NODEFAULTLIB:msvcprt \
        -NODEFAULTLIB:uuid.lib) || { echo "tools/zig_slim.sh: the slim zig's DLSS bridge link failed"; exit 1; }
    echo "fe3h-dlss.dll links with the slim zig ($W/fe3h-dlss.dll: a check, not shipped)"
fi
# no AVX-512 in the runtime: built for an AVX-512 build machine, it would fault on players' PCs without it
# (suspected cause of an illegal instruction inside fe3h-dlss.dll on the RTX 3050 Ti laptop, 2026-11-14)
if objdump -d $O/rt/*.lib $O/rt/*.obj 2>/dev/null | grep -q '%zmm'; then
    echo "tools/zig_slim.sh: the runtime in $O/rt uses AVX-512: it must be built for the game's CPU (${cpu[*]:-none given})"; exit 1
fi
built=$(find $W/cache2 -name '*.lib' | wc -l)
[ "$built" = 0 ] || { echo "tools/zig_slim.sh: the slim zig still built $built libraries"; exit 1; }
echo "build/zig-slim: $n headers, $(ls $O/rt | wc -l) runtime files, $(find $O -type f | wc -l) files, $(du -sh $O | cut -f1)"
