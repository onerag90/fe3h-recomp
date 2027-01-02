"""Run the real cheat VM on a small synthetic module. No game files or fixed mappings."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

runtime = Path(__file__).resolve().parents[1] / "runtime"
harness = r"""
#include <assert.h>
#include "hle.h"
static unsigned char image[256];
#undef MAIN_BASE
#undef GUEST_LO
#undef GUEST_HI
#define MAIN_BASE ((uint64_t)(uintptr_t)image)
#define GUEST_LO MAIN_BASE
#define GUEST_HI (MAIN_BASE + sizeof image)
#include "hle/cheatvm.c"

Module g_modules[4];
int g_nmodules;
static int polls;
uint64_t input_buttons_now(void) { polls++; return 0; }
const char *gamelib_path(void) { return "test"; }
const char *rt_data_root(void) { return "."; }
const GameLibTarget *gamelib_target(void) { abort(); }
bool gamebuild_available(void) { return false; }

int main(int argc, char **argv) {
    if (argc > 1) { // The launcher reads the list while main is still unknown.
        assert(cheatvm_count() > 0);
        cheatvm_set(0, true);
        assert(g_provisional);
    }
    g_modules[0] = (Module){.name="main", .base=MAIN_BASE, .size=sizeof image,
        .text_size=32, .ro_off=64, .ro_size=32, .data_off=128, .data_size=64, .data_file_size=16};
    g_nmodules = 1;
    cheatvm_boot();
    assert(!polls && !g_provisional);
    if (argc == 1) { assert(cheatvm_count() == 0); return 0; }
    if (!strcmp(argv[1], "skip")) {
        assert(!g_ncode);
        for (int i = 0; i < sizeof image; i++) assert(!image[i]);
        return 0;
    }
    for (int boot = 0; boot < 2; boot++) {
        assert(image[64] == 2 && image[143] == 3 && !image[65] && !image[66]);
        assert(rd(MAIN_BASE + 88, 8) == 0x1122334455667788ull);
        assert(cheat_word(MAIN_BASE + 4) == 22 && !cheat_word(MAIN_BASE + 8));
        assert(polls == boot);
        image[64] = 0;
        cheatvm_frame();
        assert(image[64] == 2 && image[65] == 4 && image[66] == 5);
        assert(cheat_word(MAIN_BASE + 8) == 33 && polls == boot + 1);
        cheatvm_reset_code();
        memset(image, 0, sizeof image);
        if (!boot) cheatvm_boot();
    }
}
"""
with tempfile.TemporaryDirectory(prefix="cheatvm-") as tmp:
    root = Path(tmp)
    src = root / "test.c"
    exe = root / "test.exe"
    src.write_text(harness)
    subprocess.run([*shlex.split(os.getenv("CC", "cc")), "-I", str(runtime), "-pthread",
                    "-D_FILE_OFFSET_BITS=64", str(src), "-o", str(exe)], check=True)
    subprocess.run([exe], cwd=root, check=True)
    (root / "test.cheats").write_text("4 b\n4 16\n8 21\nhook c\n")
    cheats = root / "cheats.txt"
    cheats.write_text("""[Toggle]
01000000 00000041 00000004
04000000 00000008 00000021
{First}
08000000 00000058 11223344 55667788
01000000 00000040 00000001
04000000 00000004 0000000B
{Last}
01000000 00000040 00000002
01000000 0000008F 00000003
04000000 00000004 00000016
{Mixed}
01000000 00000042 00000005
80000001
20000000
""")
    subprocess.run([exe, "run"], cwd=root, check=True)
    for tail in ("04100000 00000000", "04010000 00000040", "04000100 00000040",
                 "04000001 00000040", "04000000 0000005F", "04000000 00000090",
                 "03000000 00000040", "04000000 0000000C", "04000000 00000010",
                 "02000000 00000004", "04000000 00000001", "04000000", "08000000 00000059 11223344",
                 "01000000 00000042 ignored"):
        cheats.write_text("{Skip}\n01000000 00000040 00000001\n" + tail + " 0000000B\n")
        subprocess.run([exe, "skip"], cwd=root, check=True)
