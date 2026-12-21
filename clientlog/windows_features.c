#include "clientlog.h"

enum {
    WINDOWS_FEATURES_INSTALLED = 1,
    WINDOWS_FEATURES_NOT_INSTALLED = 2,
    WINDOWS_FEATURES_AVAILABLE = 4,
    WINDOWS_FEATURES_NOT_AVAILABLE = 8,
    WINDOWS_FEATURES_INCLUDE_AVAILABLE = 16
};

static BOOL windows_features_ParseFilter(const CHAR *path, DWORD lineNo,
                                         const CHAR *line, void *ctx) {
    CHAR command[16], first[16], second[16], extra[2];
    unsigned int *mask = ctx;
    int count = sscanf(line, "%15s %15s %15s %1s", command, first, second, extra);

    if (count == 1 && _stricmp(command, "disable") == 0) return TRUE;
    if (count == 2 && _stricmp(command, "include") == 0 &&
        _stricmp(first, "available") == 0) {
        *mask |= WINDOWS_FEATURES_INCLUDE_AVAILABLE;
        return TRUE;
    }
    if (count >= 1 && _stricmp(command, "filter") == 0) {
        if (count == 2 && _stricmp(first, "installed") == 0)
            *mask |= WINDOWS_FEATURES_INSTALLED;
        else if (count == 2 && _stricmp(first, "available") == 0)
            *mask |= WINDOWS_FEATURES_AVAILABLE;
        else if (count == 3 && _stricmp(first, "not") == 0 &&
                 _stricmp(second, "installed") == 0)
            *mask |= WINDOWS_FEATURES_NOT_INSTALLED;
        else if (count == 3 && _stricmp(first, "not") == 0 &&
                 _stricmp(second, "available") == 0)
            *mask |= WINDOWS_FEATURES_NOT_AVAILABLE;
        else
            LOG_DEBUG("\twindows_features.c: Invalid filter at %s:%lu: %s.",
                      path, (unsigned long)lineNo, line);
    }
    return TRUE;
}

void clog_windows_features(const char *cfgCachePath, clog_Arena scratch) {
    static const char script[] =
#include <windows_features_script.h>
        ;
    char windows[MAX_PATH], localPath[MAX_PATH], command[4096];
    BOOL wow64 = FALSE;
    UINT len;
    unsigned int mask = 0;

    if (cfgCachePath)
        clog_utils_ReadConfigSection(cfgCachePath, "windows_features",
                                     windows_features_ParseFilter, &mask);
    if (clog_utils_BuildLocalConfigPath(localPath, sizeof(localPath)))
        clog_utils_ReadConfigSection(localPath, "windows_features",
                                     windows_features_ParseFilter, &mask);

    if (mask & WINDOWS_FEATURES_INCLUDE_AVAILABLE) {
        mask &= ~WINDOWS_FEATURES_INCLUDE_AVAILABLE;
        if (mask) mask |= WINDOWS_FEATURES_AVAILABLE;
    } else if (!mask) {
        mask = WINDOWS_FEATURES_NOT_AVAILABLE;
    }

    clog_ArenaAppend(&scratch, "[windows_features]\n");
    len = GetWindowsDirectoryA(windows, sizeof(windows));
    if (!len || len >= sizeof(windows)) {
        clog_ArenaAppend(&scratch, "Windows features error: cannot locate Windows directory\n");
        return;
    }
    if (!IsWow64Process(GetCurrentProcess(), &wow64)) {
        clog_ArenaAppend(&scratch, "Windows features error: cannot determine process architecture\n");
        return;
    }
    int n = snprintf(command, sizeof(command),
                     "\"%s\\%s\\WindowsPowerShell\\v1.0\\powershell.exe\" "
                     "-NoProfile -NonInteractive -Command \"$mask=%u;%s\"",
                     windows, wow64 ? "Sysnative" : "System32", mask, script);
    if (n < 0 || (size_t)n >= sizeof(command)) {
        clog_ArenaAppend(&scratch, "Windows features error: command too long\n");
        return;
    }
    clog_utils_RunCmdSynchronouslyWithTimeout(command, scratch, 60000);
    clog_utils_TrimTrailingNewlines(&scratch, NULL);
    clog_ArenaAppend(&scratch, "\n");
}

#ifdef STANDALONE
void (*clog_mrlog)(char *fmt, ...) = NULL;

int main(void) {
    clog_ArenaState *st = clog_ArenaMake(0x10000);
    clog_windows_features(NULL, st->Memory);
    printf("%s", st->Start);
    clog_ArenaFreeAll(st);
    return 0;
}
#endif
