"""Check Windows SleepThread policy without relying on host timer precision."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

runtime = Path(__file__).resolve().parents[1] / "runtime"
kernel = (runtime / "kernel.c").read_text()
windows = (runtime / "platform/windows.c").read_text()
start = kernel.index("case 0x0B: {", kernel.index("static void svc_impl("))
svc = kernel[start:kernel.index("\n    }", start) + 6]
start = windows.index("void plat_short_sleep_until_ns(")
wait = windows[start:windows.index("\n}", start) + 2]

harness = r"""
#include <assert.h>
#include <stdint.h>
#include <time.h>

#ifndef _WIN32
#define _WIN32 1
#endif
static int disable_short_sleep;
static volatile int g_rt_unwind;
static uint64_t clock_ns, g_blocked_ns, handoff_ns;
static int yields, switches, sleeps, pauses, cancel_at;
#define plat_now_ns() (clock_ns)
#define sched_yield() (++yields)
#define SwitchToThread() (++switches, clock_ns += handoff_ns)
#define nanosleep(ts, unused) (++sleeps, clock_ns += (ts)->tv_nsec)
#define YieldProcessor() pause_cpu()
static void pause_cpu(void) {
    assert(switches == 1);
    clock_ns += 1000;
    if (++pauses == cancel_at) g_rt_unwind = 1;
}
""" + wait + r"""
static void run(int64_t ns) {
    uint64_t x[] = {(uint64_t)ns};
    switch (0x0B) {
""" + svc + r"""
    }
}
int main(void) {
    clock_ns = 123;
    run(-1);
    run(0);
    assert(yields == 2 && !switches && !sleeps && !g_blocked_ns);

    handoff_ns = 3000;
    run(10000);
    assert(switches == 1 && pauses == 7 && g_blocked_ns == 10000);
    g_blocked_ns = 0;
    handoff_ns = 60000;
    run(50000);
    assert(switches == 2 && pauses == 7 && g_blocked_ns == 60000);
    g_blocked_ns = 0;
    run(50001);
    assert(switches == 2 && sleeps == 1 && g_blocked_ns == 50001);

    g_blocked_ns = 0;
    disable_short_sleep = 1;
    run(10000);
    assert(switches == 2 && sleeps == 2 && g_blocked_ns == 10000);
    disable_short_sleep = 0;

    g_blocked_ns = 0;
    switches = pauses = 0;
    cancel_at = 4;
    handoff_ns = 0;
    run(50000);
    assert(g_rt_unwind && pauses == 4 && g_blocked_ns == 4000);
    run(1);
    assert(switches == 1 && sleeps == 2 && g_blocked_ns == 4000);
}
"""
with tempfile.TemporaryDirectory(prefix="sleep-thread-") as tmp:
    src = Path(tmp) / "test.c"
    src.write_text(harness)
    exe = src.with_suffix(".exe" if os.name == "nt" else "")
    cc = shlex.split(os.environ.get("CC", "clang"))
    subprocess.run([*cc, "-std=gnu11", str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=5)
