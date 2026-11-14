// What NVIDIA's NGX static library (nvsdk_ngx_d.lib, built with MSVC) expects from Microsoft's C / C++ runtime, for a
// MinGW-ABI build (MSYS2's clang, or the zig shipped with the game): memory, the stack-cookie and thread-safe-static
// helpers, two std:: error throwers and the CFG / exception-handler hooks. Part of fe3h-dlss.dll (fe3h_dlss.h). Every
// definition is weak: where the MinGW runtime has its own (stack cookies, the CFG thunk), that one is used. No
// <windows.h> (the zig shipped with the game doesn't have it): the few Windows functions and types used are declared
// here, as the Windows SDK declares them for x64.
#include "sys.h"

typedef unsigned long DWORD;
typedef int BOOL;
typedef struct { void *Ptr; } SRWLOCK, CONDITION_VARIABLE;
#define SRWLOCK_INIT {0}
#define CONDITION_VARIABLE_INIT {0}
#define INFINITE 0xFFFFFFFFul
typedef struct {
    void *BaseAddress, *AllocationBase;
    DWORD AllocationProtect;
    unsigned short PartitionId;
    size_t RegionSize;
    DWORD State, Protect, Type;
} MEMORY_BASIC_INFORMATION;
enum { PAGE_READWRITE = 0x04, PAGE_EXECUTE = 0x10, PAGE_EXECUTE_READ = 0x20, PAGE_EXECUTE_READWRITE = 0x40,
       PAGE_EXECUTE_WRITECOPY = 0x80 };
typedef enum { ExceptionContinueExecution, ExceptionContinueSearch, ExceptionNestedException, ExceptionCollidedUnwind } EXCEPTION_DISPOSITION;
#define IMP __declspec(dllimport)
IMP size_t VirtualQuery(const void *a, MEMORY_BASIC_INFORMATION *mi, size_t n);
IMP BOOL VirtualProtect(void *a, size_t n, DWORD prot, DWORD *old);
IMP BOOL FlushInstructionCache(void *process, const void *a, size_t n);
IMP void *GetCurrentProcess(void);
IMP void AcquireSRWLockExclusive(SRWLOCK *l);
IMP void ReleaseSRWLockExclusive(SRWLOCK *l);
IMP BOOL SleepConditionVariableSRW(CONDITION_VARIABLE *cv, SRWLOCK *l, DWORD ms, unsigned long flags);
IMP void WakeAllConditionVariable(CONDITION_VARIABLE *cv);

#define W __attribute__((weak))

// operator new / delete (as MSVC mangles them): malloc, and an abort on failure as std::bad_alloc would end up
void *ngx_shim_new(size_t n) __asm__("??2@YAPEAX_K@Z");
void ngx_shim_delete(void *p) __asm__("??3@YAXPEAX@Z");
void ngx_shim_delete_sized(void *p, size_t n) __asm__("??3@YAXPEAX_K@Z");
W void *ngx_shim_new(size_t n) { void *p = malloc(n ? n : 1); if (!p) abort(); return p; }
W void ngx_shim_delete(void *p) { free(p); }
W void ngx_shim_delete_sized(void *p, size_t n) { (void)n; free(p); }

// std::_Xbad_alloc / std::_Xlength_error (imported from msvcp140 in MSVC builds): no C++ exceptions here, so the
// process stops (they mean out of memory or a corrupt length inside NVIDIA's code)
static void x_bad_alloc(void) { abort(); }
static void x_length_error(const char *m) { (void)m; abort(); }
W void *const ngx_imp_xbad __asm__("__imp_?_Xbad_alloc@std@@YAXXZ") = (void *)x_bad_alloc;
W void *const ngx_imp_xlen __asm__("__imp_?_Xlength_error@std@@YAXPEBD@Z") = (void *)x_length_error;

// /GS stack cookies
W uintptr_t ngx_security_cookie __asm__("__security_cookie") = 0x2B992DDFA232ull;
void ngx_security_check_cookie(uintptr_t c) __asm__("__security_check_cookie");
W void ngx_security_check_cookie(uintptr_t c) { if (c != ngx_security_cookie) abort(); }

// the /GS exception-handler wrappers, without the cookie check: __GSHandlerCheck guards frames with no C++ handlers
// (nothing to do), __GSHandlerCheck_EH frames with try / catch or destructors: MSVC's C++ exception handling,
// __CxxFrameHandler3 (and _CxxThrowException), comes from the Universal CRT, which MinGW-UCRT programs use anyway
// (the handler data starts with the function's EH info, as __CxxFrameHandler3 expects). An exception NVIDIA's code
// doesn't catch travels on to upscale.c seh_call (in the game), which switches DLSS off.
EXCEPTION_DISPOSITION __CxxFrameHandler3(void *rec, void *frame, void *ctx, void *disp);
EXCEPTION_DISPOSITION ngx_gs_handler(void *rec, void *frame, void *ctx, void *disp) __asm__("__GSHandlerCheck");
EXCEPTION_DISPOSITION ngx_gs_handler_eh(void *rec, void *frame, void *ctx, void *disp) __asm__("__GSHandlerCheck_EH");
W EXCEPTION_DISPOSITION ngx_gs_handler(void *rec, void *frame, void *ctx, void *disp) {
    (void)rec; (void)frame; (void)ctx; (void)disp;
    return ExceptionContinueSearch;
}
W EXCEPTION_DISPOSITION ngx_gs_handler_eh(void *rec, void *frame, void *ctx, void *disp) {
    return __CxxFrameHandler3(rec, frame, ctx, disp);
}

// floating point is used (MSVC's marker)
W int ngx_fltused __asm__("_fltused") = 0x9875;

// Control Flow Guard's indirect-call dispatch, without CFG: jump to the target in rax. A naked function, so it is
// in .text whatever section a top-level asm statement would land in.
void ngx_guard_dispatch(void) __asm__("__guard_dispatch_icall_dummy");
__attribute__((weak, naked)) void ngx_guard_dispatch(void) { __asm__ volatile("jmp *%rax"); }

// NVIDIA's library calls through __guard_check_icall_fptr before indirect calls. MinGW's runtime defines that pointer
// (cfguard support), but with MSYS2's runtime it pointed into a data section, so the first call faulted "executing"
// there (RTX 3050 Ti, 2026-11-14: fe3hrecomp.exe+0x2667d0, just before __guard_dispatch_icall_fptr in .rdata, during
// Init_with_ProjectID). Before NGX is first called, both pointers are checked and, if their target isn't executable,
// pointed at no-op code of ours (the image has no CFG, so the loader never sets them). 1, 2: something was replaced.
// (Where the runtime has no such pointers - zig's - ours are used, already pointing at code.)
__attribute__((naked)) static void ngx_guard_check_nop(void) { __asm__ volatile("ret"); }
W void *__guard_check_icall_fptr = (void *)ngx_guard_check_nop;
W void *__guard_dispatch_icall_fptr = (void *)ngx_guard_dispatch;
static int guard_fix(void **slot, void *code) {
    MEMORY_BASIC_INFORMATION mi;
    if (VirtualQuery(*slot, &mi, sizeof mi) && (mi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                                              PAGE_EXECUTE_WRITECOPY)))
        return 0;  // (executable: fine)
    DWORD old;
    if (!VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &old)) return 0;
    *slot = code;
    VirtualProtect(slot, sizeof *slot, old, &old);
    FlushInstructionCache(GetCurrentProcess(), NULL, 0);
    return 1;
}
int ngx_guard_pointers_fix(void) {
    return guard_fix(&__guard_check_icall_fptr, (void *)ngx_guard_check_nop) |
           guard_fix(&__guard_dispatch_icall_fptr, (void *)ngx_guard_dispatch) << 1;
}

// Thread-safe function-local statics (MSVC's _Init_thread_*): *once is 0 before, -1 while one thread runs the
// initializer, then the epoch it finished in; each thread's _Init_thread_epoch is the newest epoch it has seen.
static SRWLOCK init_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE init_cv = CONDITION_VARIABLE_INIT;
static int init_epoch = INT_MIN;
W __thread int ngx_init_thread_epoch __asm__("_Init_thread_epoch") = INT_MIN;
void ngx_init_thread_header(int *once) __asm__("_Init_thread_header");
void ngx_init_thread_footer(int *once) __asm__("_Init_thread_footer");
W void ngx_init_thread_header(int *once) {
    AcquireSRWLockExclusive(&init_lock);
    while (*once == -1) SleepConditionVariableSRW(&init_cv, &init_lock, INFINITE, 0);
    if (*once == 0) *once = -1;  // (this thread initializes: the caller sees -1)
    else ngx_init_thread_epoch = init_epoch;
    ReleaseSRWLockExclusive(&init_lock);
}
W void ngx_init_thread_footer(int *once) {
    AcquireSRWLockExclusive(&init_lock);
    *once = ++init_epoch;
    ngx_init_thread_epoch = init_epoch;
    ReleaseSRWLockExclusive(&init_lock);
    WakeAllConditionVariable(&init_cv);
}
