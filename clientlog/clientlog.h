#pragma once

#include "arena.h"
#include <stdio.h>
#include <wtypesbase.h>

#define STR__IMPL(x) #x
#define STR(x) STR__IMPL(x) // indirection to expand macros in x
#define lengthof(x) (sizeof(x) / sizeof(*(x)))

#define LOG_DEBUG(...) \
    if (clog_mrlog) clog_mrlog("\n" __VA_ARGS__);
extern void (*clog_mrlog)(char *fmt, ...);

/* startup args context */
void clog_set_start_args(int argc, char **argv);
int clog_get_start_argc(void);
char **clog_get_start_argv(void);

void clientlog(char *mrmachine, void (*mrsend)(char *machine, char *message),
               void (*mrlog)(char *fmt, ...), const char *cfgCachePath);

/* watchdog: run a function on a worker thread with a timeout, contained against crashes */
#define CLOG_TASK_OK 0
#define CLOG_TASK_TIMEOUT 1
#define CLOG_TASK_CRASHED 2
#define CLOG_TASK_STARTFAIL 3
typedef void (*clog_TaskFn)(void *ctx);
/* timeoutMs == 0 means no timeout (crashes are still contained).
 * detail: timeout in ms, exception code or errno depending on the result. */
int clog_RunWithTimeout(const char *name, DWORD timeoutMs, clog_TaskFn fn, void *ctx, DWORD *detail);
void clog_WatchdogInstall(void);
int clog_ResolveAddr(void *addr, char *path, size_t pathSize, unsigned long *off, ULONGLONG *vma);
int clog_UnwindStack(CONTEXT *ctx, void **frames, int max); // frames[0] = fault address, rest = call sites
int clog_FormatAddr(char *buf, size_t size, void *addr); // "module+0xOFF (0xVMA)", VMA is for addr2line
const char *clog_ExceptionName(DWORD code);
extern char clog_LastCrashInfo[640]; // fault location and backtrace of the last crashed task
/* Optional hooks set by the host: configured default timeout in ms for clientlog
 * sections (return (DWORD)-1 if unconfigured), and an always-on error logger. */
extern DWORD (*clog_timeout_lookup)(const char *name);
extern void (*clog_errlog)(char *fmt, ...);
#define CLOG_TIMEOUT_UNSET ((DWORD)-1)
#define CLOG_DEFAULT_TIMEOUT_S 60

/* utils */
LPSTR clog_utils_ClampString(LPSTR str, LPSTR out, size_t outSize);
LPSTR clog_utils_PrettyBytes(ULONGLONG bytes, DWORD target, LPSTR out);
enum clog_utils_PrettyTimestampFlags {
    clog_utils_TIMESTAMP_DATE = 1,
    clog_utils_TIMESTAMP_CLOCK,
    clog_utils_TIMESTAMP_DATETIME,
};
LPSTR clog_utils_PrettySystemtime(SYSTEMTIME *t, UINT8 flags, LPSTR out, size_t outSize);
DWORD clog_utils_RunCmdSynchronously(CHAR *cmdline, clog_Arena scratch);
DWORD clog_utils_RunCmdSynchronouslyWithTimeout(CHAR *cmdline, clog_Arena scratch, DWORD timeoutMs);
DWORD clog_utils_RunCmdSynchronouslyToBuffer(CHAR *cmdline, CHAR *buffer, size_t bufferSize);
void clog_utils_TrimTrailingNewlines(clog_Arena *scratch, BYTE *from);
typedef BOOL (*clog_utils_ConfigSectionLineFn)(const CHAR *path, DWORD lineNo,
                                               const CHAR *line, void *ctx);
BOOL clog_utils_ReadConfigSection(const CHAR *path, const CHAR *sectionName,
                                  clog_utils_ConfigSectionLineFn onLine,
                                  void *ctx);

BOOL clog_utils_BuildLocalConfigPath(CHAR *path, size_t pathSize);

/* applications */
void clog_applications(clog_Arena scratch);

/* bios */
void clog_bios(clog_Arena scratch);

/* domain */
void clog_domain(clog_Arena scratch);

/* dotnet */
void clog_dotnet(clog_Arena scratch);

/* certificates */
void clog_certificates(clog_Arena scratch);

/* clientversion */
void clog_clientversion(clog_Arena scratch);

/* looptimes: durations in ms of each clientlog section and status test.
 * Names must be string literals (stored by pointer). */
void clog_looptime_record(const char *name, DWORD ms);
void clog_looptimes(clog_Arena scratch);

/* clock */
void clog_clock(clog_Arena scratch);

/* cpuinfo */
void clog_cpuinfo(clog_Arena scratch);

/* date */
void clog_date(clog_Arena scratch);

/* startargs */
void clog_startargs(clog_Arena scratch);

/* diskinfo */
void clog_diskinfo(clog_Arena scratch);

/* eventlog */
void clog_eventlog(DWORD maxNumEvents, clog_Arena scratch);

/* ipconfig */
void clog_ipconfig(clog_Arena scratch);

/* kbs */
void clog_kbs(clog_Arena scratch);

/* osversion */
void clog_osversion(clog_Arena scratch);

/* processes + topprocesses */
typedef void *processes_Handle;
processes_Handle clog_processes_StartQuery(clog_Arena *a);
void clog_processes_EndAppendQuery(processes_Handle h, clog_Arena *a);

/* reboots */
void clog_reboots(DWORD maxNumReboots, clog_Arena scratch);

/* registry */
void clog_registry(const char *cfgCachePath, clog_Arena scratch);

/* runningservices */
void clog_runningservices(clog_Arena scratch);

/* who */
void clog_who(DWORD maxNumSessions, clog_Arena scratch);

/* Windows Server features */
void clog_windows_features(const char *cfgCachePath, clog_Arena scratch);

/* winmemory */
void clog_winmemory(clog_Arena scratch);

/* winroute */
void clog_winroute(clog_Arena scratch);

/* winports + winportsused */
void clog_winports(clog_Arena scratch);

/* tcpconnections */
void clog_tcp_connections(const char *cfgCachePath, clog_Arena scratch);

/* winuptime */
void clog_winuptime(clog_Arena scratch);
