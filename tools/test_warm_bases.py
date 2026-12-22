"""Check Vulkan base-program persistence without a GPU or game files."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "runtime/nvn/vulkan/exec.c").read_text(encoding="utf-8")
slots = source[source.index("static uint64_t pair_hash("):source.index("static bool warm_seen_add(")]
bases = source[source.index("static void warm_program("):source.index("// At the first draw:")]
test = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>

#define WARM_PROGS 8
typedef struct { bool warm, base_recorded; uint64_t xh[2]; } Prog;
typedef struct { uint64_t vxh, fxh; Prog *p; uint32_t vs_out_mask; } WarmProg;
static WarmProg warm_progs[WARM_PROGS];
static int nwarm_progs;
static bool maxwell_vs_raw_attribs, disabled;
static bool warm_off(void) { return disabled; }
""" + slots + bases + r"""
int main(void) {
    Prog base = {.xh = {1, 2}}, copy = base, missing = {.xh = {1, 3}};
    disabled = true;
    warm_note_base(&base);
    assert(!nbases);
    disabled = false;
    warm_note_base(&base);
    warm_note_base(&base);
    warm_note_base(&copy);
    warm_note_base(&missing);
    assert(nbases == 2);
    vk_save_warm_bases();

    nbases = 0;
    bases_dirty = false;
    warm_program(warm_prog_slot(1, 4, true), 7); // the variant
    maxwell_vs_raw_attribs = true;
    warm_load_bases();
    assert(!nbases);
    maxwell_vs_raw_attribs = false;
    warm_load_bases();
    assert(nbases == 1 && bases_dirty && nwarm_progs == 2);
    WarmProg *w = warm_prog_slot(1, 2, false);
    assert(w && w->vs_out_mask == 7 && w->p->warm && w->p->xh[1] == 2);
    assert(!warm_prog_slot(1, 3, false));

    // Already in the regular cache on a later launch.
    nbases = 0;
    warm_load_bases();
    assert(!nbases && nwarm_progs == 2);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    directory = Path(tmp)
    (directory / "cache/xlat").mkdir(parents=True)
    (directory / "cache/xlat/0000000000000002.bin").touch()
    src = directory / "base.c"
    src.write_text(test, encoding="utf-8")
    exe = directory / ("base.exe" if os.name == "nt" else "base")
    subprocess.run([*shlex.split(os.environ.get("CC", "clang")), str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], cwd=directory, check=True, timeout=5)
