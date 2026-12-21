#include "clientlog.h"

static int clog_start_argc = 0;
static char **clog_start_argv = NULL;

void (*clog_mrlog)(char *fmt, ...) = NULL;

static const char *clog_cfgCachePath = NULL;

typedef struct {
    BOOL Disabled;
    DWORD TimeoutMs; // CLOG_TIMEOUT_UNSET unless a "timeout <seconds>" line was found
} clog_SectionConfig;

// A bare "disable" line under [clientlog:<section>] turns the section off.
// "timeout <seconds>" sets how long the section may run (0 = no limit).
static BOOL clog_SectionLine(const CHAR *path, DWORD lineNo, const CHAR *line,
                             void *ctx) {
    clog_SectionConfig *cfg = (clog_SectionConfig *)ctx;
    CHAR command[16], extra[2];
    unsigned long seconds;

    if (sscanf(line, "%15s %1s", command, extra) == 1 &&
        _stricmp(command, "disable") == 0) {
        LOG_DEBUG("\tclientlog.c: Section disabled by %s:%lu.", path, lineNo);
        cfg->Disabled = TRUE;
    } else if (sscanf(line, "%15s %lu %1s", command, &seconds, extra) == 2 &&
               _stricmp(command, "timeout") == 0) {
        LOG_DEBUG("\tclientlog.c: Section timeout %lus set by %s:%lu.", seconds, path, lineNo);
        cfg->TimeoutMs = seconds > MAXDWORD / 1000 ? 0 : (DWORD)seconds * 1000;
    }
    return TRUE;
}

static clog_SectionConfig clog_read_section_config(const char *name) {
    CHAR localPath[MAX_PATH];
    clog_SectionConfig cfg = {FALSE, CLOG_TIMEOUT_UNSET};

    if (clog_cfgCachePath)
        clog_utils_ReadConfigSection(clog_cfgCachePath, name, clog_SectionLine, &cfg);
    if (clog_utils_BuildLocalConfigPath(localPath, sizeof(localPath)))
        clog_utils_ReadConfigSection(localPath, name, clog_SectionLine, &cfg);
    if (cfg.Disabled)
        LOG_DEBUG("Clientlog section %s disabled", name);
    return cfg;
}

static DWORD clog_section_timeout_ms(const clog_SectionConfig *cfg, const char *name) {
    DWORD ms = cfg->TimeoutMs;

    if (ms == CLOG_TIMEOUT_UNSET && clog_timeout_lookup)
        ms = clog_timeout_lookup("clientlog"); // [clientlog] / top-level default
    if (ms == CLOG_TIMEOUT_UNSET)
        ms = CLOG_DEFAULT_TIMEOUT_S * 1000;
    return ms;
}

typedef struct {
    clog_ArenaState *Private; // scratch arena owned by the worker; leaked if the worker is abandoned
    clog_TaskFn Fn;
    volatile int Overflowed;
} clog_SectionRun;

// Runs on the worker thread. A full arena longjmps, so the jump target must live on this thread.
static void clog_section_trampoline(void *p) {
    clog_SectionRun *run = (clog_SectionRun *)p;

    if (setjmp(run->Private->MemoryErrorHandler)) {
        run->Overflowed = 1;
        return;
    }
    run->Fn(&run->Private->Memory);
}

// Runs a section so that a hang, crash or buffer overflow in it only costs that section.
// The section writes to a private arena: a hung worker is abandoned, not killed, so it
// must never touch memory the caller goes on to use. Output is copied over on success.
static void clog_run_section(const char *name, const char *loopName, DWORD timeoutMs,
                             clog_TaskFn fn, clog_Arena *arena) {
    clog_ArenaState *state = (clog_ArenaState *)arena->State;
    clog_SectionRun *run = calloc(1, sizeof(*run));
    DWORD detail = 0;
    DWORD t0 = GetTickCount();
    int result = CLOG_TASK_STARTFAIL;

    if (clog_mrlog) clog_mrlog("\nClientlog running %s", name);

    if (run != NULL) {
        run->Private = clog_ArenaMake((size_t)(arena->End - state->CurrentStart));
        run->Fn = fn;
        if (run->Private->Start != NULL)
            result = clog_RunWithTimeout(name, timeoutMs, clog_section_trampoline, run, &detail);
        else
            detail = ERROR_NOT_ENOUGH_MEMORY;
    } else {
        detail = ERROR_NOT_ENOUGH_MEMORY;
    }

    clog_looptime_record(loopName, GetTickCount() - t0);

    if (result != CLOG_TASK_TIMEOUT && run != NULL) {
        // The worker is finished, so its arena can be read and released.
        clog_ArenaState *priv = run->Private;
        size_t len = (size_t)(priv->CurrentStart - priv->Start);
        int ok = result == CLOG_TASK_OK && !run->Overflowed;

        if (ok) {
            memcpy(state->CurrentStart, priv->Start, len);
            state->CurrentStart += len;
        } else {
            result = result == CLOG_TASK_OK ? -1 : result;
        }
        clog_PopDeferAll(&priv->Memory);
        clog_ArenaFreeAll(priv);
        free(run);
        if (ok)
            return;
    }

    if (clog_errlog) clog_errlog("clientlog section %s failed (result %d)", name, result);
    clog_ArenaAppend(arena, "[%s]\n", name);
    switch (result) {
    case CLOG_TASK_TIMEOUT:
        clog_ArenaAppend(arena, "(Section timed out after %lu s and was skipped)", (unsigned long)(detail / 1000));
        break;
    case CLOG_TASK_CRASHED:
        clog_ArenaAppend(arena, "(Section crashed, exception code 0x%08lX, and was skipped)\n%s", (unsigned long)detail, clog_LastCrashInfo);
        break;
    case CLOG_TASK_STARTFAIL:
        clog_ArenaAppend(arena, "(Section could not be started, error %lu)", (unsigned long)detail);
        break;
    default:
        clog_ArenaAppend(arena, "(Section output did not fit in the report buffer and was skipped)");
        break;
    }
    clog_ArenaAppend(arena, "\n");
}

void clog_set_start_args(int argc, char **argv) {
    clog_start_argc = argc;
    clog_start_argv = argv;
}

int clog_get_start_argc(void) {
    return clog_start_argc;
}

char **clog_get_start_argv(void) {
    return clog_start_argv;
}

static void clog_arena_usage(clog_Arena arena) {
    clog_ArenaState *state = (clog_ArenaState *)arena.State;
    size_t capacity = (size_t)(state->End - state->Start);
    size_t report = (size_t)(state->CurrentStart - state->Start);
    size_t scratch = (size_t)(state->End - arena.End);
    size_t used = report + scratch;
    size_t peak = state->PeakUsed;
    unsigned long usedPercent = capacity ? (unsigned long)((ULONGLONG)used * 10000 / capacity) : 0;
    unsigned long peakPercent = capacity ? (unsigned long)((ULONGLONG)peak * 10000 / capacity) : 0;

    clog_ArenaAppend(&arena, "[arena]\n");
    clog_ArenaAppend(&arena, "capacity %lu bytes\n", (unsigned long)capacity);
    clog_ArenaAppend(&arena, "report_before_section %lu bytes\n", (unsigned long)report);
    clog_ArenaAppend(&arena, "scratch_before_section %lu bytes\n", (unsigned long)scratch);
    clog_ArenaAppend(&arena, "used_before_section %lu bytes (%lu.%02lu%%)\n",
                     (unsigned long)used, usedPercent / 100, usedPercent % 100);
    clog_ArenaAppend(&arena, "peak_before_section %lu bytes (%lu.%02lu%%)\n",
                     (unsigned long)peak, peakPercent / 100, peakPercent % 100);
}


static void clog_processes_Run(clog_Arena *arena) {
    processes_Handle hProcesses = clog_processes_StartQuery(arena);
    clog_processes_EndAppendQuery(hProcesses, arena);
}

// One entry per section, in report order: X(name, loop-time name, call).
// The call sees `arena` (by value, as the section functions take it) and `parena`
// (the real arena, for sections whose query state is allocated from it).
#define CLOG_SECTIONS(X) \
    X(date, "clog_date", clog_date(arena)) \
    X(startargs, "clog_startargs", clog_startargs(arena)) \
    X(osversion, "clog_osversion", clog_osversion(arena)) \
    X(winuptime, "clog_winuptime", clog_winuptime(arena)) \
    X(bios, "clog_bios", clog_bios(arena)) \
    X(domain, "clog_domain", clog_domain(arena)) \
    X(who, "clog_who", clog_who(10, arena)) \
    X(cpuinfo, "clog_cpuinfo", clog_cpuinfo(arena)) \
    X(diskinfo, "clog_diskinfo", clog_diskinfo(arena)) \
    X(winmemory, "clog_winmemory", clog_winmemory(arena)) \
    X(ipconfig, "clog_ipconfig", clog_ipconfig(arena)) \
    X(winroute, "clog_winroute", clog_winroute(arena)) \
    X(winports, "clog_winports", clog_winports(arena)) \
    X(tcp_connections, "clog_tcp_connections", clog_tcp_connections(clog_cfgCachePath, arena)) \
    X(processes, "clog_processes", clog_processes_Run(parena)) \
    X(runningservices, "clog_runningservices", clog_runningservices(arena)) \
    X(eventlog, "clog_eventlog", clog_eventlog(5, arena)) \
    X(applications, "clog_applications", clog_applications(arena)) \
    X(dotnet, "clog_dotnet", clog_dotnet(arena)) \
    X(windows_features, "clog_windows_features", clog_windows_features(clog_cfgCachePath, arena)) \
    X(kbs, "clog_kbs", clog_kbs(arena)) \
    X(certificates, "clog_certificates", clog_certificates(arena)) \
    X(registry, "clog_registry", clog_registry(clog_cfgCachePath, arena)) \
    X(reboots, "clog_reboots", clog_reboots(5, arena)) \
    X(looptimes, "clog_looptimes", clog_looptimes(arena)) \
    X(clientversion, "clog_clientversion", clog_clientversion(arena)) \
    X(clock, "clog_clock", clog_clock(arena))

#define CLOG_DEFINE_THUNK(name, loop, call)  \
    static void clog_thunk_##name(void *p) {   \
        clog_Arena *parena = (clog_Arena *)p;  \
        clog_Arena arena = *parena;            \
        (void)arena;                           \
        call;                                  \
    }
CLOG_SECTIONS(CLOG_DEFINE_THUNK)
#undef CLOG_DEFINE_THUNK

void clientlog(char *mrmachine, void (*mrsend)(char *machine, char *message),
               void (*mrlog)(char *fmt, ...), const char *cfgCachePath) {
    clog_mrlog = mrlog;
    LOG_DEBUG("Clientlog start");
    clog_ArenaState *arenaState = clog_ArenaMake(0x200000); // 2 MiB
    clog_Arena arena = arenaState->Memory;

    LOG_DEBUG("Clientlog setup");
    clog_DeferError(&arena, errorcode) {
        LOG_DEBUG("Clientlog error, code %d", errorcode);
        LPSTR errormessage = "\n(Clientlog ran into a problem, error code %d)";
        sprintf((char *)arenaState->CurrentStart - 1 - strlen(errormessage), errormessage, errorcode);

        LOG_DEBUG("Clientlog error mrsend");
        mrsend(mrmachine, (char *)arenaState->Start);

        LOG_DEBUG("Clientlog error teardown");
        clog_PopDeferAll(&arena);
        clog_ArenaFreeAll(arenaState);

        LOG_DEBUG("Clientlog error end");
        return;
    }

    LOG_DEBUG("Clientlog start message");
    clog_ArenaAppend(&arena, "client %s.windows windows\n", mrmachine);
    clog_ArenaAppend(&arena, "\n");

    // Each test must run clog_utils_TrimTrailingNewlines and append a newline after,
    // to ensure that the output is well-formed and does not have trailing newlines before the next section.
    // We want to have a single newline between sections, and no trailing newlines at the end of the output.

    clog_cfgCachePath = cfgCachePath;

    // Sections are separated by a single newline, written before each section
    // except the first, so that disabled sections leave no stray blank lines.
    int first = 1;
#define CLOG_RUN_SECTION(name, loop, call)                                          \
    do {                                                                            \
        clog_SectionConfig cfg_ = clog_read_section_config(#name);                  \
        if (cfg_.Disabled) break;                                                   \
        if (!first) clog_ArenaAppend(&arena, "\n");                                 \
        first = 0;                                                                  \
        clog_run_section(#name, loop, clog_section_timeout_ms(&cfg_, #name),        \
                         clog_thunk_##name, &arena);                                \
    } while (0);

    // The CPU sample window must not overlap other collection, or MrBig would
    // measure its own work as high CPU usage; processes sits between its neighbours
    // in this list so the window is spent idle instead.
    CLOG_SECTIONS(CLOG_RUN_SECTION)
#undef CLOG_RUN_SECTION

    // Reports on the real arena, so it runs here rather than on a section's private one.
    if (!clog_read_section_config("arena").Disabled) {
        if (!first) clog_ArenaAppend(&arena, "\n");
        clog_arena_usage(arena);
    }

    LOG_DEBUG("Clientlog mrsend\n");
    mrsend(mrmachine, (char *)arenaState->Start);

    LOG_DEBUG("Clientlog teardown");
    clog_PopDeferAll(&arena);
    clog_ArenaFreeAll(arenaState);

    LOG_DEBUG("Clientlog end");
}

#ifdef CLIENTLOGEXE
void sendfn(char *machine, char *message) {
    printf("%s", message);
}

void logfn(char *fmt, ...) {
    va_list vargs;
    va_start(vargs, fmt);
    vprintf(fmt, vargs);
    va_end(vargs);
}

int main(int argc, char *argv[]) {
    clientlog("test", &sendfn, &logfn, NULL);
    return 0;
}
#endif
