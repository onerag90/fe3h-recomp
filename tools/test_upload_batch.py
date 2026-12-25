"""Exercise Vulkan upload-only queue batching and QueueFinish tracking on the CPU.

Run python3 tools/test_upload_batch.py with a pthreads C compiler (CC defaults to clang).
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

nvn = Path(__file__).resolve().parents[1] / "runtime/nvn"


def section(file, start, end):
    source = (nvn / file).read_text(encoding="utf-8")
    i = source.index(start)
    return source[i:source.index(end, i)]


tracking = section("vulkan/exec.c", "#define QUEUE_SYNC_MAX", "uint64_t vk_completed_seq(void)")
sync_fns = section("vulkan/exec.c", "void vk_sync_pending_for_present(void)", "VkDescriptorSet vk_alloc_set(")

harness = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include "nvn.h"

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "FAIL (%d): %s\n", __LINE__, #test); exit(1); } } while (0)

typedef void *VkSemaphore;
typedef void *VkCommandBuffer;
#define VK_NULL_HANDLE NULL

#define SUBS 8
typedef struct {
    VkCommandBuffer main, upload;
    bool main_begun, upload_begun;
    uint64_t seq;
} Sub;

static Sub subs[SUBS];
static int cur_sub;
static uint64_t submit_seq;
static pthread_mutex_t seq_lock = PTHREAD_MUTEX_INITIALIZER;
static const char *wait_why;

static int n_barriers, n_submits, n_waits;
static uint64_t last_waited_seq;

void vk_backend_lock(void) {}
void vk_backend_unlock(void) {}
static void vk_full_barrier(VkCommandBuffer cb) { (void)cb; n_barriers++; }
static void vk_wait_seq(uint64_t seq) { n_waits++; last_waited_seq = seq; }
""" + tracking + r"""
static void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra) {
    (void)wait; (void)signal; (void)extra;
    Sub *s = &subs[cur_sub];
    if (!s->main_begun && !s->upload_begun) return;
    n_submits++;
    pthread_mutex_lock(&seq_lock);
    submit_seq++;
    cur_sub = (cur_sub + 1) % SUBS;
    pthread_mutex_unlock(&seq_lock);
    pending_upload_bytes = 0;
}
""" + sync_fns + r"""
static void begin_pending(bool main_b, bool upload_b) {
    Sub *s = &subs[cur_sub];
    s->seq = submit_seq + 1;
    s->main_begun = main_b;
    s->upload_begun = upload_b;
}

int main(void) {
    // 1. Opcode allowlist: upload-only ops vs graphics/compute/sync/readback ops.
    CHECK(op_is_upload_only(CMD_END));
    CHECK(op_is_upload_only(CMD_JUMP));
    CHECK(op_is_upload_only(CMD_CALL));
    CHECK(op_is_upload_only(CMD_SET_COPY_STRIDES));
    CHECK(op_is_upload_only(CMD_BARRIER));
    CHECK(op_is_upload_only(CMD_COPY_BUFFER_TO_TEXTURE));
    CHECK(op_is_upload_only(CMD_COPY_BUFFER_TO_BUFFER));

    CHECK(!op_is_upload_only(CMD_DRAW_ARRAYS));
    CHECK(!op_is_upload_only(CMD_DRAW_ELEMENTS));
    CHECK(!op_is_upload_only(CMD_DISPATCH));
    CHECK(!op_is_upload_only(CMD_CLEAR_COLOR));
    CHECK(!op_is_upload_only(CMD_CLEAR_DEPTH_STENCIL));
    CHECK(!op_is_upload_only(CMD_CLEAR_BUFFER));
    CHECK(!op_is_upload_only(CMD_COPY_TEXTURE_TO_TEXTURE));
    CHECK(!op_is_upload_only(CMD_COPY_TEXTURE_TO_BUFFER));
    CHECK(!op_is_upload_only(CMD_FENCE_SYNC));
    CHECK(!op_is_upload_only(CMD_BIND_PROGRAM));
    CHECK(!op_is_upload_only(CMD_SET_RENDER_TARGETS));

    // 2. Per-queue QueueFinish tracking: upload-only queue skips sync; graphics queue syncs once.
    const uint64_t q_upload = 0x1000, q_gfx = 0x2000;
    begin_pending(true, false);
    pending_upload_bytes = 4096;
    renderer_queue_finish(q_upload);
    CHECK(n_submits == 0 && n_waits == 0);

    q_sync_mark(q_gfx);
    renderer_queue_finish(q_gfx);
    CHECK(n_submits == 1 && n_waits == 1 && last_waited_seq == 1 && pending_upload_bytes == 0);

    // Second finish on q_gfx without new non-upload work is a no-op.
    renderer_queue_finish(q_gfx);
    CHECK(n_submits == 1 && n_waits == 1);

    // 3. Pending upload barrier before present.
    vk_sync_pending_for_present();
    CHECK(n_barriers == 0);
    begin_pending(true, false);
    vk_sync_pending_for_present();
    CHECK(n_barriers == 1);

    // 4. Fence placed on pending deferred upload flushes on renderer_wait_seq.
    uint64_t fseq = renderer_fence_seq();
    CHECK(fseq == submit_seq + 1);
    renderer_wait_seq(fseq);
    CHECK(n_submits == 2 && submit_seq == fseq && n_waits == 2 && last_waited_seq == fseq);

    // Waiting on an already-submitted fence does not submit again.
    renderer_wait_seq(fseq);
    CHECK(n_submits == 2 && n_waits == 3 && last_waited_seq == fseq);

    // 5. Finalize removes a queue without affecting others; reset clears overflow & pending bytes.
    q_sync_mark(q_gfx);
    renderer_queue_finalize(q_gfx);
    renderer_queue_finish(q_gfx);
    CHECK(n_submits == 2 && n_waits == 3);

    for (uint64_t i = 1; i <= QUEUE_SYNC_MAX + 1; i++) q_sync_mark(0x3000 + i);
    CHECK(q_sync_overflow);
    renderer_queue_finish(q_upload);
    CHECK(n_waits == 4);

    pending_upload_bytes = UPLOAD_BATCH_BYTES;
    q_sync_reset();
    CHECK(!q_sync_overflow && q_sync_n == 0 && pending_upload_bytes == 0);
    renderer_queue_finish(q_upload);
    CHECK(n_waits == 4);

    puts("PASS: upload-only classifier, queue finish/finalize/overflow, present barrier, fence wait, reset");
    return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="upload-batch-") as directory:
    source = Path(directory) / "test.c"
    source.write_text(harness, encoding="utf-8")
    exe = source.with_suffix(".exe" if os.name == "nt" else "")
    cc = shlex.split(os.environ.get("CC", "clang"))
    subprocess.run([*cc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-pthread", "-I", str(nvn), str(source), "-o", str(exe)], check=True)
    result = subprocess.run([str(exe)], timeout=15)
    if result.returncode:
        raise SystemExit(result.returncode)
