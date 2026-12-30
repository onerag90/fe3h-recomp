// Unit tests for romfs_check_clean() (runtime/romfs_build.c) and dirty-romfs crash explanations
// (runtime/crash_explain.c) using synthetic directories and stubbed module/symbol lookups: no game data.
//   make test-romfs-crash
#include "platform.h"
#include "romfs_build.h"
#include "rt.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#define MKDIR(p) mkdir((p), 0755)
#endif

static int fails;
#define CHECK(c, ...)                                                                      \
    do {                                                                                   \
        if (!(c)) {                                                                        \
            fails++;                                                                       \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                           \
            fprintf(stderr, __VA_ARGS__);                                                  \
            fprintf(stderr, "\n");                                                         \
        }                                                                                  \
    } while (0)

// Stubs for runtime/crash_explain.c
const char *rt_host_fn_name(uint64_t pc, uint64_t *offset) {
    if (offset) *offset = 0;
    return pc == 0x1000 ? "f_70007dd550" : NULL;
}

bool plat_module_name(uint64_t pc, char *out, size_t n) {
    if (pc == 0x2000) {
        snprintf(out, n, "C:\\Windows\\System32\\nvoglv64.dll");
        return true;
    }
    return false;
}

static void mk(const char *root, const char *rel) {
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", root, rel);
    for (char *c = p + strlen(root) + 1; *c; c++) {
        if (*c == '/') {
            *c = 0;
            MKDIR(p);
            *c = '/';
        }
    }
}

static void put(const char *root, const char *rel, const char *data) {
    mk(root, rel);
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", root, rel);
    FILE *f = fopen(p, "wb");
    if (f) {
        fwrite(data, 1, strlen(data), f);
        fclose(f);
    }
}

static void test_romfs(const char *tmp) {
    char dir[512], why[200];

    // 1. Non-existent directory
    snprintf(dir, sizeof dir, "%s/does_not_exist", tmp);
    CHECK(!romfs_check_clean(dir, why, sizeof why), "missing dir should fail");
    CHECK(strstr(why, "can't read the game data") != NULL, "unexpected why: %s", why);

    // 2. Wrong file count AND missing DATA0.bin: must report both, not short-circuit on count
    snprintf(dir, sizeof dir, "%s/missing_data0", tmp);
    MKDIR(dir);
    put(dir, "extra.txt", "hi");
    CHECK(!romfs_check_clean(dir, why, sizeof why), "missing DATA0 + wrong count should fail");
    CHECK(strstr(why, "romfs/DATA0.bin is missing") != NULL, "missing DATA0 not reported: %s", why);
    CHECK(strstr(why, "1 files in romfs, a clean 1.2.0 copy has 3696") != NULL, "count not reported: %s", why);

    // 3. Wrong file count AND wrong-size/wrong-hash DATA0.bin: must report both
    snprintf(dir, sizeof dir, "%s/bad_data0", tmp);
    MKDIR(dir);
    put(dir, "DATA0.bin", "not-real-data0");
    put(dir, "extra.txt", "hi");
    CHECK(!romfs_check_clean(dir, why, sizeof why), "bad DATA0 + wrong count should fail");
    CHECK(strstr(why, "romfs/DATA0.bin differs from a clean 1.2.0 copy") != NULL, "bad DATA0 not reported: %s", why);
    CHECK(strstr(why, "2 files in romfs, a clean 1.2.0 copy has 3696") != NULL, "count not reported: %s", why);

    // 4. Split FAT32 archive directory takes precedence
    snprintf(dir, sizeof dir, "%s/split_dir", tmp);
    MKDIR(dir);
    put(dir, "DATA1.bin/00", "part0");
    put(dir, "DATA1.bin/01", "part1");
    CHECK(!romfs_check_clean(dir, why, sizeof why), "split dir should fail");
    CHECK(strstr(why, "romfs/DATA1.bin is split into parts") != NULL, "split dir not reported: %s", why);
}

static void test_crash_case(const char *mode) {
    char out[1600];
    const char *dirty = "romfs/DATA1.bin differs from a clean 1.2.0 copy; 3706 files in romfs, a clean 1.2.0 copy has 3696";

    if (!strcmp(mode, "--crash-clean")) {
        rt_crash_note_dirty_romfs(NULL);
        rt_crash_fault("access violation", 0x8, 0x1000);
        rt_crash_explain(out, sizeof out, "fe3hrecomp.log");
        CHECK(strstr(out, "The game crashed") != NULL, "missing heading: %s", out);
        CHECK(strstr(out, "not a problem with your game files or PC") != NULL, "clean message changed: %s", out);
    } else if (!strcmp(mode, "--crash-dirty")) {
        rt_crash_note_dirty_romfs(dirty);
        rt_crash_fault("access violation", 0x8, 0x1000);
        rt_crash_explain(out, sizeof out, "fe3hrecomp.log");
        CHECK(strstr(out, "The game crashed") != NULL, "missing heading: %s", out);
        CHECK(strstr(out, dirty) != NULL, "missing dirty reason: %s", out);
        CHECK(strstr(out, "extracted/dlc") != NULL, "missing DLC backup note: %s", out);
        CHECK(strstr(out, "If it still crashes on a clean copy, please report it") != NULL,
              "missing conditional report wording: %s", out);
        CHECK(strstr(out, "not a problem with your game files") == NULL, "must not exonerate dirty files: %s", out);
        CHECK(strstr(out, "Log file:\nfe3hrecomp.log") != NULL, "missing log path: %s", out);
    } else if (!strcmp(mode, "--terminate-dirty")) {
        rt_crash_note_dirty_romfs("3706 files in romfs, a clean 1.2.0 copy has 3696");
        rt_fatal_msg("get_terminate called\n");
        rt_crash_explain(out, sizeof out, "fe3hrecomp.log");
        CHECK(strstr(out, "couldn't recover from") != NULL, "missing heading: %s", out);
        CHECK(strstr(out, "3706 files in romfs") != NULL, "missing dirty reason: %s", out);
        CHECK(strstr(out, "extracted/dlc") != NULL, "missing DLC backup note: %s", out);
        CHECK(strstr(out, "If it still crashes on a clean copy, please report it") != NULL,
              "missing conditional report wording: %s", out);
        CHECK(strstr(out, "not a problem with your game files") == NULL, "must not exonerate dirty files: %s", out);
    } else if (!strcmp(mode, "--gpu-dirty")) {
        rt_crash_note_dirty_romfs(dirty);
        rt_crash_fault("access violation", 0x0, 0x2000);
        rt_crash_explain(out, sizeof out, "fe3hrecomp.log");
        CHECK(strstr(out, "Your graphics driver crashed") != NULL, "GPU crash should stay GPU crash: %s", out);
    } else {
        CHECK(false, "unknown mode: %s", mode);
    }
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--romfs")) {
        MKDIR(argv[2]);
        test_romfs(argv[2]);
    } else if (argc == 2) {
        test_crash_case(argv[1]);
    } else {
        fprintf(stderr, "usage: %s --romfs <tmp-dir> | --crash-clean | --crash-dirty | --terminate-dirty | --gpu-dirty\n",
                argv[0]);
        return 2;
    }
    if (!fails) printf("test_romfs_crash (%s): ok\n", argv[1]);
    return fails ? 1 : 0;
}
