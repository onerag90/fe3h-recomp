// Unit tests for Native dynamic resolution policy, INI persistence, and per-frame synthetic counter ticks.
#include "settings.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Minimal stubs for linking runtime/settings.c standalone.
void fe3h_debug_configure(void) {}
const char *const g_tunic_colours[N_TUNIC_COLOURS] = {"Default", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12"};
const char *const g_heart_colours[N_HEART_COLOURS] = {"Default", "1", "2", "3", "4", "5", "6", "7", "8"};
bool cheatvm_settings_load(const char *key, const char *val) { (void)key; (void)val; return false; }
void cheatvm_settings_save(FILE *f) { (void)f; }
void bind_settings_load(const char *key, const char *val) { (void)key; (void)val; }
void bind_settings_save(FILE *f) { (void)f; }

static void reset_defaults(void) {
    g_settings.upscaler = UPSCALE_SHARP;
    g_settings.res_mode = 1;
    g_settings.output_ui = false;
    g_settings.native_dynamic_res = true;
}

static void test_policy_matrix(void) {
    reset_defaults();
    assert(g_settings.native_dynamic_res == true);
    const int requested[] = {UPSCALE_FSR3, UPSCALE_FSR4, UPSCALE_DLSS, UPSCALE_XESS, UPSCALE_FSR1};
    for (size_t i = 0; i < sizeof requested / sizeof *requested; i++) {
        g_settings.upscaler = requested[i];
        for (int mask = 0; mask < 8; mask++) {
            g_settings.output_ui = (mask & 1) != 0;
            g_settings.res_mode = (mask & 2) ? RES_DYNAMIC : 1;
            bool enabled = (mask & 4) != 0;
            g_settings.native_dynamic_res = enabled;
            assert(settings_native_dynamic_res_active(UPSCALE_FSR1) == enabled);
            assert(settings_native_dynamic_res_active(UPSCALE_BILINEAR) == enabled);
            assert(settings_native_dynamic_res_active(requested[i]) == (enabled && requested[i] == UPSCALE_FSR1));
            assert(!settings_native_dynamic_res_active(UPSCALE_FSR3)); // FSR 4 -> FSR 3 fallback
            assert(g_settings.native_dynamic_res == enabled);
        }
    }
    reset_defaults();
}

static void test_counter_transitions(void) {
    NativeDrsCounterState st = {0};
    uint64_t out1 = 0, out2 = 0, out3 = 0;

    // Frame 0 (first frame ever): synthetic path returns non-zero 1 ms step in 614.4 MHz Switch GPU ticks.
    assert(settings_native_drs_counter_tick(&st, 0, 10000000ull, true, &out1) == true);
    assert(out1 == 10000000ull);
    assert(settings_native_drs_counter_tick(&st, 0, 99999999ull, true, &out2) == true);
    assert(out2 - out1 == NATIVE_DRS_SYNTHETIC_STEP_TICKS);
    assert(out2 > out1);
    // Convert delta to ms as Switch GPU clock (614.4 MHz): must be exact 1.0 ms (> 0 and < 16 ms).
    double ms = (double)(out2 - out1) * 625.0 / 384.0 / 1e6;
    assert(ms > 0.999 && ms < 1.001);
    assert(settings_native_drs_counter_tick(&st, 0, 123456789ull, true, &out3) == true);
    assert(out3 - out2 == NATIVE_DRS_SYNTHETIC_STEP_TICKS);

    // Mid-frame Off -> On toggle on frame 1: latched synthetic for whole frame 1, real on frame 2.
    assert(settings_native_drs_counter_tick(&st, 1, 20000000ull, true, &out1) == true);
    assert(settings_native_drs_counter_tick(&st, 1, 25000000ull, false, &out2) == true);
    assert(out2 - out1 == NATIVE_DRS_SYNTHETIC_STEP_TICKS);
    assert(settings_native_drs_counter_tick(&st, 2, 30000000ull, false, &out1) == false);
    assert(settings_native_drs_counter_tick(&st, 2, 35000000ull, false, &out2) == false);

    // Mid-frame On -> Off toggle on frame 3: latched real for whole frame 3, synthetic on frame 4.
    assert(settings_native_drs_counter_tick(&st, 3, 40000000ull, false, &out1) == false);
    assert(settings_native_drs_counter_tick(&st, 3, 45000000ull, true, &out2) == false);
    assert(settings_native_drs_counter_tick(&st, 4, 50000000ull, true, &out1) == true);
    assert(settings_native_drs_counter_tick(&st, 4, 90000000ull, true, &out2) == true);
    assert(out2 - out1 == NATIVE_DRS_SYNTHETIC_STEP_TICKS);
}

static bool file_contains(const char *path, const char *needle) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    return strstr(buf, needle) != NULL;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--check-load")) {
        int expect = atoi(argv[2]);
        settings_load();
        assert((int)g_settings.native_dynamic_res == expect);
        return 0;
    }

    test_policy_matrix();
    test_counter_transitions();

    // Persistence round-trip via LARECOMP_SETTINGS.
    const char *path = getenv("LARECOMP_SETTINGS");
    if (path && *path) {
        reset_defaults();
        // Saving with a blocking upscaler active must still persist the saved preference (1), not forced Off (0).
        g_settings.upscaler = UPSCALE_FSR3;
        g_settings.native_dynamic_res = true;
        settings_save();
        assert(file_contains(path, "native_dynamic_resolution = 1\n"));

        // Saving explicit Off persists 0.
        g_settings.upscaler = UPSCALE_FSR1;
        g_settings.native_dynamic_res = false;
        settings_save();
        assert(file_contains(path, "native_dynamic_resolution = 0\n"));

        // Reloading that file restores false.
        g_settings.native_dynamic_res = true;
        settings_load();
        assert(g_settings.native_dynamic_res == false);
    }

    puts("test_native_drs: OK");
    return 0;
}
