#include "arena.h"
#include "clientlog.h"

#define NDP_KEY "SOFTWARE\\Microsoft\\NET Framework Setup\\NDP\\"

static BOOL dotnet_FrameworkInstalled(const char *path) {
    static const char *const names[] = {"Install", "InstallSuccess"};
    for (size_t i = 0; i < lengthof(names); i++) {
        DWORD installed, size = sizeof(installed);
        if (RegGetValueA(HKEY_LOCAL_MACHINE, path, names[i],
                         RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6432KEY, NULL,
                         &installed, &size) == ERROR_SUCCESS)
            return installed == 1;
    }
    return FALSE;
}

static void dotnet_FrameworkEntry(clog_Arena *a, const char *path, const char *versionPath,
                                  const char *label, int *found) {
    DWORD size, release;
    char version[128], releaseText[16] = "-";
    if (!dotnet_FrameworkInstalled(path)) return;

    size = sizeof(version);
    if (RegGetValueA(HKEY_LOCAL_MACHINE, versionPath, "Version",
                     RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY, NULL,
                     version, &size) != ERROR_SUCCESS)
        version[0] = '\0';

    size = sizeof(release);
    if (RegGetValueA(HKEY_LOCAL_MACHINE, path, "Release",
                     RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6432KEY, NULL,
                     &release, &size) == ERROR_SUCCESS)
        snprintf(releaseText, sizeof(releaseText), "%lu", (unsigned long)release);

    clog_ArenaAppend(a, "%s\t%s\t%s\n", label, version[0] ? version : "-", releaseText);
    *found = 1;
}

/* Walks NDP\vX and NDP\vX\<Client|Full>; numeric subkeys are language packs and are skipped. */
static void dotnet_FrameworkScan(clog_Arena *a, const char *parent, const char *parentLabel,
                                 int *found) {
    char path[256];
    HKEY key;
    int n = snprintf(path, sizeof(path), "%s%s", NDP_KEY, parent);
    if (n < 0 || (size_t)n >= sizeof(path)) return;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, path, 0, KEY_READ | KEY_WOW64_32KEY,
                      &key) != ERROR_SUCCESS)
        return;

    char name[128];
    for (DWORD i = 0; ; i++) {
        DWORD size = sizeof(name);
        if (RegEnumKeyExA(key, i, name, &size, NULL, NULL, NULL, NULL) != ERROR_SUCCESS)
            break;
        if (!parent[0] && name[0] != 'v') continue;

        char childPath[256], childLabel[256];
        n = snprintf(childPath, sizeof(childPath), "%s%s%s%s", NDP_KEY, parent,
                     parent[0] ? "\\" : "", name);
        if (n < 0 || (size_t)n >= sizeof(childPath)) continue;

        if (!parent[0]) {
            snprintf(childLabel, sizeof(childLabel), "%s", name + 1);
            dotnet_FrameworkEntry(a, childPath, childPath, childLabel, found);
            dotnet_FrameworkScan(a, name, childLabel, found);
        } else if (name[0] < '0' || name[0] > '9') {
            snprintf(childLabel, sizeof(childLabel), "%s %s", parentLabel, name);
            dotnet_FrameworkEntry(a, childPath, childPath, childLabel, found);
        }
    }
    RegCloseKey(key);
}

static void dotnet_Framework(clog_Arena *a, int *found) {
    DWORD size;
    char install10[16];

    size = sizeof(install10);
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\.NETFramework\\Policy\\v1.0",
                     "3705", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY, NULL,
                     install10, &size) == ERROR_SUCCESS && strcmp(install10, "1") == 0) {
        clog_ArenaAppend(a, "1.0\t-\t-\n");
        *found = 1;
    }

    dotnet_FrameworkScan(a, "", "", found);
}

static BOOL dotnet_IIS(clog_Arena *a) {
    const char *key = "SOFTWARE\\Microsoft\\InetStp";
    clog_ArenaAppend(a, "[dotnet_iis]\n");
    DWORD major, minor, size = sizeof(major);
    LONG status = RegGetValueA(HKEY_LOCAL_MACHINE, key, "MajorVersion",
                               RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY,
                               NULL, &major, &size);
    if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) {
        clog_ArenaAppend(a,"(IIS not installed)\n");
        return FALSE;
    }
    if (status != ERROR_SUCCESS) {
        clog_ArenaAppend(a, "(Error: cannot read IIS version %ld)\n", status);
        return FALSE;
    }

    size = sizeof(minor);
    status = RegGetValueA(HKEY_LOCAL_MACHINE, key, "MinorVersion",
                          RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY,
                          NULL, &minor, &size);
    if (status != ERROR_SUCCESS) {
        clog_ArenaAppend(a, "(Error: cannot read IIS version %ld)\n", status);
        return FALSE;
    }
    clog_ArenaAppend(a, "Product\tVersion\nIIS\t%lu.%lu\n\n",
                     (unsigned long)major, (unsigned long)minor);
    return major >= 7;
}

static void dotnet_IISModules(clog_Arena *a) {
    static const char script[] =
#include <iis_modules_script.h>
        ;
    char windows[MAX_PATH], command[4096];
    BOOL wow64 = FALSE;
    clog_ArenaAppend(a, "[dotnet_iis_modules]\n");
    UINT len = GetWindowsDirectoryA(windows, sizeof(windows));
    if (!len || len >= sizeof(windows)) {
        clog_ArenaAppend(a, "(IIS modules error: cannot locate Windows directory)\n");
        return;
    }
    if (!IsWow64Process(GetCurrentProcess(), &wow64)) {
        clog_ArenaAppend(a, "(IIS modules error: cannot determine process architecture)\n");
        return;
    }
    int n = snprintf(command, sizeof(command),
                     "\"%s\\%s\\WindowsPowerShell\\v1.0\\powershell.exe\" "
                     "-NoProfile -NonInteractive -Command \"%s\"",
                     windows, wow64 ? "Sysnative" : "System32", script);
    if (n < 0 || (size_t)n >= sizeof(command)) {
        clog_ArenaAppend(a, "(IIS modules error: command too long)\n");
        return;
    }
    clog_ArenaAppend(a, "Type\tKind\tName\tVersion\tPrecondition\tImage or assembly\n");
    clog_utils_RunCmdSynchronouslyWithTimeout(command, *a, 15000);
    clog_ArenaAppend(a, "\n");
}

static void dotnet_Versions(clog_Arena *a, const char *root, const char *arch,
                            const char *directory, const char *label, int *found) {
    char pattern[MAX_PATH];
    WIN32_FIND_DATAA entry;
    int n = snprintf(pattern, sizeof(pattern), "%s\\%s\\*", root, directory);
    if (n < 0 || (size_t)n >= sizeof(pattern)) {
        clog_ArenaAppend(a, "(Error: .NET version path too long %s)\n", arch);
        return;
    }
    HANDLE search = FindFirstFileA(pattern, &entry);
    if (search == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
            clog_ArenaAppend(a, "(Error: cannot enumerate %s (%lu))\n",
                             pattern, (unsigned long)error);
        return;
    }
    clog_Defer(a, search, RETURN_INT, &FindClose);
    do {
        if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            entry.cFileName[0] >= '0' && entry.cFileName[0] <= '9') {
            clog_ArenaAppend(a, "%s\t%s\t%s\t%s\n",
                             label, entry.cFileName, arch, root);
            *found = 1;
        }
    } while (FindNextFileA(search, &entry));
    DWORD error = GetLastError();
    if (error != ERROR_NO_MORE_FILES)
        clog_ArenaAppend(a, "(Error: cannot enumerate %s (%lu))\n",
                         pattern, (unsigned long)error);
    clog_PopDefer(a);
}

static void dotnet_Runtimes(clog_Arena *a, const char *root, const char *arch,
                            int *found) {
    static const char *families[] = {
        "Microsoft.NETCore.App", "Microsoft.AspNetCore.App",
        "Microsoft.AspNetCore.All", "Microsoft.WindowsDesktop.App"
    };
    char directory[128];
    for (size_t i = 0; i < lengthof(families); i++) {
        snprintf(directory, sizeof(directory), "shared\\%s", families[i]);
        dotnet_Versions(a, root, arch, directory, families[i], found);
    }
    dotnet_Versions(a, root, arch, "sdk", ".NET SDK", found);
}

static void dotnet_Architecture(clog_Arena *a, const char *arch,
                                const char *fallback, int x64_on_arm64, int *found) {
    char key[128], root[MAX_PATH], base[MAX_PATH];
    DWORD size;
    LONG status;
    snprintf(key, sizeof(key), "SOFTWARE\\dotnet\\Setup\\InstalledVersions\\%s", arch);
    size = sizeof(root);
    status = RegGetValueA(HKEY_LOCAL_MACHINE, key, "InstallLocation",
                          RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_SUBKEY_WOW6432KEY,
                          NULL, root, &size);
    if (status != ERROR_SUCCESS || !root[0]) {
        size = sizeof(root);
        status = RegGetValueA(HKEY_LOCAL_MACHINE, key, "InstallLocation",
                              RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_SUBKEY_WOW6464KEY,
                              NULL, root, &size);
    }
    if (status != ERROR_SUCCESS || !root[0]) {
        DWORD len = GetEnvironmentVariableA(fallback, base, sizeof(base));
        if (!len && sizeof(void *) == 8 && strcmp(fallback, "ProgramW6432") == 0)
            len = GetEnvironmentVariableA("ProgramFiles", base, sizeof(base));
        if (!len || len >= sizeof(base)) return;
        int n = snprintf(root, sizeof(root), "%s\\dotnet%s", base,
                         x64_on_arm64 ? "\\x64" : "");
        if (n < 0 || (size_t)n >= sizeof(root)) {
            clog_ArenaAppend(a, "(Error: .NET installation path too long %s)\n", arch);
            return;
        }
    }
    dotnet_Runtimes(a, root, arch, found);
}

void clog_dotnet(clog_Arena scratch) {
    SYSTEM_INFO system;
    int found = 0;
    clog_ArenaAppend(&scratch, "[dotnet_framework]\nFramework\tVersion\tRelease\n");
    dotnet_Framework(&scratch, &found);
    if (!found) clog_ArenaAppend(&scratch, "(No .NET Framework found)\n");
    clog_ArenaAppend(&scratch, "\n");

    found = 0;
    clog_ArenaAppend(&scratch, "[dotnet_runtime]\nProduct\tVersion\tArchitecture\tPath\n");
    GetNativeSystemInfo(&system);
    if (system.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL) {
        dotnet_Architecture(&scratch, "x86", "ProgramFiles", 0, &found);
    } else {
        dotnet_Architecture(&scratch, "x86", "ProgramFiles(x86)", 0, &found);
        if (system.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64) {
            dotnet_Architecture(&scratch, "arm64", "ProgramW6432", 0, &found);
            dotnet_Architecture(&scratch, "x64", "ProgramW6432", 1, &found);
        } else {
            dotnet_Architecture(&scratch, "x64", "ProgramW6432", 0, &found);
        }
    }
    if (!found) clog_ArenaAppend(&scratch, "(No .NET runtimes or SDKs found)\n");
    clog_utils_TrimTrailingNewlines(&scratch, NULL);
    clog_ArenaAppend(&scratch, "\n\n");

    if (dotnet_IIS(&scratch))
        dotnet_IISModules(&scratch);
    else
        clog_ArenaAppend(&scratch, "[dotnet_iis_modules]\n"
                                   "(IIS modules not listed: IIS 7 or later is not installed)\n");
    clog_utils_TrimTrailingNewlines(&scratch, NULL);
    clog_ArenaAppend(&scratch, "\n\n");
}

#ifdef STANDALONE
int main(void) {
    clog_ArenaState *st = clog_ArenaMake(0x10000);
    clog_dotnet(st->Memory);
    printf("%s", st->Start);
    clog_ArenaFreeAll(st);
    return 0;
}
#endif
