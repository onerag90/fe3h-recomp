"""Exercise Vulkan texture lifetime on the CPU, without a game, GPU or Vulkan SDK.

Run python3 tools/test_texture_lifetime.py with a pthreads C compiler (CC defaults to clang).
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

nvn = Path(__file__).resolve().parents[1] / "runtime/nvn"


def section(file, start, end, *, after=False):
    source = (nvn / file).read_text(encoding="utf-8")
    i = source.index(start)
    if after:
        i += len(start)
    return source[i:source.index(end, i)]


# Use the real guest entry points and reset hook. Stub only host registration,
# GPU operations and the backend mutex, so the test can run without Vulkan.
lifetime = section("objects.c", "static void pool_entries_forget(NvnTexture *t);", "NVN(nvnTextureSetDebugLabel)")
pools = section("objects.c", "descriptor pools\n", "NVN(nvnSamplerPoolInitialize)", after=True)
destroy = section("vulkan/textures.c", "void backend_texture_destroyed(", "\n}") + "\n}\n"
device = (nvn / "vulkan/device.c").read_text(encoding="utf-8")
forget = ""
if "void vk_present_texture_forget(" in device:
    forget = section("vulkan/device.c", "void vk_present_texture_forget(", "\n}") + "\n}\n"

# Also run against the original implementation, which has no execution boundaries.
if "void nvn_texture_pool_begin(" not in lifetime:
    lifetime += "static void nvn_texture_pool_begin(void) {}\nstatic void nvn_texture_pool_end(void) {}\n"

harness = r"""
#include "nvn.h"

// Fail on stderr even when the Windows CRT would normally show an assertion dialog.
#define CHECK(test) do { if (!(test)) { fprintf(stderr, "FAIL: %s\n", #test); exit(1); } } while (0)
#undef NVN
#define NVN(name) static void name(Cpu *c)
#undef RT_ON_RESET
#define RT_ON_RESET(name) static void name(void)
#undef LOG
#define LOG(...) ((void)0)

static pthread_mutex_t backend = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local bool locked;
void vk_backend_lock(void) { pthread_mutex_lock(&backend); locked = true; }
void vk_backend_unlock(void) { locked = false; pthread_mutex_unlock(&backend); }

static NvnTexture *g_last_presented;
typedef struct { void *pending_rgba; } TexBackend;
void vk_alias_texture_destroyed(NvnTexture *t) { abort(); }
static void live_remove(TexBackend *b) { abort(); }
static void destroy_image(TexBackend *b) { abort(); }
static void ups_texture_destroyed(NvnTexture *t) {}
static void vk_texture_bindings_forget(NvnTexture *t) {}
static void texture_backend_release(NvnTexture *t) { CHECK(locked && !t->backend); }
""" + forget + destroy + lifetime + pools + r"""
static uint64_t pool[4], first, second;

static void bind_texture(uint64_t *handle, unsigned level) {
    NvnTextureView view = {.setmask = 1, .base_level = level};
    Cpu c = {0};
    c.x[0] = (uintptr_t)pool;
    c.x[2] = (uintptr_t)handle;
    c.x[3] = (uintptr_t)&view;
    nvnTexturePoolRegisterTexture(&c);
}

static void *replace_slot(void *unused) {
    bind_texture(&second, 2);
    return NULL;
}

static NvnDescPool *new_pool(void) {
    static NvnPool storage;
    uint64_t memory = (uintptr_t)&storage;
    Cpu c = {0};
    c.x[0] = (uintptr_t)pool;
    c.x[1] = (uintptr_t)&memory;
    c.x[3] = 1;
    nvnTexturePoolInitialize(&c);
    return HOST(NvnDescPool, pool);
}

int main(void) {
    Cpu c = {0};
    NvnDescPool *p = new_pool();
    NvnTexEntry *slot = p->entries;
    NvnTexture *a = calloc(1, sizeof *a), *b = calloc(1, sizeof *b);
    first = (uintptr_t)a;
    second = (uintptr_t)b;
    bind_texture(&first, 1);

    // Join while execution is active. Registration must finish without taking
    // the backend mutex, and cannot change what the current draw sees.
    vk_backend_lock();
    nvn_texture_pool_begin();
    nvn_texture_pool_begin();
    pthread_t writer;
    CHECK(!pthread_create(&writer, NULL, replace_slot, NULL));
    CHECK(!pthread_join(writer, NULL));
    nvn_texture_pool_end();
    CHECK(slot->tex == a && slot->has_view && slot->view.base_level == 1);
    CHECK(a->pool_refs == 1 && !b->pool_refs);
    nvn_texture_pool_end();
    CHECK(slot->tex == b && slot->has_view && slot->view.base_level == 2);
    CHECK(!a->pool_refs && b->pool_refs == 1);
    vk_backend_unlock();

    g_last_presented = b;
    c.x[0] = (uintptr_t)&second;
    nvnTextureFinalize(&c);
    CHECK(!second && !slot->tex && !slot->has_view && slot->dead_format);
    CHECK(!g_last_presented);

    // Simulate a reboot with a pending update. New registrations must be
    // immediate, and the next list must not replay the previous boot's write.
    nvn_texture_pool_begin();
    bind_texture(&first, 3);
    desc_pools_reset();
    NvnDescPool *next = new_pool();
    NvnTexEntry *fresh = next->entries;
    bind_texture(&first, 4);
    CHECK(fresh->tex == a && fresh->view.base_level == 4);
    nvn_texture_pool_begin();
    nvn_texture_pool_end();
    CHECK(!slot->tex && fresh->view.base_level == 4 && a->pool_refs == 1);
    c.x[0] = (uintptr_t)&first;
    nvnTextureFinalize(&c);
    CHECK(!first && !fresh->tex && !fresh->has_view && fresh->dead_format);
    desc_pools_reset();
    free(next->entries);
    free(next);
    free(p->entries);
    free(p);
    puts("PASS: descriptor publication, retirement, presentation cleanup and reset");
}
"""

with tempfile.TemporaryDirectory(prefix="texture-lifetime-") as directory:
    source = Path(directory) / "test.c"
    source.write_text(harness, encoding="utf-8")
    exe = source.with_suffix(".exe" if os.name == "nt" else "")
    cc = shlex.split(os.environ.get("CC", "clang"))
    subprocess.run([*cc, "-std=gnu11", "-O2", "-pthread", "-I", str(nvn), str(source), "-o", str(exe)], check=True)
    try:
        result = subprocess.run([str(exe)], timeout=15)
    except subprocess.TimeoutExpired:
        raise SystemExit("Timed out waiting for texture operations to finish") from None
    if result.returncode:
        raise SystemExit(result.returncode)
