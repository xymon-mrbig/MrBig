#include "clientlog.h"
#include <errno.h>
#include <process.h>
#include <signal.h>

/*
 * Runs a function on a worker thread so that a hang or a crash in it cannot take
 * down the main loop.
 *  - Timeout: the worker is abandoned (never terminated, since killing a thread that
 *             holds a CRT heap/FILE lock would deadlock everything else) and the caller
 *             carries on. The task is heap-owned and shared, so the worker never touches
 *             freed memory; whoever finishes last frees it. Callers must likewise give
 *             the worker context that outlives the call.
 *  - Crash:   an unhandled exception (or abort) in a worker ends only that thread.
 */

#define WATCHDOG_STACK_SIZE (4 * 1024 * 1024)
#define WATCHDOG_MAX_ABANDONED 8
#define WATCHDOG_EXIT_CRASH 0xDEAD0002

DWORD (*clog_timeout_lookup)(const char *name) = NULL;
void (*clog_errlog)(char *fmt, ...) = NULL;
char clog_LastCrashInfo[640] = "";

#define WATCHDOG_MAX_FRAMES 16

typedef struct {
    clog_TaskFn Fn;
    void *Ctx;
    volatile DWORD ExceptionCode;
    volatile LONG Refs; // caller + worker
    volatile LONG Abandoned;
    char Info[640];
} watchdog_Task;

static DWORD watchdog_tls = TLS_OUT_OF_INDEXES;
static LPTOP_LEVEL_EXCEPTION_FILTER watchdog_prevFilter = NULL;
static volatile LONG watchdog_installed = 0;
static volatile LONG watchdog_abandoned = 0; // timed-out workers still running

static void watchdog_Release(watchdog_Task *task) {
    if (InterlockedDecrement(&task->Refs) == 0)
        free(task);
}

// Called by the worker as its last act, however it ends.
static void watchdog_WorkerDone(watchdog_Task *task) {
    if (task->Abandoned)
        InterlockedDecrement(&watchdog_abandoned);
    watchdog_Release(task);
}

const char *clog_ExceptionName(DWORD code) {
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION: return "ACCESS_VIOLATION";
    case EXCEPTION_IN_PAGE_ERROR: return "IN_PAGE_ERROR";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "ARRAY_BOUNDS_EXCEEDED";
    case EXCEPTION_DATATYPE_MISALIGNMENT: return "DATATYPE_MISALIGNMENT";
    case EXCEPTION_FLT_DIVIDE_BY_ZERO: return "FLT_DIVIDE_BY_ZERO";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return "INT_DIVIDE_BY_ZERO";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return "ILLEGAL_INSTRUCTION";
    case EXCEPTION_PRIV_INSTRUCTION: return "PRIV_INSTRUCTION";
    case EXCEPTION_STACK_OVERFLOW: return "STACK_OVERFLOW";
    case EXCEPTION_BREAKPOINT: return "BREAKPOINT";
    case 0xC0000374: return "HEAP_CORRUPTION";
    case 0xC0000409: return "STACK_BUFFER_OVERRUN/FAST_FAIL";
    default: return NULL;
    }
}

// The loader rewrites ImageBase in the mapped header after relocating, so the
// preferred base (what addr2line needs) has to be read from the file on disk.
static ULONGLONG watchdog_FileImageBase(const char *path) {
    unsigned char hdr[1024];
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)hdr;
    IMAGE_NT_HEADERS *nt;
    ULONGLONG base = 0;
    FILE *f = fopen(path, "rb");

    if (f == NULL)
        return 0;
    if (fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr) && dos->e_magic == IMAGE_DOS_SIGNATURE &&
        (size_t)dos->e_lfanew + sizeof(IMAGE_NT_HEADERS) <= sizeof(hdr)) {
        nt = (IMAGE_NT_HEADERS *)(hdr + dos->e_lfanew);
        if (nt->Signature == IMAGE_NT_SIGNATURE)
            base = (ULONGLONG)nt->OptionalHeader.ImageBase;
    }
    fclose(f);
    return base;
}

// Resolves an address to its module file path, offset and file-relative address
// (preferred image base + offset, which is what addr2line expects; 0 if unknown).
int clog_ResolveAddr(void *addr, char *path, size_t pathSize, unsigned long *off, ULONGLONG *vma) {
    HMODULE mod = NULL;
    ULONGLONG imageBase;

    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)addr, &mod) ||
        GetModuleFileNameA(mod, path, (DWORD)pathSize) == 0)
        return 0;
    *off = (unsigned long)((ULONG_PTR)addr - (ULONG_PTR)mod);
    imageBase = watchdog_FileImageBase(path);
    *vma = imageBase ? imageBase + *off : 0;
    return 1;
}

// Formats an address as "module+0xOFFSET (0xVMA)".
int clog_FormatAddr(char *buf, size_t size, void *addr) {
    char path[MAX_PATH];
    const char *base;
    unsigned long off;
    ULONGLONG vma;

    if (!clog_ResolveAddr(addr, path, sizeof(path), &off, &vma))
        return snprintf(buf, size, "0x%p", addr);
    base = strrchr(path, '\\');
    base = base ? base + 1 : path;
    if (vma == 0)
        return snprintf(buf, size, "%s+0x%lX", base, off);
    return snprintf(buf, size, "%s+0x%lX (0x%llX)", base, off, vma);
}

// Walks the stack of a (crashed) context. frames[0] is the faulting address; the rest
// are call sites (return address - 1, so addr2line reports the calling line).
// 64-bit uses the unwind tables so inlined/tail-called/frameless code is handled;
// 32-bit follows the ebp chain (the build keeps frame pointers).
int clog_UnwindStack(CONTEXT *ctx, void **frames, int max) {
    int n = 0;
#ifdef _WIN64
    CONTEXT c = *ctx;

    while (n < max) {
        DWORD64 ip = c.Rip, imageBase, establisher;
        PRUNTIME_FUNCTION fn;
        PVOID handlerData = NULL;

        if (ip == 0)
            break;
        frames[n] = (void *)(n == 0 ? ip : ip - 1);
        n++;
        fn = RtlLookupFunctionEntry(ip - (n > 1 ? 1 : 0), &imageBase, NULL);
        if (fn != NULL) {
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ip, fn, &c, &handlerData, &establisher, NULL);
        } else {
            // Leaf function without unwind data: the return address is on top of the stack.
            if (c.Rsp < 0x10000 || IsBadReadPtr((void *)c.Rsp, sizeof(DWORD64)))
                break;
            c.Rip = *(DWORD64 *)c.Rsp;
            c.Rsp += sizeof(DWORD64);
        }
    }
#else
    DWORD frame = ctx->Ebp;

    if (max > 0 && ctx->Eip != 0)
        frames[n++] = (void *)ctx->Eip;
    while (n < max) {
        DWORD ret, prev;

        if (frame < 0x10000 || (frame & 3) != 0 || IsBadReadPtr((void *)frame, 8))
            break;
        prev = *(DWORD *)frame;
        ret = *((DWORD *)frame + 1);
        if (ret == 0)
            break;
        frames[n++] = (void *)(ULONG_PTR)(ret - 1);
        if (prev <= frame)
            break;
        frame = prev;
    }
#endif
    return n;
}

static void watchdog_Describe(watchdog_Task *task, DWORD code, EXCEPTION_RECORD *er, CONTEXT *ctx) {
    char *p = task->Info, *end = task->Info + sizeof(task->Info);
    void *frames[WATCHDOG_MAX_FRAMES];
    const char *name = clog_ExceptionName(code);
    CONTEXT local;
    int n, i;
    char addr[MAX_PATH + 32];
    int w;

    task->Info[0] = '\0';
    if (er != NULL) {
        clog_FormatAddr(addr, sizeof(addr), er->ExceptionAddress);
        w = snprintf(p, end - p, "%s (0x%08lX) at %s", name ? name : "exception", (unsigned long)code, addr);
        p += w > 0 ? w : 0;
        if ((code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) && er->NumberParameters >= 2 && p < end) {
            ULONG_PTR kind = er->ExceptionInformation[0];
            w = snprintf(p, end - p, ", %s address 0x%p", kind == 0 ? "reading" : kind == 1 ? "writing" : "executing",
                         (void *)er->ExceptionInformation[1]);
            p += w > 0 ? w : 0;
        }
    } else {
        w = snprintf(p, end - p, "signal %lu", (unsigned long)code);
        p += w > 0 ? w : 0;
    }

    if (ctx == NULL) {
        RtlCaptureContext(&local);
        ctx = &local;
    }
    n = clog_UnwindStack(ctx, frames, WATCHDOG_MAX_FRAMES);
    if (n > 0 && p < end) {
        w = snprintf(p, end - p, "; stack:");
        p += w > 0 ? w : 0;
    }
    for (i = 0; i < n && p < end; i++) {
        clog_FormatAddr(addr, sizeof(addr), frames[i]);
        w = snprintf(p, end - p, " %s", addr);
        p += w > 0 ? w : 0;
    }
    task->Info[sizeof(task->Info) - 1] = '\0';
}

static LONG WINAPI watchdog_UnhandledFilter(EXCEPTION_POINTERS *ep) {
    watchdog_Task *task = watchdog_tls == TLS_OUT_OF_INDEXES ? NULL : (watchdog_Task *)TlsGetValue(watchdog_tls);

    if (task == NULL)
        return watchdog_prevFilter ? watchdog_prevFilter(ep) : EXCEPTION_CONTINUE_SEARCH;

    task->ExceptionCode = ep->ExceptionRecord->ExceptionCode;
    watchdog_Describe(task, task->ExceptionCode, ep->ExceptionRecord, ep->ContextRecord);
    watchdog_WorkerDone(task);
    _endthreadex(WATCHDOG_EXIT_CRASH);
    return EXCEPTION_EXECUTE_HANDLER;
}

static void watchdog_AbortHandler(int sig) {
    watchdog_Task *task = watchdog_tls == TLS_OUT_OF_INDEXES ? NULL : (watchdog_Task *)TlsGetValue(watchdog_tls);

    if (task != NULL) {
        signal(sig, watchdog_AbortHandler);
        task->ExceptionCode = (DWORD)sig;
        watchdog_Describe(task, (DWORD)sig, NULL, NULL);
        watchdog_WorkerDone(task);
        _endthreadex(WATCHDOG_EXIT_CRASH);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

void clog_WatchdogInstall(void) {
    if (InterlockedExchange(&watchdog_installed, 1))
        return;

    watchdog_tls = TlsAlloc();
    watchdog_prevFilter = SetUnhandledExceptionFilter(watchdog_UnhandledFilter);
    signal(SIGABRT, watchdog_AbortHandler);
}

static unsigned __stdcall watchdog_ThreadMain(void *p) {
    watchdog_Task *task = (watchdog_Task *)p;

    if (watchdog_tls != TLS_OUT_OF_INDEXES)
        TlsSetValue(watchdog_tls, task);
    task->Fn(task->Ctx);
    watchdog_WorkerDone(task);
    return 0;
}

int clog_RunWithTimeout(const char *name, DWORD timeoutMs, clog_TaskFn fn, void *ctx, DWORD *detail) {
    watchdog_Task *task;
    HANDLE thread;
    DWORD wait, exitCode = 0;
    int result;

    if (detail)
        *detail = 0;

    clog_WatchdogInstall();

    if (watchdog_abandoned >= WATCHDOG_MAX_ABANDONED) {
        if (clog_errlog)
            clog_errlog("watchdog: not starting %s, %ld timed-out workers are still running", name, (long)watchdog_abandoned);
        if (detail)
            *detail = ERROR_TOO_MANY_TCBS;
        return CLOG_TASK_STARTFAIL;
    }

    task = calloc(1, sizeof(*task));
    if (task == NULL) {
        if (detail)
            *detail = ERROR_NOT_ENOUGH_MEMORY;
        return CLOG_TASK_STARTFAIL;
    }
    task->Fn = fn;
    task->Ctx = ctx;
    task->Refs = 2;

    thread = (HANDLE)_beginthreadex(NULL, WATCHDOG_STACK_SIZE, watchdog_ThreadMain, task, 0, NULL);
    if (thread == NULL) {
        if (clog_errlog)
            clog_errlog("watchdog: could not start thread for %s (errno %d)", name, errno);
        if (detail)
            *detail = (DWORD)errno;
        free(task);
        return CLOG_TASK_STARTFAIL;
    }

    wait = WaitForSingleObject(thread, timeoutMs == 0 ? INFINITE : timeoutMs);
    if (wait == WAIT_OBJECT_0) {
        GetExitCodeThread(thread, &exitCode);
        if (exitCode == WATCHDOG_EXIT_CRASH) {
            result = CLOG_TASK_CRASHED;
            if (detail)
                *detail = task->ExceptionCode;
            if (clog_errlog)
                clog_errlog("watchdog: %s crashed (exception 0x%08lX), skipping it: %s", name, (unsigned long)task->ExceptionCode, task->Info);
            strncpy(clog_LastCrashInfo, task->Info, sizeof(clog_LastCrashInfo) - 1);
            clog_LastCrashInfo[sizeof(clog_LastCrashInfo) - 1] = '\0';
        } else {
            result = CLOG_TASK_OK;
        }
    } else {
        // Leave the worker running; it owns the task (and the caller's ctx) until it ends.
        // Flag first: the worker may finish right now, and its decrement may land before ours.
        InterlockedExchange(&task->Abandoned, 1);
        InterlockedIncrement(&watchdog_abandoned);
        result = CLOG_TASK_TIMEOUT;
        if (detail)
            *detail = timeoutMs;
        if (clog_errlog)
            clog_errlog("watchdog: %s did not finish within %lu ms, abandoned it", name, (unsigned long)timeoutMs);
    }

    CloseHandle(thread);
    watchdog_Release(task);
    return result;
}
