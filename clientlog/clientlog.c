#include "clientlog.h"

static int clog_start_argc = 0;
static char **clog_start_argv = NULL;

#define RUN(f, args...)                                            \
    do {                                                           \
        if (clog_mrlog) clog_mrlog("\nClientlog running " #f "(" #args ")"); \
        DWORD clog_t0_ = GetTickCount();                           \
        f(args);                                                   \
        clog_looptime_record(#f, GetTickCount() - clog_t0_);       \
    } while (0)

void (*clog_mrlog)(char *fmt, ...) = NULL;

static const char *clog_cfgCachePath = NULL;

// A bare "disable" line under [clientlog:<section>] (or [<section>]) turns the section off.
static BOOL clog_DisableLine(const CHAR *path, DWORD lineNo, const CHAR *line,
                             void *ctx) {
    CHAR command[16], extra[2];

    if (sscanf(line, "%15s %1s", command, extra) == 1 &&
        _stricmp(command, "disable") == 0) {
        LOG_DEBUG("\tclientlog.c: Section disabled by %s:%lu.", path, lineNo);
        *(BOOL *)ctx = TRUE;
    }
    return TRUE;
}

static int clog_section_enabled(const char *name) {
    CHAR localPath[MAX_PATH];
    BOOL disabled = FALSE;

    if (clog_cfgCachePath)
        clog_utils_ReadConfigSection(clog_cfgCachePath, name, clog_DisableLine,
                                     &disabled);
    if (clog_utils_BuildLocalConfigPath(localPath, sizeof(localPath)))
        clog_utils_ReadConfigSection(localPath, name, clog_DisableLine,
                                     &disabled);
    if (disabled)
        LOG_DEBUG("Clientlog section %s disabled", name);
    return !disabled;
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
#define SECTION(name, f, args...)                      \
    do {                                               \
        if (!clog_section_enabled(name)) break;        \
        if (!first) clog_ArenaAppend(&arena, "\n");    \
        first = 0;                                     \
        RUN(f, args);                                  \
    } while (0)

    SECTION("date", clog_date, arena);
    SECTION("startargs", clog_startargs, arena);
    SECTION("osversion", clog_osversion, arena);
    SECTION("winuptime", clog_winuptime, arena);
    SECTION("bios", clog_bios, arena);
    SECTION("domain", clog_domain, arena);
    SECTION("who", clog_who, 10, arena);
    SECTION("cpuinfo", clog_cpuinfo, arena);
    SECTION("diskinfo", clog_diskinfo, arena);
    SECTION("winmemory", clog_winmemory, arena);
    SECTION("ipconfig", clog_ipconfig, arena);
    SECTION("winroute", clog_winroute, arena);
    SECTION("winports", clog_winports, arena);
    SECTION("tcp_connections", clog_tcp_connections, cfgCachePath, arena);

    // The CPU sample window must not overlap other collection, or MrBig would
    // measure its own work as high CPU usage. The window is spent idle instead.
    if (clog_section_enabled("processes")) {
        LOG_DEBUG("Clientlog start processes query");
        processes_Handle hProcesses = clog_processes_StartQuery(&arena);
        if (!first) clog_ArenaAppend(&arena, "\n");
        first = 0;
        RUN(clog_processes_EndAppendQuery, hProcesses, &arena);
    }

    SECTION("runningservices", clog_runningservices, arena);
    SECTION("eventlog", clog_eventlog, 5, arena);
    SECTION("applications", clog_applications, arena);
    SECTION("dotnet", clog_dotnet, arena);
    SECTION("windows_features", clog_windows_features, cfgCachePath, arena);
    SECTION("kbs", clog_kbs, arena);
    SECTION("certificates", clog_certificates, arena);
    SECTION("registry", clog_registry, cfgCachePath, arena);
    SECTION("reboots", clog_reboots, 5, arena);
    SECTION("looptimes", clog_looptimes, arena);
    SECTION("clientversion", clog_clientversion, arena);
    SECTION("clock", clog_clock, arena);
    SECTION("arena", clog_arena_usage, arena);
#undef SECTION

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
