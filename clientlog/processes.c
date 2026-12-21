#include "arena.h"
#include "clientlog.h"

#include <minwindef.h>
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <tlhelp32.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PROCESSES_BENCHMARK_SECONDS (1)
#define NUM_TOPPROCESSES            (20)

typedef struct {
    PDH_HQUERY Query;
    PDH_HCOUNTER IDProcess, WorkingSet, ProcessorTime;
    HANDLE Event;
    DWORD ErrorCode;
} processes_State;

typedef struct {
    CHAR *Process;
    LONG PID;
    DWORD PPID;
    CHAR *User;
    DOUBLE CPU;
    DOUBLE CPUPct;
    ULONGLONG CPUTimeSecs;
    BOOL HasCPUTime;
    LONGLONG Memory;
    DWORD NumServices;
    CHAR **Services;
} processes_TableRow;

typedef struct {
    DWORD NumRows;
    processes_TableRow *Rows;
    DWORD ErrorCode;
} processes_Table;

typedef struct {
    DWORD PID;
    DWORD PPID;
} processes_PidPair;

static void trim_in_place(char *s) {
    char *start = s;
    char *end;

    while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n')
        start++;

    if (*start == 0)
        return;

    end = start + strlen(start) - 1;
    while (end > start && (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n'))
        *end-- = '\0';

    if (s != start)
        memmove(s, start, strlen(start) + 1);
}

static void strip_surrounding_quotes(char *s) {
    size_t len = strlen(s);
    if (len >= 2 && s[0] == '"' && s[len - 1] == '"') {
        memmove(s, s + 1, len - 1);
        s[len - 2] = '\0';
    }
}

static int split_3_csv(char *line, char *out[3]) {
    char *p = line;
    char *start = line;
    int in_quotes = 0;
    int n = 0;

    trim_in_place(line);

    while (*p) {
        if (*p == '"') {
            in_quotes = !in_quotes;
            p++;
            continue;
        }

        if (*p == ',' && !in_quotes) {
            *p = '\0';
            out[n++] = start;
            start = p + 1;
        }

        p++;
    }

    out[n++] = start;

    for (int i = 0; i < n; i++) {
        strip_surrounding_quotes(out[i]);
        trim_in_place(out[i]);
    }

    return n;
}

static processes_PidPair *processes_BuildPidMap(DWORD *outCount, clog_Arena *a) {
    *outCount = 0;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return NULL;
    clog_Defer(a, snap, RETURN_INT, &CloseHandle);

    PROCESSENTRY32 pe;
    ZeroMemory(&pe, sizeof(pe));
    pe.dwSize = sizeof(pe);

    DWORD count = 0;
    if (Process32First(snap, &pe)) {
        do {
            count++;
        } while (Process32Next(snap, &pe));
    }

    if (count == 0)
        return NULL;

    processes_PidPair *pairs = clog_ArenaAlloc(a, processes_PidPair, count);

    ZeroMemory(&pe, sizeof(pe));
    pe.dwSize = sizeof(pe);

    DWORD i = 0;
    if (Process32First(snap, &pe)) {
        do {
            if (i >= count)
                break;
            pairs[i].PID = pe.th32ProcessID;
            pairs[i].PPID = pe.th32ParentProcessID;
            i++;
        } while (Process32Next(snap, &pe));
    }

    *outCount = i;
    return pairs;
}

static DWORD processes_LookupPPID(DWORD pid, const processes_PidPair *pairs, DWORD count) {
    if (pairs == NULL || count == 0)
        return 0;

    for (DWORD i = 0; i < count; i++) {
        if (pairs[i].PID == pid)
            return pairs[i].PPID;
    }

    return 0;
}

/* Leading part of SYSTEM_PROCESS_INFORMATION (undocumented, stable). */
typedef struct {
    ULONG NextEntryOffset;
    ULONG NumberOfThreads;
    LONGLONG WorkingSetPrivateSize;
    ULONG HardFaultCount;
    ULONG NumberOfThreadsHighWatermark;
    ULONGLONG CycleTime;
    LONGLONG CreateTime;
    LONGLONG UserTime;
    LONGLONG KernelTime;
    USHORT ImageNameLength;
    USHORT ImageNameMaxLength;
    PWSTR ImageNameBuffer;
    LONG BasePriority;
    HANDLE UniqueProcessId;
} processes_NtProcInfo;

typedef LONG(NTAPI *processes_NtQuerySysInfoFn)(ULONG, PVOID, ULONG, PULONG);

static BYTE *processes_ntSnapshot = NULL;
static BOOL processes_ntSnapshotTried = FALSE;

static void processes_NtSnapshotFree(void) {
    free(processes_ntSnapshot);
    processes_ntSnapshot = NULL;
    processes_ntSnapshotTried = FALSE;
}

/* Fallback for processes OpenProcess refuses (protected/system). */
static BOOL processes_NtCPUTimeSecs(DWORD pid, ULONGLONG *secs) {
    if (!processes_ntSnapshotTried) {
        processes_ntSnapshotTried = TRUE;
        HMODULE nt = GetModuleHandleA("ntdll.dll");
        processes_NtQuerySysInfoFn fn =
            nt ? (processes_NtQuerySysInfoFn)(void *)GetProcAddress(nt, "NtQuerySystemInformation") : NULL;
        if (fn == NULL)
            return FALSE;
        ULONG size = 1 << 20;
        for (int tries = 0; tries < 6; tries++) {
            BYTE *buf = malloc(size);
            if (buf == NULL)
                return FALSE;
            ULONG needed = 0;
            LONG st = fn(5 /* SystemProcessInformation */, buf, size, &needed);
            if (st >= 0) {
                processes_ntSnapshot = buf;
                break;
            }
            free(buf);
            if (st != (LONG)0xC0000004) /* STATUS_INFO_LENGTH_MISMATCH */
                return FALSE;
            size = needed + (64 << 10);
        }
    }
    if (processes_ntSnapshot == NULL)
        return FALSE;

    BYTE *p = processes_ntSnapshot;
    for (;;) {
        processes_NtProcInfo *pi = (processes_NtProcInfo *)p;
        if ((DWORD)(ULONG_PTR)pi->UniqueProcessId == pid) {
            *secs = (ULONGLONG)(pi->UserTime + pi->KernelTime) / 10000000ULL;
            return TRUE;
        }
        if (pi->NextEntryOffset == 0)
            return FALSE;
        p += pi->NextEntryOffset;
    }
}

static BOOL processes_GetCPUTimeSecs(DWORD pid, ULONGLONG *secs) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h == NULL)
        return processes_NtCPUTimeSecs(pid, secs);

    FILETIME creation, exitTime, kernel, user;
    BOOL ok = GetProcessTimes(h, &creation, &exitTime, &kernel, &user);
    CloseHandle(h);
    if (!ok)
        return processes_NtCPUTimeSecs(pid, secs);

    ULARGE_INTEGER k, u;
    k.LowPart = kernel.dwLowDateTime;
    k.HighPart = kernel.dwHighDateTime;
    u.LowPart = user.dwLowDateTime;
    u.HighPart = user.dwHighDateTime;
    *secs = (k.QuadPart + u.QuadPart) / 10000000ULL; /* 100 ns units */
    return TRUE;
}

processes_Handle clog_processes_StartQuery(clog_Arena *a) {
    HANDLE eventRes = NULL;
    PDH_HQUERY queryRes = NULL;
    PDH_HCOUNTER idProcess, workingSet, processorTime;

    processes_State *state = clog_ArenaAlloc(a, processes_State, 1);

    state->ErrorCode = PdhOpenQuery(NULL, 0, &queryRes);
    if (state->ErrorCode != ERROR_SUCCESS)
        goto Cleanup;

    state->ErrorCode = PdhAddEnglishCounter(queryRes, "\\Process(*)\\ID Process", 0, &idProcess);
    if (state->ErrorCode != ERROR_SUCCESS)
        goto Cleanup;

    state->ErrorCode = PdhAddEnglishCounter(queryRes, "\\Process(*)\\Working Set - Private", 0, &workingSet);
    if (state->ErrorCode != ERROR_SUCCESS)
        goto Cleanup;

    state->ErrorCode = PdhAddEnglishCounter(queryRes, "\\Process(*)\\% Processor Time", 0, &processorTime);
    if (state->ErrorCode != ERROR_SUCCESS)
        goto Cleanup;

    eventRes = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (eventRes == NULL)
        goto Cleanup;

    PdhCollectQueryData(queryRes);
    state->ErrorCode = PdhCollectQueryDataEx(queryRes, PROCESSES_BENCHMARK_SECONDS, eventRes);
    if (state->ErrorCode != ERROR_SUCCESS)
        goto Cleanup;

    state->Query = queryRes;
    state->IDProcess = idProcess;
    state->WorkingSet = workingSet;
    state->ProcessorTime = processorTime;
    state->Event = eventRes;
    state->ErrorCode = ERROR_SUCCESS;
    return state;

Cleanup:
    if (queryRes != NULL)
        PdhCloseQuery(queryRes);
    if (eventRes != NULL)
        CloseHandle(eventRes);
    return state;
}

CHAR *processes_GetProcessUser(DWORD processID, clog_Arena *a) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processID);
    clog_Defer(a, process, RETURN_INT, &CloseHandle);

    HANDLE processToken = NULL;
    if (!OpenProcessToken(process, TOKEN_QUERY, &processToken))
        return "-";
    clog_Defer(a, processToken, RETURN_INT, &CloseHandle);

    DWORD userSIDbufsize = 0;
    GetTokenInformation(processToken, TokenUser, NULL, 0, &userSIDbufsize);
    BYTE userSID[userSIDbufsize];

    if (!GetTokenInformation(processToken, TokenUser, (TOKEN_USER *)userSID, userSIDbufsize, &userSIDbufsize))
        return "-";

    DWORD userBufsize = 256, domainBufsize = 256;
    CHAR username[userBufsize];
    CHAR domain[domainBufsize];
    SID_NAME_USE type;

    LookupAccountSid(NULL, ((TOKEN_USER *)userSID)->User.Sid,
                     username, &userBufsize, domain, &domainBufsize, &type);

    CHAR *result = clog_ArenaAlloc(a, char, userBufsize + domainBufsize + 2);
    sprintf(result, "%s\\%s", domain, username);
    return result;
}

processes_Table processes_AwaitSummarizeQuery(processes_State *state, clog_Arena *a) {
    processes_Table result = {0};

    result.ErrorCode = WaitForSingleObject(state->Event, PROCESSES_BENCHMARK_SECONDS * 1500);
    CloseHandle(state->Event);

    if (result.ErrorCode != WAIT_OBJECT_0) {
        PdhCloseQuery(state->Query);
        return result;
    }

    DWORD bufsize = 0, numItems;
    result.ErrorCode = PdhGetFormattedCounterArray(state->ProcessorTime, PDH_FMT_NOCAP100, &bufsize, &numItems, NULL);
    if (result.ErrorCode != PDH_MORE_DATA) {
        PdhCloseQuery(state->Query);
        return result;
    }

    BYTE idProcesses[bufsize];
    BYTE workingSets[bufsize];
    BYTE processorTimes[bufsize];

    PdhGetFormattedCounterArray(state->IDProcess, PDH_FMT_LONG, &bufsize, &numItems, (PDH_FMT_COUNTERVALUE_ITEM *)idProcesses);
    PdhGetFormattedCounterArray(state->WorkingSet, PDH_FMT_LARGE, &bufsize, &numItems, (PDH_FMT_COUNTERVALUE_ITEM *)workingSets);
    result.ErrorCode = PdhGetFormattedCounterArray(state->ProcessorTime, PDH_FMT_NOCAP100, &bufsize, &numItems, (PDH_FMT_COUNTERVALUE_ITEM *)processorTimes);

    if (result.ErrorCode == ERROR_SUCCESS) {
        result.NumRows = numItems;
        processes_TableRow *rows = clog_ArenaAlloc(a, processes_TableRow, numItems);

        DWORD logicalCPUs = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        if (logicalCPUs == 0)
            logicalCPUs = 1;

        DWORD pidMapCount = 0;
        processes_PidPair *pidMap = processes_BuildPidMap(&pidMapCount, a);

        for (DWORD i = 0; i < numItems; i++) {
            CHAR *processName = ((PDH_FMT_COUNTERVALUE_ITEM *)processorTimes)[i].szName;
            size_t processNameLen = strlen(processName);

            CHAR *heapProcessName = clog_ArenaAlloc(a, CHAR, processNameLen + 10);
            memcpy(heapProcessName, processName, processNameLen + 1);

            LONG processID = ((PDH_FMT_COUNTERVALUE_ITEM *)idProcesses)[i].FmtValue.longValue;
            CHAR *user = processes_GetProcessUser((DWORD)processID, a);
            DWORD ppid = processes_LookupPPID((DWORD)processID, pidMap, pidMapCount);

            clog_PopDeferAll(a);

            DOUBLE cpu = ((PDH_FMT_COUNTERVALUE_ITEM *)processorTimes)[i].FmtValue.doubleValue;
            DOUBLE cpuPct = cpu / logicalCPUs;
            if (cpuPct > 100.0)
                cpuPct = 100.0;

            ULONGLONG cpuTimeSecs = 0;
            BOOL hasCPUTime = processes_GetCPUTimeSecs((DWORD)processID, &cpuTimeSecs);

            rows[i] = (processes_TableRow){
                .Process = heapProcessName,
                .PID = processID,
                .PPID = ppid,
                .User = user,
                .CPU = cpu,
                .CPUPct = cpuPct,
                .CPUTimeSecs = cpuTimeSecs,
                .HasCPUTime = hasCPUTime,
                .Memory = ((PDH_FMT_COUNTERVALUE_ITEM *)workingSets)[i].FmtValue.largeValue,
                .NumServices = 0,
                .Services = NULL,
            };
        }
        result.Rows = rows;
    }

    processes_NtSnapshotFree();
    PdhCloseQuery(state->Query);
    return result;
}

static void processes_AttachServicesToRows(processes_Table *table, const char *svcBuffer) {
    if (table == NULL || table->Rows == NULL || svcBuffer == NULL)
        return;

    CHAR *dup = _strdup(svcBuffer);
    if (dup == NULL)
        return;

    CHAR *line = strtok(dup, "\r\n");
    if (line != NULL)
        line = strtok(NULL, "\r\n");

    while (line != NULL) {
        trim_in_place(line);
        if (line[0] == '\0') {
            line = strtok(NULL, "\r\n");
            continue;
        }

        char *fields[3];
        int numFields = split_3_csv(line, fields);
        if (numFields == 3) {
            LONG pid = (LONG)strtol(fields[1], NULL, 10);
            for (DWORD i = 0; i < table->NumRows; i++) {
                if (table->Rows[i].PID == pid) {
                    CHAR *svcCopy = _strdup(fields[2]);
                    if (svcCopy == NULL)
                        break;

                    CHAR *ctx = NULL;
                    CHAR *svcToken = strtok_s(svcCopy, ",", &ctx);
                    DWORD svcCount = 0;
                    DWORD svcCapacity = 4;
                    CHAR **services = calloc(svcCapacity, sizeof(*services));
                    if (services != NULL) {
                        while (svcToken != NULL) {
                            trim_in_place(svcToken);
                            if (svcToken[0] != '\0') {
                                if (svcCount >= svcCapacity) {
                                    DWORD newCap = svcCapacity * 2;
                                    CHAR **newList = realloc(services, newCap * sizeof(*newList));
                                    if (newList == NULL)
                                        break;
                                    services = newList;
                                    svcCapacity = newCap;
                                }
                                services[svcCount++] = _strdup(svcToken);
                            }
                            svcToken = strtok_s(NULL, ",", &ctx);
                        }
                        table->Rows[i].NumServices = svcCount;
                        table->Rows[i].Services = services;
                    }
                    free(svcCopy);
                    break;
                }
            }
        }

        line = strtok(NULL, "\r\n");
    }

    free(dup);
}

void processes_AppendTable(processes_Table t, DWORD maxNumRows, clog_Arena *a) {
    clog_ArenaAppend(a, "\n%-31s\t%6s\t%6s\t%-31s\t%8s\t%8s\t%10s\t%12s\t%-31s\n",
                     "PROCESS", "PID", "PPID", "USER", "CPU%", "CPU%/CORE", "CPUTIME", "MEMORY", "SERVICES");

    if (t.ErrorCode != ERROR_SUCCESS) {
        clog_ArenaAppend(a, "(Unable to query processes, error code %#0x.)", t.ErrorCode);
        return;
    }

    CHAR memoryBuf[24];
    for (DWORD i = 0; i < t.NumRows && i < maxNumRows; i++) {
        if (t.Rows[i].PID == 0) {
            maxNumRows++;
            continue;
        }

        if (t.Rows[i].Memory == 0)
            memcpy(memoryBuf, "-", 2);
        else
            clog_utils_PrettyBytes(t.Rows[i].Memory, 0, memoryBuf);

        CHAR servicesText[512] = {0};
        if (t.Rows[i].NumServices > 0 && t.Rows[i].Services != NULL) {
            size_t used = 0;
            for (DWORD s = 0; s < t.Rows[i].NumServices; s++) {
                size_t len = strlen(t.Rows[i].Services[s]);
                if (used + len + 1 >= sizeof(servicesText))
                    break;
                if (s > 0) {
                    servicesText[used++] = ',';
                }
                memcpy(&servicesText[used], t.Rows[i].Services[s], len + 1);
                used += len;
            }
        }

        CHAR cpuTimeBuf[24] = "-";
        if (t.Rows[i].HasCPUTime) {
            ULONGLONG s = t.Rows[i].CPUTimeSecs;
            snprintf(cpuTimeBuf, sizeof(cpuTimeBuf), "%llu:%02u:%02u",
                     s / 3600, (unsigned)(s / 60 % 60), (unsigned)(s % 60));
        }

        clog_ArenaAppend(a, "%-31s\t%6ld\t%6lu\t%-31s\t%6.1lf %%\t%6.1lf %%\t%10s\t%12s\t%-31s\n",
                         t.Rows[i].Process,
                         t.Rows[i].PID,
                         (unsigned long)t.Rows[i].PPID,
                         t.Rows[i].User,
                         t.Rows[i].CPU,
                         t.Rows[i].CPUPct,
                         cpuTimeBuf,
                         memoryBuf,
                         servicesText[0] != '\0' ? servicesText : "-");
    }
}

INT8 processes__CompareName(processes_TableRow *a, processes_TableRow *b) {
    INT8 res = -_stricmp(a->Process, b->Process);
    if (res == 0) {
        return a->PID > b->PID ? 1 : -1;
    } else {
        return res;
    }
}

INT8 processes__CompareCPU(processes_TableRow *a, processes_TableRow *b) {
    if (a->CPU > b->CPU) {
        return 1;
    } else if (a->CPU < b->CPU) {
        return -1;
    } else {
        return processes__CompareName(a, b);
    }
}

INT8 processes__CompareMemory(processes_TableRow *a, processes_TableRow *b) {
    if (a->Memory > b->Memory) {
        return 1;
    } else if (a->Memory < b->Memory) {
        return -1;
    } else {
        return processes__CompareName(a, b);
    }
}

void processes__HelperSortBy(processes_TableRow **p, INT8 (*compare)(processes_TableRow *, processes_TableRow *),
                             DWORD start, DWORD end) {
    if (end - start > 1) {
        processes_TableRow *res[end - start];
        DWORD mid = (end + start) / 2;

        processes__HelperSortBy(p, compare, start, mid);
        processes__HelperSortBy(p, compare, mid, end);

        DWORD i = 0, j = 0;
        while (i < mid - start && j < end - mid) {
            INT8 comp = compare(p[start + i], p[mid + j]);
            if (comp >= 0) {
                res[i + j] = p[start + i];
                i++;
            } else {
                res[i + j] = p[mid + j];
                j++;
            }
        }

        for (; i < mid - start; i++)
            res[i + j] = p[start + i];
        for (; j < end - mid; j++)
            res[i + j] = p[mid + j];

        for (DWORD k = 0; k < end - start; k++)
            p[k + start] = res[k];
    }
}

void processes_SortBy(processes_Table *p, INT8 (*compare)(processes_TableRow *, processes_TableRow *), clog_Arena *a) {
    processes_TableRow *res[p->NumRows];
    for (DWORD i = 0; i < p->NumRows; i++)
        res[i] = &p->Rows[i];

    processes__HelperSortBy(res, compare, 0, p->NumRows);

    processes_TableRow *sorted = clog_ArenaAlloc(a, processes_TableRow, p->NumRows);
    for (DWORD i = 0; i < p->NumRows; i++)
        sorted[i] = *res[i];

    p->Rows = sorted;
}

void clog_processes_EndAppendQuery(processes_Handle h, clog_Arena *a) {
    processes_State *startedQuery = (processes_State *)h;
    processes_Table endedQuery;

    if (startedQuery->ErrorCode == ERROR_SUCCESS)
        endedQuery = processes_AwaitSummarizeQuery(startedQuery, a);

    char svcBuffer[0x10000];
    char *cmdline = "tasklist /svc /fo csv";
    DWORD failed = clog_utils_RunCmdSynchronouslyToBuffer(cmdline, svcBuffer, sizeof(svcBuffer));
    if (!failed && endedQuery.Rows != NULL) {
        processes_AttachServicesToRows(&endedQuery, svcBuffer);
    }

    clog_ArenaAppend(a, "[processes]");
    if (startedQuery->ErrorCode != ERROR_SUCCESS || endedQuery.ErrorCode != ERROR_SUCCESS) {
        clog_ArenaAppend(a, "\n(Unable to query processes, error code %#010x)\n",
                         startedQuery->ErrorCode != ERROR_SUCCESS ? startedQuery->ErrorCode : endedQuery.ErrorCode);
    } else {
        processes_SortBy(&endedQuery, &processes__CompareName, a);
        processes_AppendTable(endedQuery, endedQuery.NumRows, a);
    }

    clog_ArenaAppend(a, "\n[topprocessescpu]");
    if (startedQuery->ErrorCode != ERROR_SUCCESS || endedQuery.ErrorCode != ERROR_SUCCESS) {
        clog_ArenaAppend(a, "\n(Unable to query processes, error code %#010x)\n",
                         startedQuery->ErrorCode != ERROR_SUCCESS ? startedQuery->ErrorCode : endedQuery.ErrorCode);
    } else {
        processes_SortBy(&endedQuery, &processes__CompareCPU, a);
        processes_AppendTable(endedQuery, NUM_TOPPROCESSES, a);
    }

    clog_ArenaAppend(a, "\n[topprocessesmemory]");
    if (startedQuery->ErrorCode != ERROR_SUCCESS || endedQuery.ErrorCode != ERROR_SUCCESS) {
        clog_ArenaAppend(a, "\n(Unable to query processes, error code %#010x)\n",
                         startedQuery->ErrorCode != ERROR_SUCCESS ? startedQuery->ErrorCode : endedQuery.ErrorCode);
    } else {
        processes_SortBy(&endedQuery, &processes__CompareMemory, a);
        processes_AppendTable(endedQuery, NUM_TOPPROCESSES, a);
    }


    clog_utils_TrimTrailingNewlines(a, NULL);
    clog_ArenaAppend(a, "\n");
}
void _processes(clog_Arena scratch) {
    /* This function should ideally not be used.
       It is better to separate the calls to processes_StartQuery and processes_EndAppendQuery,
       since there is a 1 second timer on processes_EndAppendQuery. Note that work done in
       between is counted in the sampled CPU usage of this process. */

    processes_Handle h = clog_processes_StartQuery(&scratch);
    /* BIIGHANDLE */
    clog_processes_EndAppendQuery(h, &scratch);
}
#ifdef STANDALONE
int main(int argc, TCHAR *argv[]) {
    clog_ArenaState *st = clog_ArenaMake(0x10000);
    _processes(st->Memory);
    printf("%s", st->Start);
}
#endif

