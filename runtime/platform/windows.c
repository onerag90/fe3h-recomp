// Windows host layer (runtime/platform.h).
#include <windows.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <shellapi.h>
#include <psapi.h>
#include <timeapi.h>
#include <io.h>

#include "../paths.h"
#include "../platform.h"
#include "x86_v2.h"

void rt_crash_explain(char *out, size_t n, const char *log_path);  // runtime/crash_explain.c

// ---- guest address space
// The window is reserved up front and committed per region (plat_commit from the loader / kernel). Anything
// the guest touches outside a committed region is committed on its first access by the exception handler
// below, so the window behaves like macOS's all-RW reservation. The OS itself (ReadFile into a guest buffer)
// does not fault: such buffers must be inside committed regions.
static uint64_t g_lo, g_hi;
#define COMMIT_CHUNK 0x10000ull

static bool lazy_commit(uint64_t a) {
    if (a < g_lo || a >= g_hi) return false;
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi)) return false;
    // Two threads touching the same uncommitted chunk: the second faulted before the first committed it and now finds
    // it committed - retry the access. (A page protected on purpose, plat_protect / LARECOMP_WATCH, isn't plain
    // read-write and still goes on to the fault watch.) Fix from letsgo-recomp.
    if (mi.State == MEM_COMMIT) return (mi.Protect & 0xFF) == PAGE_READWRITE && !(mi.Protect & PAGE_GUARD);
    if (mi.State != MEM_RESERVE) return false;
    uint64_t base = a & ~(COMMIT_CHUNK - 1);
    return VirtualAlloc((void *)(uintptr_t)base, COMMIT_CHUNK, MEM_COMMIT, PAGE_READWRITE) != NULL;
}

static bool g_report_crashes;

static LONG CALLBACK vectored_handler(EXCEPTION_POINTERS *ep) {
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    uint64_t fa = er->ExceptionInformation[1];
    // (not for an execute fault: on a read-write page, retrying it would fault again forever)
    if (er->ExceptionInformation[0] != EXCEPTION_EXECUTE_FAULT && lazy_commit(fa)) return EXCEPTION_CONTINUE_EXECUTION;
    if (g_report_crashes && rt_fault_watch(fa, ep->ContextRecord->Rip)) return EXCEPTION_CONTINUE_EXECUTION;
    return EXCEPTION_CONTINUE_SEARCH;
}

// The window keeps write tracking (MEM_WRITE_WATCH: the Vulkan renderer's vertex / index cache re-copies only pages the
// CPU wrote, runtime/nvn/vulkan/exec.c). Without it (refused, or too slow): no tracking, the renderer reads guest memory
// in place.
static bool g_write_watch;
static char g_ww_note[160];

// What tracking costs here, per written page and query. On Windows the OS keeps it nearly free. Wine / Proton builds
// differ wildly: one Steam Deck ran ~22 fps with tracking against ~15 without (the GPU reading vertices from host
// memory), another (Proton-CachyOS) 3 fps on the title screen with it and 60 without - each first write to a page
// after a query trapped into Wine. So it is measured rather than guessed from the Wine version: a scratch region
// with tracking, 512 of its pages written, then queried and reset, a few rounds. Microseconds per written page.
static double write_watch_cost(void) {
    enum { PAGES = 8192, TOUCH = 512, ROUNDS = 4 };
    SIZE_T sz = (SIZE_T)PAGES * 4096;
    char *m = VirtualAlloc(NULL, sz, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    if (!m) return -1;
    static PVOID got[TOUCH * 2];
    ULONG_PTR n;
    DWORD gran;
    for (int i = 0; i < PAGES; i++) m[(SIZE_T)i * 4096] = 1;  // (commit every page first: that isn't the cost asked)
    ResetWriteWatch(m, sz);
    uint64_t t0 = plat_now_ns();
    for (int r = 0; r < ROUNDS; r++) {
        for (int i = 0; i < TOUCH; i++) m[(SIZE_T)i * (PAGES / TOUCH) * 4096 + (SIZE_T)r * 8] = (char)r;
        n = TOUCH * 2;
        GetWriteWatch(WRITE_WATCH_FLAG_RESET, m, sz, got, &n, &gran);
    }
    double us = (double)(plat_now_ns() - t0) / 1000.0 / (ROUNDS * TOUCH);
    VirtualFree(m, 0, MEM_RELEASE);
    return us;
}

// Above this many microseconds per written page, tracking costs more than it saves (Windows: well under 1).
#define WRITE_WATCH_SLOW_US 4.0

// LARECOMP_NO_WRITE_WATCH=1: no write tracking (the renderer then reads guest memory in place, without its vertex
// cache). LARECOMP_WRITE_WATCH=1: tracking however slow the measurement says it is.
// (The reservation failed: main.c starts the process again.) What holds part of the range, for the new process's log
// (main.c, LARECOMP_REEXEC_WHY: this one can't log yet). Windows places heaps, stacks and DLLs' allocations at random
// addresses in the lower terabyte (high-entropy ASLR), so now and then one lands in the guest's range. (Upstream LAS
// Recomp 968da34.)
static void note_guest_conflict(uint64_t lo, uint64_t hi) {
    char why[200];
    snprintf(why, sizeof why, "VirtualAlloc error %lu, nothing found in the range", GetLastError());
    MEMORY_BASIC_INFORMATION mi;
    for (uint64_t a = lo; a < hi && VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi);) {
        uint64_t base = (uint64_t)(uintptr_t)mi.BaseAddress, end = base + mi.RegionSize;
        if (mi.State != MEM_FREE) {
            char mod[MAX_PATH] = "";
            if (mi.Type == MEM_IMAGE && !GetModuleFileNameA((HMODULE)mi.AllocationBase, mod, sizeof mod)) mod[0] = 0;
            const char *name = strrchr(mod, '\\');
            snprintf(why, sizeof why, "%s %s at %llx-%llx%s%s", mi.State == MEM_COMMIT ? "committed" : "reserved",
                     mi.Type == MEM_IMAGE ? "module" : mi.Type == MEM_MAPPED ? "mapped file" : "private memory",
                     (unsigned long long)base, (unsigned long long)end, mod[0] ? " " : "", name ? name + 1 : mod);
            break;
        }
        if (end <= a) break;
        a = end;
    }
    _putenv_s("LARECOMP_REEXEC_WHY", why);
}

bool plat_reserve_guest(uint64_t lo, uint64_t hi) {
    bool off = getenv("LARECOMP_NO_WRITE_WATCH") != NULL, force = getenv("LARECOMP_WRITE_WATCH") != NULL;
    // (no log line here: this runs before the log file is open - plat_write_tracking_note, logged by the renderer)
    if (off) {
        snprintf(g_ww_note, sizeof g_ww_note, "off (LARECOMP_NO_WRITE_WATCH)");
    } else {
        double us = write_watch_cost();
        if (us < 0) snprintf(g_ww_note, sizeof g_ww_note, "not available");
        else if (us > WRITE_WATCH_SLOW_US && !force) {
            off = true;
            snprintf(g_ww_note, sizeof g_ww_note, "%.1f us per written page, too slow: off (LARECOMP_WRITE_WATCH=1 keeps it)", us);
        } else {
            snprintf(g_ww_note, sizeof g_ww_note, "%.2f us per written page%s", us, us > WRITE_WATCH_SLOW_US ? " (kept: LARECOMP_WRITE_WATCH)" : "");
        }
    }
    void *p = off ? NULL : VirtualAlloc((void *)(uintptr_t)lo, hi - lo, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE);
    if (p == (void *)(uintptr_t)lo) g_write_watch = true;
    else p = VirtualAlloc((void *)(uintptr_t)lo, hi - lo, MEM_RESERVE, PAGE_READWRITE);
    if (p != (void *)(uintptr_t)lo) {
        note_guest_conflict(lo, hi);
        return false;
    }
    g_lo = lo;
    g_hi = hi;
    AddVectoredExceptionHandler(1, vectored_handler);
    return true;
}

const char *plat_write_tracking_note(void) { return g_ww_note[0] ? g_ww_note : NULL; }

int plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page) {
    if (!g_write_watch || addr < g_lo || addr + size > g_hi || max <= 0) return -1;
    ULONG_PTR n = (ULONG_PTR)max;
    DWORD gran = 4096;
    if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, (void *)(uintptr_t)addr, (SIZE_T)size, (PVOID *)pages, &n, &gran) != 0) return -1;
    *page = gran;
    if (n >= (ULONG_PTR)max) ResetWriteWatch((void *)(uintptr_t)addr, (SIZE_T)size);  // (more than fit: caller takes all)
    return (int)n;
}

// Decommit everything: the range stays reserved, and pages come back zeroed when committed again (lazily).
bool plat_reset_guest(uint64_t lo, uint64_t hi) {
    return VirtualFree((void *)(uintptr_t)lo, hi - lo, MEM_DECOMMIT) != 0;
}

void plat_commit(uint64_t addr, uint64_t size) {
    if (!size) return;
    uint64_t a = addr & ~0xFFFull, e = (addr + size + 0xFFF) & ~0xFFFull;
    if (!VirtualAlloc((void *)(uintptr_t)a, e - a, MEM_COMMIT, PAGE_READWRITE))
        fprintf(stderr, "[plat] commit %llx+%llx failed (%lu)\n", (unsigned long long)addr,
                (unsigned long long)size, GetLastError());
}

int plat_protect(uint64_t addr, uint64_t size, int prot) {
    DWORD p = prot == PLAT_PROT_NONE ? PAGE_NOACCESS : prot == PLAT_PROT_READ ? PAGE_READONLY : PAGE_READWRITE, old;
    if (addr >= g_lo && addr < g_hi) plat_commit(addr, size);
    return VirtualProtect((void *)(uintptr_t)addr, size, p, &old) ? 0 : -1;
}

// ---- time
static LARGE_INTEGER qpf;

uint64_t plat_now_ns(void) {
    if (!qpf.QuadPart) QueryPerformanceFrequency(&qpf);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (uint64_t)((unsigned __int128)t.QuadPart * 1000000000u / (uint64_t)qpf.QuadPart);
}

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x2
#endif

// Give a ready thread a chance to run even when the entire wait fits in the spin tail.
void plat_short_sleep_until_ns(uint64_t deadline, const volatile int *cancel) {
    SwitchToThread();
    while (!*cancel && plat_now_ns() < deadline) YieldProcessor();
}

void plat_sleep_until_ns(uint64_t t) {
    static __thread HANDLE timer;
    if (!timer) {
        timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
    }
    for (;;) {
        uint64_t now = plat_now_ns();
        if (now >= t) return;
        uint64_t left = t - now;
        if (left < 200000) { YieldProcessor(); continue; }  // last 0.2 ms: spin (timer slack)
        LARGE_INTEGER due = {.QuadPart = -(LONGLONG)((left - 100000) / 100)};  // relative, 100 ns units
        if (!timer || !SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) { Sleep(1); continue; }
        WaitForSingleObject(timer, INFINITE);
    }
}

void plat_thread_realtime(uint64_t period_ns) {
    (void)period_ns;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
}

// ---- process
// Release builds are GUI-subsystem executables (no console window): stdout / stderr go to fe3hrecomp.log next to the
// exe, and a fatal error shows a message box (plat_fatal_notice) instead of vanishing. Processes started by this one
// (the start screen re-executing itself for the game) append to the same log.
static char g_log_path[MAX_PATH];

// The previous runs' logs are kept: fe3hrecomp.log becomes fe3hrecomp.1.log, .1 becomes .2, .2 becomes .3 (a second
// launch used to overwrite the log a player meant to send). A log another running copy holds open stays as it was.
static void log_rotate(const char *path) {
    char from[MAX_PATH], to[MAX_PATH];
    size_t l = strlen(path);
    if (l < 4 || l + 3 > sizeof from) return;
    for (int i = 3; i >= 1; i--) {
        if (i == 1) snprintf(from, sizeof from, "%s", path);
        else snprintf(from, sizeof from, "%.*s.%d.log", (int)(l - 4), path, i - 1);
        snprintf(to, sizeof to, "%.*s.%d.log", (int)(l - 4), path, i);
        remove(to);
        rename(from, to);
    }
}

static void log_to_file_without_console(void) {
    if (GetStdHandle(STD_ERROR_HANDLE) && GetStdHandle(STD_ERROR_HANDLE) != INVALID_HANDLE_VALUE) return;  // console / pipe
    char exe[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, exe, sizeof exe);
    if (!n || n >= sizeof exe) return;
    char *slash = strrchr(exe, '\\');
    if (slash) slash[1] = 0;
    snprintf(g_log_path, sizeof g_log_path, "%sfe3hrecomp.log", exe);
    bool append = getenv("LASRECOMP_LOG_APPEND") != NULL;  // (a restarted process: the same session's log)
    if (!append) log_rotate(g_log_path);
    if (!freopen(g_log_path, append ? "ab" : "wb", stderr)) { g_log_path[0] = 0; return; }
    setvbuf(stderr, NULL, _IONBF, 0);
    _dup2(_fileno(stderr), _fileno(stdout));
    _putenv("LASRECOMP_LOG_APPEND=1");
}

// This file is built for baseline x86-64. Check the host before the guest reservation and C++ constructors.
__attribute__((constructor(100))) static void require_host_cpu(void) {
    if (x86_v2_supported()) return;

    // The regular log is opened in plat_init. Report the error using Win32 only this early.
    static const char why[] = RT_APP_NAME " needs an x86-64-v2 CPU (including SSE4.2 and POPCNT).";
    MessageBoxA(NULL, why, RT_APP_NAME, MB_ICONERROR | MB_OK);
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    if (err && err != INVALID_HANDLE_VALUE) {
        DWORD written;
        WriteFile(err, why, sizeof why - 1, &written, NULL);
        WriteFile(err, "\r\n", 2, &written, NULL);
    }
    ExitProcess(1);
}

// Our fullscreen windows step aside for a dialog: a crashed game's window stays topmost with the focus, so the box
// came up behind it (user 2026-11-13, RX 9070, fullscreen: had to Alt+Tab to it). Async: the window's thread may be
// stuck, and a message sent to it would never return.
static BOOL CALLBACK minimize_fullscreen(HWND w, LPARAM lp) {
    (void)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(w) || IsIconic(w)) return TRUE;
    RECT r;
    MONITORINFO mi = {.cbSize = sizeof mi};
    if (GetWindowRect(w, &r) && GetMonitorInfoA(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi) &&
        r.left <= mi.rcMonitor.left && r.top <= mi.rcMonitor.top && r.right >= mi.rcMonitor.right &&
        r.bottom >= mi.rcMonitor.bottom)
        ShowWindowAsync(w, SW_MINIMIZE);
    return TRUE;
}

// Fatal error (rt_fatal_trace): what happened in plain words (runtime/crash_explain.c) in a message box, when there is
// no console; the technical lines stay in the log. (Until 0.2.4: the last FATAL / exception line itself.)
void plat_fatal_notice(void) {
    char text[1600];
    rt_crash_explain(text, sizeof text, g_log_path);
    // (with a console the details are right there; LARECOMP_TEST_CRASH shows the dialog anyway, to check it)
    if (!g_log_path[0] && !getenv("LARECOMP_TEST_CRASH")) return;
    fflush(stderr);
    EnumWindows(minimize_fullscreen, 0);
    MessageBoxA(NULL, text, RT_APP_NAME, MB_ICONERROR | MB_OK | MB_TOPMOST | MB_SETFOREGROUND);
}

bool plat_module_name(uint64_t pc, char *out, size_t n) {
    HMODULE m;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)(uintptr_t)pc, &m))
        return false;
    return GetModuleFileNameA(m, out, (DWORD)n) > 0;
}

static DWORD WINAPI notice_thread(LPVOID text) {
    MessageBoxA(NULL, text, RT_APP_NAME, MB_ICONWARNING | MB_OK | MB_TOPMOST);  // (the game goes on: no minimizing)
    free(text);
    return 0;
}
void plat_notice(const char *text) {
    if (!g_log_path[0]) return;
    char *copy = _strdup(text);
    HANDLE t = copy ? CreateThread(NULL, 0, notice_thread, copy, 0, NULL) : NULL;
    if (t) CloseHandle(t);
    else free(copy);
}

void plat_init(void) {
    // abort() (rt_fatal_trace, after our crash dialog) without the C runtime's own "abort() has been called" box and
    // the Windows error report: the player sees only our dialog. From upstream LAS Recomp bc26a48.
#ifdef _WRITE_ABORT_MSG  // (MinGW's stdlib.h declares it with these flags)
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    log_to_file_without_console();
    select_game_cpu();
    _fmode = _O_BINARY;  // fopen/open default to binary (the runtime's "r"/"w" files are binary or LF text)
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    SetConsoleOutputCP(CP_UTF8);
    timeBeginPeriod(1);  // 1 ms Sleep / condition-variable timeouts (default 15.6 ms)
    // Opt out of EcoQoS and of Windows 11 ignoring the timer resolution while the window is occluded.
    PROCESS_POWER_THROTTLING_STATE pt = {
        .Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION,
        .ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION,
        .StateMask = 0,
    };
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof pt);
}

bool plat_exe_path(char *buf, size_t size) {
    DWORD n = GetModuleFileNameA(NULL, buf, (DWORD)size);
    return n > 0 && n < size;
}

// Quote one argument the way CommandLineToArgvW / the CRT parse it back.
static void append_arg(char *out, size_t cap, const char *a) {
    size_t n = strlen(out);
    bool q = !*a || strpbrk(a, " \t\"") != NULL;
    if (n && n + 1 < cap) out[n++] = ' ';
    if (q && n + 1 < cap) out[n++] = '"';
    for (const char *p = a; *p; p++) {
        int bs = 0;
        while (*p == '\\') { bs++; p++; }
        int reps = !*p ? (q ? 2 * bs : bs) : *p == '"' ? 2 * bs + 1 : bs;
        for (int i = 0; i < reps && n + 1 < cap; i++) out[n++] = '\\';
        if (!*p) break;
        if (n + 1 < cap) out[n++] = *p;
    }
    if (q && n + 1 < cap) out[n++] = '"';
    out[n] = 0;
}

// No exec() on Windows: start the new process with the same console / standard handles, then exit. After
// plat_exec_wait(true) (main.c's restart for a free guest range, before anything else runs) this process waits for the
// new one and exits with its exit code: exiting at once ended the process a launcher, Steam or a script started, with
// code 0, about a second in while the game ran on in another (upstream LAS Recomp 968da34). Not for the updater's
// restart: this process's files are the ones being replaced, and its window would stay up.
static bool g_exec_wait;
void plat_exec_wait(bool on) { g_exec_wait = on; }
void plat_exec(char *const argv[]) {
    STARTUPINFOW si = {.cb = sizeof si};
    PROCESS_INFORMATION pi;
    BOOL ok;
    fflush(stdout);
    fflush(stderr);
    if (!argv) {
        ok = CreateProcessW(NULL, GetCommandLineW(), NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    } else {
        static char cmd[32768];
        cmd[0] = 0;
        for (int i = 0; argv[i]; i++) append_arg(cmd, sizeof cmd, argv[i]);
        static wchar_t wcmd[32768];
        MultiByteToWideChar(CP_UTF8, 0, cmd, -1, wcmd, 32768);
        ok = CreateProcessW(NULL, wcmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    }
    if (!ok) return;
    CloseHandle(pi.hThread);
    DWORD code = 0;
    if (g_exec_wait) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        if (!GetExitCodeProcess(pi.hProcess, &code)) code = 1;
    }
    CloseHandle(pi.hProcess);
    ExitProcess(code);
}

// ---- diagnostics
bool plat_memory(uint64_t *commit, uint64_t *peak, uint64_t *sys_commit, uint64_t *sys_limit) {
    PROCESS_MEMORY_COUNTERS_EX pm = {.cb = sizeof pm};
    PERFORMANCE_INFORMATION pi = {.cb = sizeof pi};
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pm, sizeof pm) ||
        !K32GetPerformanceInfo(&pi, sizeof pi))
        return false;
    *commit = pm.PrivateUsage;  // Task Manager's "Commit size"
    *peak = pm.PeakPagefileUsage;
    *sys_commit = (uint64_t)pi.CommitTotal * pi.PageSize;
    *sys_limit = (uint64_t)pi.CommitLimit * pi.PageSize;
    return true;
}

// DLL frames are named module+offset; frames in our own executable are left to the caller, which maps
// them to guest functions (runtime/dispatch.c) - mingw builds carry DWARF, not PDB symbols.
const char *plat_symbol(uint64_t pc, uint64_t *offset) {
    static __thread char name[MAX_PATH];
    HMODULE m;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)(uintptr_t)pc, &m))
        return NULL;
    if (m == GetModuleHandleA(NULL)) return NULL;
    char path[MAX_PATH];
    if (!GetModuleFileNameA(m, path, sizeof path)) return NULL;
    const char *b = strrchr(path, '\\');
    snprintf(name, sizeof name, "%s", b ? b + 1 : path);
    if (offset) *offset = pc - (uint64_t)(uintptr_t)m;
    return name;
}

const char *rt_host_fn_name(uint64_t pc, uint64_t *offset);  // runtime/dispatch.c

void plat_print_backtrace(void) {
    void *bt[64];
    USHORT n = RtlCaptureStackBackTrace(0, 64, bt, NULL);
    uint64_t exe = (uint64_t)(uintptr_t)GetModuleHandleA(NULL);
    for (int i = 0; i < n; i++) {
        uint64_t pc = (uint64_t)(uintptr_t)bt[i], off = 0;
        const char *s = plat_symbol(pc, &off);
        if (!s) s = rt_host_fn_name(pc, &off);
        if (s) fprintf(stderr, "  #%-2d %016llx %s+%llx\n", i, (unsigned long long)pc, s, (unsigned long long)off);
        else fprintf(stderr, "  #%-2d %016llx fe3hrecomp+%llx\n", i, (unsigned long long)pc,
                     (unsigned long long)(pc - exe));
    }
}

static LONG WINAPI unhandled_filter(EXCEPTION_POINTERS *ep) {
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    uint64_t fa = er->NumberParameters >= 2 ? er->ExceptionInformation[1] : 0;
    char what[48];
    snprintf(what, sizeof what, "exception %08lx", er->ExceptionCode);
    // x64 has no link register: report the return address on top of the stack (valid at function entry).
    uint64_t lr = 0;
    MEMORY_BASIC_INFORMATION mi;
    if (VirtualQuery((void *)(uintptr_t)ep->ContextRecord->Rsp, &mi, sizeof mi) && mi.State == MEM_COMMIT)
        lr = *(uint64_t *)(uintptr_t)ep->ContextRecord->Rsp;
    rt_fault_report(what, fa, ep->ContextRecord->Rip, lr);
}

void plat_crash_handler_install(void) {
    ULONG guarantee = 64 << 10;  // room for the report after a stack overflow
    SetThreadStackGuarantee(&guarantee);
    if (g_report_crashes) return;
    g_report_crashes = true;
    SetUnhandledExceptionFilter(unhandled_filter);
}

// ---- POSIX shims (win_compat.h)
static ssize_t prw(int fd, void *buf, size_t n, off_t off, bool write) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    size_t done = 0;
    while (done < n) {
        OVERLAPPED ov = {0};
        uint64_t o = (uint64_t)off + done;
        ov.Offset = (DWORD)o;
        ov.OffsetHigh = (DWORD)(o >> 32);
        DWORD chunk = n - done > 0x40000000 ? 0x40000000 : (DWORD)(n - done), got = 0;
        BOOL ok = write ? WriteFile(h, (const char *)buf + done, chunk, &got, &ov)
                        : ReadFile(h, (char *)buf + done, chunk, &got, &ov);
        if (!ok) {
            if (GetLastError() == ERROR_HANDLE_EOF) break;
            return done ? (ssize_t)done : -1;
        }
        if (!got) break;
        done += got;
    }
    return (ssize_t)done;
}
ssize_t pread(int fd, void *buf, size_t n, off_t off) { return prw(fd, buf, n, off, false); }
ssize_t pwrite(int fd, const void *buf, size_t n, off_t off) { return prw(fd, (void *)buf, n, off, true); }

// ---- child processes
// Control Flow Guard and user-mode shadow stacks off for one child (plat_spawn_no_cfg), as process mitigation policies:
// they win over the system-wide Exploit protection settings, which the exe's header flag does not. unicorn (the
// generator's jump tables) leaves its generated code with longjmp from a setjmp that saved no frame: VCRUNTIME140's
// longjmp stops the process (0xC0000409) for that when CFG is on, and with a shadow stack it unwinds instead
// (RtlUnwindEx) through generated code that has no unwind data. (Upstream LAS Recomp 2aae01f #337, b8d35b2 #779.)
#ifndef PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY
#define PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY 0x00020007
#endif
#ifndef PROCESS_CREATION_MITIGATION_POLICY_CONTROL_FLOW_GUARD_ALWAYS_OFF
#define PROCESS_CREATION_MITIGATION_POLICY_CONTROL_FLOW_GUARD_ALWAYS_OFF (0x00000002ull << 40)
#endif
#ifndef PROCESS_CREATION_MITIGATION_POLICY2_CET_USER_SHADOW_STACKS_ALWAYS_OFF
#define PROCESS_CREATION_MITIGATION_POLICY2_CET_USER_SHADOW_STACKS_ALWAYS_OFF (0x00000002ull << 28)
#endif

// no_cfg: NULL = a plain start; else *no_cfg = 0 when the child runs with CFG off, or the error that prevented it
// (then it is started without the policy). *no_ss likewise for shadow stacks: a Windows that doesn't take that policy
// gets CFG off alone.
// Each child also gets a job of its own (nested in the shared one, Windows 8 and later), so that the memory of it and
// of what it starts can be read: zig cc runs the compiler as a child of its own. (plat_proc_peak_memory)
#define CHILD_JOBS 128
static SRWLOCK g_child_lock = SRWLOCK_INIT;
static struct { HANDLE proc, job; } g_child_jobs[CHILD_JOBS];

static void child_job_add(HANDLE proc) {
    HANDLE j = CreateJobObjectW(NULL, NULL);
    if (!j) return;
    if (!AssignProcessToJobObject(j, proc)) { CloseHandle(j); return; }
    AcquireSRWLockExclusive(&g_child_lock);
    int i = 0;
    while (i < CHILD_JOBS && g_child_jobs[i].proc) i++;
    if (i < CHILD_JOBS) g_child_jobs[i].proc = proc, g_child_jobs[i].job = j;
    ReleaseSRWLockExclusive(&g_child_lock);
    if (i == CHILD_JOBS) CloseHandle(j);
}

static void child_job_remove(HANDLE proc) {
    HANDLE j = NULL;
    AcquireSRWLockExclusive(&g_child_lock);
    for (int i = 0; i < CHILD_JOBS; i++)
        if (g_child_jobs[i].proc == proc) { j = g_child_jobs[i].job; g_child_jobs[i].proc = g_child_jobs[i].job = NULL; }
    ReleaseSRWLockExclusive(&g_child_lock);
    if (j) CloseHandle(j);
}

uint64_t plat_proc_peak_memory(PlatProc p) {
    uint64_t peak = 0;
    AcquireSRWLockShared(&g_child_lock);
    for (int i = 0; i < CHILD_JOBS; i++)
        if (g_child_jobs[i].proc == (HANDLE)p) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {0};
            if (QueryInformationJobObject(g_child_jobs[i].job, JobObjectExtendedLimitInformation, &li, sizeof li, NULL))
                peak = li.PeakJobMemoryUsed;
            break;
        }
    ReleaseSRWLockShared(&g_child_lock);
    return peak;
}

bool plat_ram(uint64_t *total, uint64_t *avail) {
    MEMORYSTATUSEX ms = {.dwLength = sizeof ms};
    if (!GlobalMemoryStatusEx(&ms)) return false;
    *total = ms.ullTotalPhys;
    *avail = ms.ullAvailPhys;
    return true;
}

static PlatProc spawn_child(const char *const argv[], const char *log_path, bool append_log, unsigned long *no_cfg,
                            unsigned long *no_ss) {
    static __thread char cmd[32768];
    cmd[0] = 0;
    for (int i = 0; argv[i]; i++) append_arg(cmd, sizeof cmd, argv[i]);
    static __thread wchar_t wcmd[32768], wlog[MAX_PATH];
    MultiByteToWideChar(CP_UTF8, 0, cmd, -1, wcmd, 32768);
    MultiByteToWideChar(CP_UTF8, 0, log_path ? log_path : "NUL", -1, wlog, MAX_PATH);
    SECURITY_ATTRIBUTES sa = {.nLength = sizeof sa, .bInheritHandle = TRUE};
    HANDLE log = CreateFileW(wlog, append_log ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &sa, append_log ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (log == INVALID_HANDLE_VALUE) return 0;
    STARTUPINFOW si = {.cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES, .hStdInput = NULL, .hStdOutput = log,
                       .hStdError = log};
    PROCESS_INFORMATION pi;
    // CreateProcess doesn't resolve relative paths written with '/' (e.g. a helper under tools/): pass the program
    // as a full path, like posix_spawn takes it as given
    static __thread wchar_t wprog[MAX_PATH], wfull[MAX_PATH];
    MultiByteToWideChar(CP_UTF8, 0, argv[0], -1, wprog, MAX_PATH);
    for (wchar_t *p = wprog; *p; p++) if (*p == L'/') *p = L'\\';
    const wchar_t *app = GetFullPathNameW(wprog, MAX_PATH, wfull, NULL) ? wfull : NULL;
    BOOL ok = FALSE;
    if (no_cfg) {
        *no_cfg = *no_ss = ERROR_NOT_SUPPORTED;
        // first both policies, then CFG alone (a Windows without shadow stack support may refuse the second word)
        for (int both = 1; both >= 0 && !ok; both--) {
            STARTUPINFOEXW six = {.StartupInfo = si};
            six.StartupInfo.cb = sizeof six;
            DWORD64 policy[2] = {PROCESS_CREATION_MITIGATION_POLICY_CONTROL_FLOW_GUARD_ALWAYS_OFF,
                                 both ? PROCESS_CREATION_MITIGATION_POLICY2_CET_USER_SHADOW_STACKS_ALWAYS_OFF : 0};
            unsigned long e;
            SIZE_T size = 0;
            InitializeProcThreadAttributeList(NULL, 1, 0, &size);
            six.lpAttributeList = size ? (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(size) : NULL;
            if (!six.lpAttributeList || !InitializeProcThreadAttributeList(six.lpAttributeList, 1, 0, &size)) {
                e = six.lpAttributeList ? GetLastError() : ERROR_NOT_ENOUGH_MEMORY;
                free(six.lpAttributeList);
                six.lpAttributeList = NULL;
            } else if (!UpdateProcThreadAttribute(six.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY,
                                                  policy, sizeof policy, NULL, NULL)) {
                e = GetLastError();
            } else {
                ok = CreateProcessW(app, wcmd, NULL, NULL, TRUE,
                                    CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, NULL, NULL,
                                    &six.StartupInfo, &pi);
                e = ok ? 0 : GetLastError();  // (older Windows: ERROR_INVALID_PARAMETER; or a policy refuses it)
            }
            if (six.lpAttributeList) {
                DeleteProcThreadAttributeList(six.lpAttributeList);
                free(six.lpAttributeList);
            }
            if (both) *no_ss = e;
            if (ok || !both) *no_cfg = e;
        }
    }
    if (!ok) ok = CreateProcessW(app, wcmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, NULL, &si, &pi);
    if (!ok) fprintf(stderr, "[plat] could not start %s (error %lu)\n", argv[0], GetLastError());
    CloseHandle(log);
    if (!ok) return 0;
    // every child in one job that ends with this process (a compiler's own children too: no leftovers on quit)
    static HANDLE job;
    if (!job && (job = CreateJobObjectW(NULL, NULL))) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {0};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
    }
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    child_job_add(pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    return (PlatProc)pi.hProcess;
}

PlatProc plat_spawn(const char *const argv[], const char *log_path, bool append_log) {
    return spawn_child(argv, log_path, append_log, NULL, NULL);
}

PlatProc plat_spawn_no_cfg(const char *const argv[], const char *log_path, bool append_log, unsigned long *error,
                           unsigned long *shadow_stack_error) {
    unsigned long e = 0, ss = 0;
    PlatProc p = spawn_child(argv, log_path, append_log, &e, &ss);
    if (error) *error = e;
    if (shadow_stack_error) *shadow_stack_error = ss;
    return p;
}

void plat_proc_kill(PlatProc p) {  // (what it started ends with this process: the job above)
    TerminateProcess((HANDLE)p, 255);
    WaitForSingleObject((HANDLE)p, INFINITE);
    child_job_remove((HANDLE)p);
    CloseHandle((HANDLE)p);
}

int plat_proc_wait(PlatProc p, bool block) {
    HANDLE h = (HANDLE)p;
    DWORD w = WaitForSingleObject(h, block ? INFINITE : 0);
    if (w == WAIT_TIMEOUT) return -1;
    if (w != WAIT_OBJECT_0) return 255;  // (not a process we can wait for: ended as far as the caller is concerned)
    DWORD code = 255;
    GetExitCodeProcess(h, &code);
    child_job_remove(h);
    CloseHandle(h);
    if (code == 0xC0000409) return PLAT_PROC_FAST_FAIL;
    return code > 255 ? 255 : (int)code;  // (a crash's NTSTATUS, e.g. 0xC0000005, is not "still running" (-1))
}

bool plat_replace_file(const char *from, const char *to) {  // (CRT rename refuses an existing target)
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) != 0;
}

bool plat_remove_tree(const char *dir) {
    // SHFileOperation wants a double-NUL-terminated path with backslashes
    static __thread wchar_t w[MAX_PATH + 2];
    int n = MultiByteToWideChar(CP_UTF8, 0, dir, -1, w, MAX_PATH);
    if (n <= 1) return false;
    w[n] = 0;
    for (wchar_t *p = w; *p; p++) if (*p == L'/') *p = L'\\';
    SHFILEOPSTRUCTW op = {.wFunc = FO_DELETE, .pFrom = w, .fFlags = FOF_NO_UI};
    return SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
}

const char *plat_wine_version(void) {  // (Wine's ntdll has an export Windows' doesn't)
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    FARPROC p = ntdll ? GetProcAddress(ntdll, "wine_get_version") : NULL;
    return p ? ((const char *(__cdecl *)(void))(void *)p)() : NULL;
}

// End the process at once, skipping DLL teardown (from an atexit handler, after flushing). Exit status 0.
void plat_terminate(void) { TerminateProcess(GetCurrentProcess(), 0); }
