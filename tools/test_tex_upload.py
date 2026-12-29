#!/usr/bin/env python3
"""Host CPU unit tests for Vulkan copy_buffer_to_texture() deferred-upload and bloom-barrier helpers.

Extracts and compiles the real cbt_try_defer() and cbt_bloom_needs_barrier() functions directly from
runtime/nvn/vulkan/exec.c so the tests exercise production code rather than a duplicate copy.
"""
import os
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
EXEC_C = ROOT / "runtime/nvn/vulkan/exec.c"


def extract_between(text: str, start_marker: str, end_marker: str) -> str:
    i = text.index(start_marker)
    j = text.index(end_marker, i)
    return text[i:j]


TEST_HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

__EXTRACTED_HELPERS__

static uint64_t simulate_flush_missing(uint32_t levels, uint32_t eff_layers, uint64_t skip_mask) {
    uint64_t uploaded = 0;
    for (uint32_t ly = 0; ly < eff_layers; ly++) {
        for (uint32_t lv = 0; lv < levels; lv++) {
            uint32_t bit = ly * levels + lv;
            if (skip_mask && bit < 64 && ((skip_mask >> bit) & 1ull)) continue;
            if (bit < 64) uploaded |= 1ull << bit;
        }
    }
    return uploaded;
}

static void test_cbt_try_defer(void) {
    /* 1. Single-mip full overwrite completes immediately without deferring */
    bool deferred = false, completed = false;
    uint64_t mask = 0;
    assert(cbt_try_defer(false, 1, 1, 0, 0, 1, true, &deferred, &mask, &completed));
    assert(!deferred && completed && mask == 0);

    /* 2. Multi-mip (5 levels) full overwrites stay deferred until all 5 arrive */
    deferred = false; mask = 0;
    for (int lv = 0; lv < 4; lv++) {
        assert(cbt_try_defer(false, 5, 1, lv, 0, 1, true, &deferred, &mask, &completed));
        assert(deferred && !completed);
    }
    assert(cbt_try_defer(false, 5, 1, 4, 0, 1, true, &deferred, &mask, &completed));
    assert(!deferred && completed && mask == 0);

    /* 3. Early sample after mips 0..2 flushes only uncovered mips 3..4 */
    deferred = false; mask = 0;
    for (int lv = 0; lv < 3; lv++)
        assert(cbt_try_defer(false, 5, 1, lv, 0, 1, true, &deferred, &mask, &completed));
    assert(deferred && !completed);
    assert(simulate_flush_missing(5, 1, mask) == ((1ull << 3) | (1ull << 4)));

    /* 4. Partial sub-rect on mip 1 after whole mip 0 triggers flush; mask keeps mip 0 covered */
    deferred = false; mask = 0;
    assert(cbt_try_defer(false, 5, 1, 0, 0, 1, true, &deferred, &mask, &completed));
    assert(!cbt_try_defer(false, 5, 1, 1, 0, 1, false, &deferred, &mask, &completed));
    assert(deferred && !completed);
    assert(simulate_flush_missing(5, 1, mask) == 0x1Eull);

    /* 5. Cubemap (6 layers x 2 mips = 12 subresources) across batch + single-layer calls */
    deferred = false; mask = 0;
    assert(cbt_try_defer(false, 2, 6, 0, 0, 6, true, &deferred, &mask, &completed));
    assert(deferred && !completed);
    for (uint32_t ly = 0; ly < 5; ly++) {
        assert(cbt_try_defer(false, 2, 6, 1, ly, 1, true, &deferred, &mask, &completed));
        assert(deferred && !completed);
    }
    assert(cbt_try_defer(false, 2, 6, 1, 5, 1, true, &deferred, &mask, &completed));
    assert(!deferred && completed && mask == 0);

    /* 6. Exactly 64 subresources (8 levels x 8 layers) works without UB on 1ull << 64 */
    deferred = false; mask = 0;
    for (int lv = 0; lv < 8; lv++) {
        assert(cbt_try_defer(false, 8, 8, lv, 0, 8, true, &deferred, &mask, &completed));
        assert(completed == (lv == 7));
    }
    assert(!deferred && completed && mask == 0);

    /* 7. >64 subresources, already-uploaded, negative level, or out-of-range layer fall back safely */
    deferred = false; mask = 0;
    assert(!cbt_try_defer(false, 8, 9, 0, 0, 1, true, &deferred, &mask, &completed));
    assert(!cbt_try_defer(true, 1, 1, 0, 0, 1, true, &deferred, &mask, &completed));
    assert(!cbt_try_defer(false, 4, 1, -1, 0, 1, true, &deferred, &mask, &completed));
    assert(!cbt_try_defer(false, 4, 1, 4, 0, 1, true, &deferred, &mask, &completed));
    assert(!cbt_try_defer(false, 4, 6, 0, 5, 2, true, &deferred, &mask, &completed));
    assert(!cbt_try_defer(false, 4, 6, 0, 0, 0, true, &deferred, &mask, &completed));
}

static void test_cbt_bloom_needs_barrier(void) {
    bool batch = false;
    uint64_t bloom = 0;

    /* First copy in a batch always emits a barrier */
    assert(cbt_bloom_needs_barrier(&batch, &bloom, 0x1000, 0, 0, 6) == true);
    assert(batch && bloom != 0);

    /* Overlapping single-layer write into layer 3 of the same (image, level) MUST emit a barrier */
    assert(cbt_bloom_needs_barrier(&batch, &bloom, 0x1000, 0, 3, 1) == true);

    /* Exact repeat MUST emit a barrier */
    assert(cbt_bloom_needs_barrier(&batch, &bloom, 0x1000, 0, 3, 1) == true);

    /* A -> B -> A repeat MUST emit a barrier on the second A */
    batch = false; bloom = 0;
    assert(cbt_bloom_needs_barrier(&batch, &bloom, 0x2000, 0, 0, 1) == true);
    (void)cbt_bloom_needs_barrier(&batch, &bloom, 0x3000, 0, 0, 1);
    assert(cbt_bloom_needs_barrier(&batch, &bloom, 0x2000, 0, 0, 1) == true);

    /* >32 layers forces a barrier and resets batch cleanly */
    batch = true; bloom = 0x55;
    assert(cbt_bloom_needs_barrier(&batch, &bloom, 0x4000, 0, 0, 33) == true);
    assert(!batch && bloom == 0);
}

int main(void) {
    test_cbt_try_defer();
    test_cbt_bloom_needs_barrier();
    printf("PASS: production cbt_try_defer() + cbt_bloom_needs_barrier() invariants\n");
    return 0;
}
"""


def main():
    exec_text = EXEC_C.read_text(encoding="utf-8")
    helpers = extract_between(
        exec_text,
        "static bool cbt_try_defer(",
        "static void copy_buffer_to_texture(",
    )
    src_text = TEST_HARNESS.replace("__EXTRACTED_HELPERS__", helpers)
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "test.c"
        exe = Path(td) / ("test.exe" if os.name == "nt" else "test")
        src.write_text(src_text, encoding="utf-8")
        subprocess.run(["clang", "-O2", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
