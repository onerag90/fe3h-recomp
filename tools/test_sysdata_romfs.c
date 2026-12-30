// romfs_layout_zeros (runtime/romfs_build.c) against romfs_layout of a real folder holding the same files, all
// zeros: header, tables and file offsets must match byte for byte. (services/sysdata.c serves the former to the game
// as a stand-in for system data.) make test-sysdata-romfs
#include "romfs_build.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#define MKDIR(p) mkdir(p, 0755)
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static void one(const char *tmp, const char *const *names, const uint64_t *sizes, int n) {
    char dir[512];
    snprintf(dir, sizeof dir, "%s/case%d", tmp, n);
    MKDIR(dir);
    for (int i = 0; i < n; i++) {
        char p[700];
        snprintf(p, sizeof p, "%s/%s", dir, names[i]);
        FILE *f = fopen(p, "wb");
        for (uint64_t k = 0; k < sizes[i]; k++) fputc(0, f);
        fclose(f);
    }
    RomfsLayout a, b;
    char why[256];
    CHECK(romfs_layout(dir, &a, why, sizeof why), "romfs_layout %s: %s", dir, why);
    CHECK(romfs_layout_zeros(names, sizes, n, &b, why, sizeof why), "romfs_layout_zeros: %s", why);
    CHECK(!memcmp(a.header, b.header, sizeof a.header), "%d files: headers differ", n);
    CHECK(a.size == b.size, "%d files: size %llu vs %llu", n, (unsigned long long)a.size, (unsigned long long)b.size);
    CHECK(a.tables_off == b.tables_off && a.tables_size == b.tables_size, "%d files: tables at %llx+%llx vs %llx+%llx", n,
          (unsigned long long)a.tables_off, (unsigned long long)a.tables_size, (unsigned long long)b.tables_off,
          (unsigned long long)b.tables_size);
    if (a.tables_size == b.tables_size) CHECK(!memcmp(a.tables, b.tables, a.tables_size), "%d files: tables differ", n);
    CHECK(a.nfiles == b.nfiles, "%d files: %d vs %d files", n, a.nfiles, b.nfiles);
    for (int i = 0; i < a.nfiles && i < b.nfiles; i++)
        CHECK(a.files[i].start == b.files[i].start && a.files[i].size == b.files[i].size, "%d files: file %d placed differently", n, i);
    romfs_layout_free(&a);
    romfs_layout_free(&b);
}

int main(int argc, char **argv) {
    const char *tmp = argc > 1 ? argv[1] : "build/test_sysdata_romfs_tmp";
    MKDIR(tmp);
    const char *n1[] = {"version.dat"};
    const uint64_t s1[] = {4};
    one(tmp, n1, s1, 1);
    const char *n3[] = {"0.txt", "common.txt", "version.dat"};
    const uint64_t s3[] = {0, 37, 4};
    one(tmp, n3, s3, 3);
    const char *n20[20];
    uint64_t s20[20];
    char buf[20][16];
    for (int i = 0; i < 20; i++) snprintf(buf[i], sizeof buf[i], "f%02d.bin", i), n20[i] = buf[i], s20[i] = (uint64_t)i * 7;
    one(tmp, n20, s20, 20);
    RomfsLayout x;
    char why[256];
    const char *bad[] = {"b", "a"};
    const uint64_t bs[] = {1, 1};
    CHECK(!romfs_layout_zeros(bad, bs, 2, &x, why, sizeof why), "unsorted names accepted");
    const char *slash[] = {"a/b"};
    CHECK(!romfs_layout_zeros(slash, bs, 1, &x, why, sizeof why), "a name with '/' accepted");
    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    printf("sysdata romfs checks passed\n");
    return 0;
}
