#include <winsock2.h>
#include "clientlog.h"
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <stdio.h>

/* TCP analyzer */

// Default ephemeral port range if netsh retrieval fails 
// (Windows default is 49152-65535)
#define TCPCONNECTIONS_DEFAULT_EPHEMERAL_START 49152
#define TCPCONNECTIONS_DEFAULT_EPHEMERAL_COUNT 16384
// Defaults, overridable in the [tcp_connections] config section:
//   max_rows <n>          (0 = unlimited)
//   reverse_dns on|off    (turn off if dns lookups take too long)
#define TCPCONNECTIONS_DEFAULT_MAX_ROWS 500
#define TCPCONNECTIONS_DEFAULT_REVERSE_DNS TRUE

typedef struct {
    DWORD MaxRows;
    BOOL ReverseDns;
} tcpconnections_Config;

static BOOL tcpconnections_ConfigLine(const CHAR *path, DWORD lineNo, const CHAR *line,
                                      void *ctx) {
    tcpconnections_Config *cfg = ctx;
    CHAR key[32], value[32], extra[2];
    unsigned long n;

    if (sscanf(line, "%31s %31s %1s", key, value, extra) != 2)
        return TRUE;
    if (_stricmp(key, "max_rows") == 0 && sscanf(value, "%lu", &n) == 1) {
        cfg->MaxRows = (DWORD)n;
    } else if (_stricmp(key, "reverse_dns") == 0) {
        if (_stricmp(value, "on") == 0 || strcmp(value, "1") == 0 ||
            _stricmp(value, "true") == 0)
            cfg->ReverseDns = TRUE;
        else if (_stricmp(value, "off") == 0 || strcmp(value, "0") == 0 ||
                 _stricmp(value, "false") == 0)
            cfg->ReverseDns = FALSE;
    }
    return TRUE;
}

static void tcpconnections_LoadConfig(const char *cfgCachePath, tcpconnections_Config *cfg) {
    CHAR localPath[MAX_PATH];

    cfg->MaxRows = TCPCONNECTIONS_DEFAULT_MAX_ROWS;
    cfg->ReverseDns = TCPCONNECTIONS_DEFAULT_REVERSE_DNS;
    if (cfgCachePath != NULL)
        clog_utils_ReadConfigSection(cfgCachePath, "tcp_connections", tcpconnections_ConfigLine,
                                     cfg);
    if (clog_utils_BuildLocalConfigPath(localPath, sizeof(localPath)))
        clog_utils_ReadConfigSection(localPath, "tcp_connections", tcpconnections_ConfigLine, cfg);
}



typedef enum {
    tcpconnections_DirectionIncoming = 1,
    tcpconnections_DirectionOutgoing,
    tcpconnections_DirectionUnknown,
} tcpconnections_Direction;

typedef struct {
    CHAR LocalAddress[64];
    CHAR RemoteAddress[64];
    CHAR RemoteFqdn[256];
    DWORD LocalPort;
    DWORD RemotePort;
    DWORD Pid;
    CHAR ProcessName[260];
    tcpconnections_Direction Direction;
    // Only used to decide which connections collapse into one row; never displayed.
    CHAR KeyRemoteAddress[64];
    DWORD KeyRemotePort;
    DWORD KeyLocalPort;
} tcpconnections_Established;

typedef struct {
    DWORD Pid;
    CHAR Name[64];
} tcpconnections_ProcessName;

typedef struct {
    DWORD Port;
    DWORD Count;
} tcpconnections_PortSummary;

typedef struct {
    CHAR Ip[64];
    CHAR Fqdn[256];
} tcpconnections_RemoteHostCache;

typedef struct {
    DWORD StartPort;
    DWORD NumberOfPorts;
} tcpconnections_EphemeralPortRange;

static void tcpconnections_PrettyIso8601LocalTime(const SYSTEMTIME *t, CHAR *out, size_t outSize) {
    if (outSize == 0)
        return;

    TIME_ZONE_INFORMATION tzi;
    DWORD tzStatus = GetTimeZoneInformation(&tzi);
    LONG biasMinutes = tzi.Bias;

    if (tzStatus == TIME_ZONE_ID_STANDARD) {
        biasMinutes += tzi.StandardBias;
    } else if (tzStatus == TIME_ZONE_ID_DAYLIGHT) {
        biasMinutes += tzi.DaylightBias;
    }

    LONG offsetMinutes = -biasMinutes;
    char sign = '+';
    if (offsetMinutes < 0) {
        sign = '-';
        offsetMinutes = -offsetMinutes;
    }

    snprintf(out, outSize, "%04u-%02u-%02uT%02u:%02u:%02u%c%02ld:%02ld", t->wYear, t->wMonth,
             t->wDay, t->wHour, t->wMinute, t->wSecond, sign, offsetMinutes / 60,
             offsetMinutes % 60);
}

static BOOL tcpconnections_ContainsDword(const DWORD *arr, DWORD len, DWORD value) {
    for (DWORD i = 0; i < len; i++) {
        if (arr[i] == value)
            return TRUE;
    }
    return FALSE;
}

static void tcpconnections_AddUniqueDword(DWORD *arr, DWORD *len, DWORD maxLen, DWORD value) {
    if (tcpconnections_ContainsDword(arr, *len, value))
        return;
    if (*len < maxLen) {
        arr[*len] = value;
        (*len)++;
    }
}

// Take a single process snapshot up front; looking one up per connection is
// far too slow on hosts with many connections.
static tcpconnections_ProcessName *tcpconnections_LoadProcessNames(DWORD *count) {
    DWORD cap = 256;
    *count = 0;

    HANDLE hSnapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (hSnapshot == INVALID_HANDLE_VALUE)
        return NULL;

    tcpconnections_ProcessName *names = malloc(sizeof(*names) * cap);
    PROCESSENTRY32 pe32;
    ZeroMemory(&pe32, sizeof(pe32));
    pe32.dwSize = sizeof(pe32);

    if (names != NULL && Process32First(hSnapshot, &pe32)) {
        do {
            if (*count == cap) {
                tcpconnections_ProcessName *next = realloc(names, sizeof(*names) * cap * 2);
                if (next == NULL)
                    break;
                names = next;
                cap *= 2;
            }
            names[*count].Pid = pe32.th32ProcessID;
            snprintf(names[*count].Name, sizeof(names[*count].Name), "%.*s", (int)sizeof(names[*count].Name) - 1, pe32.szExeFile);
            (*count)++;
        } while (Process32Next(hSnapshot, &pe32));
    }

    CloseHandle(hSnapshot);
    return names;
}

static void tcpconnections_GetProcessName(const tcpconnections_ProcessName *names, DWORD count,
                                          DWORD pid, CHAR *out, size_t outSize) {
    if (outSize == 0)
        return;

    if (pid == 0) {
        snprintf(out, outSize, "System");
        return;
    }
    for (DWORD i = 0; i < count; i++) {
        if (names[i].Pid == pid) {
            snprintf(out, outSize, "%s", names[i].Name);
            return;
        }
    }
    snprintf(out, outSize, "Unknown");
}

// Order so that connections which collapse into one row are adjacent.
static int tcpconnections_CompareGroup(const void *a, const void *b) {
    const tcpconnections_Established *x = a, *y = b;
    int c;

    if (x->Direction != y->Direction)
        return x->Direction < y->Direction ? -1 : 1;
    if (x->Pid != y->Pid)
        return x->Pid < y->Pid ? -1 : 1;
    if ((c = strcmp(x->LocalAddress, y->LocalAddress)) != 0)
        return c;
    if (x->KeyLocalPort != y->KeyLocalPort)
        return x->KeyLocalPort < y->KeyLocalPort ? -1 : 1;
    if ((c = strcmp(x->KeyRemoteAddress, y->KeyRemoteAddress)) != 0)
        return c;
    if (x->KeyRemotePort != y->KeyRemotePort)
        return x->KeyRemotePort < y->KeyRemotePort ? -1 : 1;
    return 0;
}

static DWORD tcpconnections_GetLocalIPv4List(CHAR ips[][16], DWORD maxIps) {
    DWORD count = 0;
    if (count < maxIps) {
        snprintf(ips[count++], 16, "127.0.0.1");
    }

    ULONG size = 0;
    if (GetAdaptersInfo(NULL, &size) != ERROR_BUFFER_OVERFLOW) {
        return count;
    }

    PIP_ADAPTER_INFO adapters = malloc(size);
    if (adapters == NULL)
        return count;

    if (GetAdaptersInfo(adapters, &size) == NO_ERROR) {
        for (PIP_ADAPTER_INFO p = adapters; p != NULL; p = p->Next) {
            for (IP_ADDR_STRING *addr = &p->IpAddressList; addr != NULL; addr = addr->Next) {
                if (count >= maxIps)
                    break;
                if (addr->IpAddress.String[0] == '\0')
                    continue;
                if (strcmp(addr->IpAddress.String, "0.0.0.0") == 0)
                    continue;

                BOOL exists = FALSE;
                for (DWORD i = 0; i < count; i++) {
                    if (strcmp(ips[i], addr->IpAddress.String) == 0) {
                        exists = TRUE;
                        break;
                    }
                }
                if (!exists) {
                    snprintf(ips[count++], 16, "%s", addr->IpAddress.String);
                }
            }
        }
    }

    free(adapters);
    return count;
}

static BOOL tcpconnections_IsCommonServerPort(DWORD port) {
    static DWORD commonServerPorts[] = {20,   21,   22,   23,   25,   53,   80,   110,   143,
                                        443,  445,  465,  587,  993,  995,  1433, 1444,  1455,
                                        1466, 1477, 1488, 3306, 3389, 5022, 5023, 5024,  5025,
                                        5432, 5985, 5986, 8080, 8403, 8443, 9000, 12202, 24158};
    return tcpconnections_ContainsDword(commonServerPorts, lengthof(commonServerPorts), port);
}

static const CHAR *tcpconnections_DirectionLabel(tcpconnections_Direction direction) {
    switch (direction) {
    case tcpconnections_DirectionIncoming:
        return "Incoming";
    case tcpconnections_DirectionOutgoing:
        return "Outgoing";
    default:
        return "Unknown";
    }
}

static const CHAR *tcpconnections_ServiceName(DWORD port) {
    switch (port) {
    case 0:
        return "Dynamic";
    case 21:
        return "FTP";
    case 22:
        return "SSH";
    case 23:
        return "Telnet";
    case 25:
        return "SMTP";
    case 53:
        return "DNS";
    case 80:
        return "HTTP";
    case 110:
        return "POP3";
    case 135:
        return "RPC";
    case 143:
        return "IMAP";
    case 389:
        return "LDAP";
    case 443:
        return "HTTPS";
    case 445:
        return "SMB";
    case 465:
        return "SMTPS";
    case 587:
        return "SMTP-Submission";
    case 636:
        return "LDAPS";
    case 993:
        return "IMAPS";
    case 995:
        return "POP3S";
    case 1433:
        return "MS-SQL";
    case 1444:
        return "MS-SQL";
    case 1455:
        return "MS-SQL";
    case 1466:
        return "MS-SQL";
    case 1477:
        return "MS-SQL";
    case 1488:
        return "MS-SQL";
    case 1984:
        return "MrBig Agent";
    case 3260:
        return "iscsi-target";
    case 3306:
        return "MySQL";
    case 3389:
        return "RDP";
    case 5022:
        return "MS-SQL-Listener";
    case 5023:
        return "MS-SQL-Listener";
    case 5024:
        return "MS-SQL-Listener";
    case 5025:
        return "MS-SQL-Listener";
    case 5432:
        return "PostgreSQL";
    case 5985:
        return "WinRM-HTTP";
    case 5986:
        return "WinRM-HTTPS";
    case 8080:
        return "HTTP-Alt";
    case 8403:
        return "Commvault";
    case 8443:
        return "HTTPS-Alt";
    case 9000:
        return "SQL Proxy via LK";
    case 12202:
        return "Graylog";
    case 24158:
        return "WMI";
    default:
        return "Unknown";
    }
}

static int tcpconnections_ComparePortSummary(const void *a, const void *b) {
    const tcpconnections_PortSummary *left = (const tcpconnections_PortSummary *)a;
    const tcpconnections_PortSummary *right = (const tcpconnections_PortSummary *)b;
    if (left->Count < right->Count)
        return 1;
    if (left->Count > right->Count)
        return -1;
    if (left->Port > right->Port)
        return 1;
    if (left->Port < right->Port)
        return -1;
    return 0;
}

static MIB_TCPTABLE_OWNER_PID *tcpconnections_GetTcp4Table(void) {
    DWORD size = 0;
    DWORD status = GetExtendedTcpTable(NULL, &size, TRUE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0);
    if (status != ERROR_INSUFFICIENT_BUFFER)
        return NULL;

    MIB_TCPTABLE_OWNER_PID *table = malloc(size);
    if (table == NULL)
        return NULL;

    status = GetExtendedTcpTable(table, &size, TRUE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0);
    if (status != NO_ERROR) {
        free(table);
        return NULL;
    }
    return table;
}
// --------------- Dynamic port range retrieval using netsh -----------------
static BOOL tcpconnections_ParseNetshDynamicPortRange(const CHAR *text,
                                                      tcpconnections_EphemeralPortRange *range) {
    if (text == NULL || range == NULL)
        return FALSE;

    unsigned long found[2] = {0};
    DWORD foundCount = 0;

    const CHAR *cursor = text;
    while (*cursor != '\0' && foundCount < lengthof(found)) {
        if (*cursor >= '0' && *cursor <= '9') {
            char *endPtr = NULL;
            unsigned long value = strtoul(cursor, &endPtr, 10);
            if (endPtr != cursor) {
                found[foundCount++] = value;
                cursor = endPtr;
                continue;
            }
        }
        cursor++;
    }

    if (foundCount < 2 || found[0] == 0 || found[1] == 0)
        return FALSE;

    range->StartPort = (DWORD)found[0];
    range->NumberOfPorts = (DWORD)found[1];
    return TRUE;
}

static BOOL tcpconnections_GetNetshDynamicPortRange(tcpconnections_EphemeralPortRange *range) {
    if (range == NULL)
        return FALSE;

    SECURITY_ATTRIBUTES sa;
    ZeroMemory(&sa, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE readPipe = NULL;
    HANDLE writePipe = NULL;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) {
        return FALSE;
    }

    if (!SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0)) {
        CloseHandle(readPipe);
        CloseHandle(writePipe);
        return FALSE;
    }

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.hStdOutput = writePipe;
    si.hStdError = writePipe;
    si.wShowWindow = SW_HIDE;

    CHAR commandLine[] = "netsh int ipv4 show dynamicport tcp";
    BOOL created =
        CreateProcessA(NULL, commandLine, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    CloseHandle(writePipe);
    if (!created) {
        CloseHandle(readPipe);
        return FALSE;
    }

    CHAR output[4096];
    DWORD totalRead = 0;
    DWORD bytesRead = 0;
    while (totalRead < sizeof(output) - 1) {
        if (!ReadFile(readPipe, output + totalRead, (DWORD)(sizeof(output) - 1 - totalRead),
                      &bytesRead, NULL) ||
            bytesRead == 0) {
            break;
        }
        totalRead += bytesRead;
    }
    output[totalRead] = '\0';

    WaitForSingleObject(pi.hProcess, INFINITE);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(readPipe);

    return tcpconnections_ParseNetshDynamicPortRange(output, range);
}

static void tcpconnections_GetEphemeralPortRange(DWORD *startPort, DWORD *portCount) {
    if (startPort == NULL || portCount == NULL)
        return;

    tcpconnections_EphemeralPortRange range;
    range.StartPort = TCPCONNECTIONS_DEFAULT_EPHEMERAL_START;
    range.NumberOfPorts = TCPCONNECTIONS_DEFAULT_EPHEMERAL_COUNT;

    if (tcpconnections_GetNetshDynamicPortRange(&range)) {
        *startPort = range.StartPort;
        *portCount = range.NumberOfPorts;
        return;
    }

    *startPort = TCPCONNECTIONS_DEFAULT_EPHEMERAL_START;
    *portCount = TCPCONNECTIONS_DEFAULT_EPHEMERAL_COUNT;
}

// Resolve the remote host's FQDN using reverse DNS lookup, with a fallback to
// the IP if it fails or is disabled.
static void tcpconnections_ResolveRemoteHostFqdn(BOOL reverseDns, const CHAR *remoteIp, CHAR *out,
                                                 size_t outSize) {
    if (outSize == 0)
        return;

    unsigned long addr = inet_addr(remoteIp);
    if (reverseDns && addr != INADDR_NONE) {
        struct hostent *host = gethostbyaddr((const char *)&addr, sizeof(addr), AF_INET);
        if (host != NULL && host->h_name != NULL && host->h_name[0] != '\0') {
            snprintf(out, outSize, "%s", host->h_name);
            return;
        }
    }

    snprintf(out, outSize, "%s", remoteIp);
}

void clog_tcp_connections(const char *cfgCachePath, clog_Arena scratch) {
    tcpconnections_Config cfg;
    tcpconnections_LoadConfig(cfgCachePath, &cfg);

    // Capture run timestamp and constants used by the direction heuristic.
    SYSTEMTIME t;
    GetLocalTime(&t);
    CHAR nowBuf[64];
    tcpconnections_PrettyIso8601LocalTime(&t, nowBuf, sizeof(nowBuf));

    DWORD ephemeralStart = 0;
    DWORD ephemeralCount = 0;
    tcpconnections_GetEphemeralPortRange(&ephemeralStart, &ephemeralCount);
    DWORD ephemeralEnd = ephemeralStart + ephemeralCount - 1;

    // Read the current TCP IPv4 table once and fail fast if unavailable.
    MIB_TCPTABLE_OWNER_PID *tcp4 = tcpconnections_GetTcp4Table();
    if (tcp4 == NULL) {
        clog_ArenaAppend(&scratch, "[tcp_connections]\n(Unable to read TCP table)");
        return;
    }

    // Build a set of listening ports to help classify direction later.
    DWORD listeningPorts[2048] = {0};
    DWORD listeningPortCount = 0;
    for (DWORD i = 0; i < tcp4->dwNumEntries; i++) {
        MIB_TCPROW_OWNER_PID *r = &tcp4->table[i];
        if (r->dwState != MIB_TCP_STATE_LISTEN)
            continue;
        tcpconnections_AddUniqueDword(listeningPorts, &listeningPortCount, lengthof(listeningPorts),
                                      ntohs((u_short)r->dwLocalPort));
    }

    CHAR localIPv4[128][16] = {0};
    DWORD localIPv4Count = tcpconnections_GetLocalIPv4List(localIPv4, lengthof(localIPv4));

    // Collect established non-local connections for row output + summaries.
    DWORD estabCap = 256;
    DWORD estabCount = 0;
    tcpconnections_Established *established = malloc(sizeof(tcpconnections_Established) * estabCap);
    if (established == NULL) {
        free(tcp4);
        clog_ArenaAppend(&scratch, "[tcp_connections]\n(Unable to allocate memory)");
        return;
    }

    DWORD procNameCount = 0;
    tcpconnections_ProcessName *procNames = tcpconnections_LoadProcessNames(&procNameCount);

    for (DWORD i = 0; i < tcp4->dwNumEntries; i++) {
        MIB_TCPROW_OWNER_PID *r = &tcp4->table[i];
        if (r->dwState != MIB_TCP_STATE_ESTAB)
            continue;

        struct in_addr localAddr, remoteAddr;
        localAddr.S_un.S_addr = (u_long)r->dwLocalAddr;
        remoteAddr.S_un.S_addr = (u_long)r->dwRemoteAddr;

        CHAR localBuf[64] = {0}, remoteBuf[64] = {0};
        snprintf(localBuf, sizeof(localBuf), "%s", inet_ntoa(localAddr));
        snprintf(remoteBuf, sizeof(remoteBuf), "%s", inet_ntoa(remoteAddr));

        if (strcmp(localBuf, "127.0.0.1") == 0 && strcmp(remoteBuf, "127.0.0.1") == 0)
            continue;
        if (strcmp(localBuf, remoteBuf) == 0)
            continue;

        BOOL remoteIsLocal = FALSE;
        for (DWORD j = 0; j < localIPv4Count; j++) {
            if (strcmp(localIPv4[j], remoteBuf) == 0) {
                remoteIsLocal = TRUE;
                break;
            }
        }
        if (remoteIsLocal)
            continue;

        if (estabCount == estabCap) {
            DWORD nextCap = estabCap * 2;
            tcpconnections_Established *nextEstablished =
                realloc(established, sizeof(tcpconnections_Established) * nextCap);
            if (nextEstablished == NULL)
                break;
            established = nextEstablished;
            estabCap = nextCap;
        }

        tcpconnections_Established e;
        ZeroMemory(&e, sizeof(e));
        snprintf(e.LocalAddress, sizeof(e.LocalAddress), "%s", localBuf);
        snprintf(e.RemoteAddress, sizeof(e.RemoteAddress), "%s", remoteBuf);
        e.LocalPort = ntohs((u_short)r->dwLocalPort);
        e.RemotePort = ntohs((u_short)r->dwRemotePort);
        e.Pid = r->dwOwningPid;
        tcpconnections_GetProcessName(procNames, procNameCount, r->dwOwningPid, e.ProcessName,
                                      sizeof(e.ProcessName));

        if (tcpconnections_ContainsDword(listeningPorts, listeningPortCount, e.LocalPort)) {
            e.Direction = tcpconnections_DirectionIncoming;
        } else if (tcpconnections_IsCommonServerPort(e.RemotePort) || e.RemotePort < 1024 * 2 ||
                   (e.LocalPort >= ephemeralStart && e.LocalPort <= ephemeralEnd)) {
            e.Direction = tcpconnections_DirectionOutgoing;
        } else {
            e.Direction = tcpconnections_DirectionUnknown;
        }

        established[estabCount++] = e;
    }

    // Compute directional totals for the report header.
    DWORD incomingCount = 0, outgoingCount = 0, unknownCount = 0;
    for (DWORD i = 0; i < estabCount; i++) {
        if (established[i].Direction == tcpconnections_DirectionIncoming)
            incomingCount++;
        else if (established[i].Direction == tcpconnections_DirectionOutgoing)
            outgoingCount++;
        else
            unknownCount++;
    }

    // Build and sort remote-port usage summary.
    // Build and sort service-port usage summary.
    tcpconnections_PortSummary portSummary[1024] = {0};
    DWORD portSummaryCount = 0;

    for (DWORD i = 0; i < estabCount; i++) {
        DWORD servicePort;

        switch (established[i].Direction) {
        case tcpconnections_DirectionOutgoing:
            servicePort = established[i].RemotePort;
            break;

        case tcpconnections_DirectionIncoming:
            servicePort = established[i].LocalPort;
            break;

        default:
            if (established[i].LocalPort < ephemeralStart ||
                established[i].LocalPort > ephemeralEnd) {
                servicePort = established[i].LocalPort;
            } else {
                servicePort = established[i].RemotePort;
            }
            break;
        }

        DWORD found = portSummaryCount;
        for (DWORD j = 0; j < portSummaryCount; j++) {
            if (portSummary[j].Port == servicePort) {
                found = j;
                break;
            }
        }

        if (found == portSummaryCount) {
            if (portSummaryCount >= lengthof(portSummary))
                continue;

            portSummary[portSummaryCount].Port = servicePort;
            portSummary[portSummaryCount].Count = 1;
            portSummaryCount++;
        } else {
            portSummary[found].Count++;
        }
    }

    qsort(portSummary, portSummaryCount, sizeof(portSummary[0]), tcpconnections_ComparePortSummary);

    // Collapse connections into one row per process and service endpoint. For
    // incoming connections the (many) clients are folded together; for the rest,
    // the ephemeral local port is ignored so repeated connections to one target merge.
    // The first connection of each group is kept as is.
    for (DWORD i = 0; i < estabCount; i++) {
        tcpconnections_Established *e = &established[i];
        snprintf(e->KeyRemoteAddress, sizeof(e->KeyRemoteAddress), "%s", e->RemoteAddress);
        e->KeyRemotePort = e->RemotePort;
        e->KeyLocalPort = e->LocalPort;
        if (e->Direction == tcpconnections_DirectionIncoming) {
            e->KeyRemoteAddress[0] = '\0';
            e->KeyRemotePort = 0;
        } else if (e->LocalPort >= ephemeralStart && e->LocalPort <= ephemeralEnd) {
            e->KeyLocalPort = 0;
        }
    }
    qsort(established, estabCount, sizeof(established[0]), tcpconnections_CompareGroup);
    DWORD groupCount = 0;
    for (DWORD i = 0; i < estabCount; i++) {
        if (groupCount > 0 &&
            tcpconnections_CompareGroup(&established[groupCount - 1], &established[i]) == 0)
            continue;
        established[groupCount++] = established[i];
    }

    // Reverse DNS is only done once per distinct remote IP, after collapsing.
    tcpconnections_RemoteHostCache remoteHostCache[512] = {0};
    DWORD remoteHostCacheCount = 0;
    for (DWORD i = 0; i < groupCount; i++) {
        tcpconnections_Established *e = &established[i];

        BOOL cacheHit = FALSE;
        for (DWORD j = 0; j < remoteHostCacheCount; j++) {
            if (strcmp(remoteHostCache[j].Ip, e->RemoteAddress) == 0) {
                snprintf(e->RemoteFqdn, sizeof(e->RemoteFqdn), "%s", remoteHostCache[j].Fqdn);
                cacheHit = TRUE;
                break;
            }
        }
        if (!cacheHit) {
            tcpconnections_ResolveRemoteHostFqdn(cfg.ReverseDns, e->RemoteAddress, e->RemoteFqdn,
                                                 sizeof(e->RemoteFqdn));
            if (remoteHostCacheCount < lengthof(remoteHostCache)) {
                snprintf(remoteHostCache[remoteHostCacheCount].Ip,
                         sizeof(remoteHostCache[remoteHostCacheCount].Ip), "%s", e->RemoteAddress);
                snprintf(remoteHostCache[remoteHostCacheCount].Fqdn,
                         sizeof(remoteHostCache[remoteHostCacheCount].Fqdn), "%s", e->RemoteFqdn);
                remoteHostCacheCount++;
            }
        }
    }
    DWORD shownRows = groupCount;
    if (cfg.MaxRows > 0 && shownRows > cfg.MaxRows)
        shownRows = cfg.MaxRows;

    CHAR hostName[MAX_COMPUTERNAME_LENGTH + 1] = {0};
    DWORD hostNameLen = lengthof(hostName);
    if (!GetComputerName(hostName, &hostNameLen)) {
        snprintf(hostName, sizeof(hostName), "UnknownHost");
    }

    CHAR fqdn[256] = {0};
    DWORD fqdnLen = lengthof(fqdn);
    if (!GetComputerNameEx(ComputerNameDnsFullyQualified, fqdn, &fqdnLen)) {
        snprintf(fqdn, sizeof(fqdn), "%s", hostName);
    }

    // Emit summary section and detailed per-connection rows.
    clog_ArenaAppend(&scratch, "[tcp_connections_statistics]");
    clog_ArenaAppend(&scratch, "\nTCP Analyzer report (source: Windows API)");
    clog_ArenaAppend(&scratch, "\nEphemeral Port Range: %lu-%lu (%lu ports)", ephemeralStart,
                     ephemeralEnd, ephemeralCount);
    clog_ArenaAppend(&scratch, "\nTotal Connections: %lu", estabCount);
    clog_ArenaAppend(&scratch, "\nIncoming Connections: %lu", incomingCount);
    clog_ArenaAppend(&scratch, "\nOutgoing Connections: %lu", outgoingCount);
    clog_ArenaAppend(&scratch, "\nUnknown Direction: %lu", unknownCount);
    clog_ArenaAppend(&scratch, "\nFqdn: %s", fqdn);
    clog_ArenaAppend(&scratch, "\nNote: connection listings are deduplicated (showing %lu of %lu)",
                     shownRows, estabCount);
    if (shownRows < groupCount)
        clog_ArenaAppend(&scratch, "\nNote: rows capped at %lu (%lu omitted)", shownRows,
                         groupCount - shownRows);
    clog_ArenaAppend(&scratch, "\n%-10s\t%-8s\t%-18s", "Port", "Count", "Service");
    DWORD topPorts = min(portSummaryCount, 10u);
    for (DWORD i = 0; i < topPorts; i++) {
        clog_ArenaAppend(&scratch, "\n%-10lu\t%-8lu\t%-18s", portSummary[i].Port,
                         portSummary[i].Count, tcpconnections_ServiceName(portSummary[i].Port));
    }

    clog_ArenaAppend(&scratch, "\n\n[tcp_connections]");
    clog_ArenaAppend(&scratch,
                     "\n%-10s  %-8s  %-31s  %-40s  %-17s  %-12s  %-40s  %-17s  %-16s",
                     "direction", "pid", "process_name", "source_fqdn", "source_ip",
                     "source_port", "target_fqdn", "target_ip", "target_port");
    for (DWORD i = 0; i < shownRows; i++) {
        const tcpconnections_Established *e = &established[i];
        const CHAR *sourceFqdn = fqdn;
        const CHAR *sourceIp = e->LocalAddress;
        DWORD sourcePort = e->LocalPort;
        DWORD targetPort = e->RemotePort;
        const CHAR *targetFqdn = e->RemoteFqdn;
        const CHAR *targetIp = e->RemoteAddress;

        if (e->Direction == tcpconnections_DirectionIncoming) {
            sourceFqdn = e->RemoteFqdn;
            sourceIp = e->RemoteAddress;
            sourcePort = e->RemotePort;
            targetFqdn = fqdn;
            targetIp = e->LocalAddress;
            targetPort = e->LocalPort;
        }

        clog_ArenaAppend(&scratch,
                         "\n%-10.10s  %-8lu  %-31.31s  %-40.120s  "
                         "%-17.17s  %-12lu  %-40.120s  %-17.17s  %-16lu",
                         tcpconnections_DirectionLabel(e->Direction), e->Pid,
                         e->ProcessName, sourceFqdn, sourceIp, sourcePort, targetFqdn, targetIp,
                         targetPort);
    }

    clog_utils_TrimTrailingNewlines(&scratch, NULL);
    clog_ArenaAppend(&scratch, "\n");

    free(procNames);
    free(established);
    free(tcp4);
}

#ifdef STANDALONE
int main(void) {
    clog_ArenaState *st = clog_ArenaMake(0x100000);
    clog_tcp_connections(NULL, st->Memory);
    printf("%s", st->Start);
    clog_ArenaFreeAll(st);
    return 0;
}
#endif
