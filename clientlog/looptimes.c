#include "clientlog.h"

#define LOOPTIMES_MAX 64

/* Persists across loops: entries not yet re-measured keep the previous run's value. */
static struct {
    const char *name;
    DWORD ms;
} entries[LOOPTIMES_MAX];
static int nentries = 0;

void clog_looptime_record(const char *name, DWORD ms) {
    int i;
    if (!name) return;
    for (i = 0; i < nentries; i++) {
        if (strcmp(entries[i].name, name) == 0) {
            entries[i].ms = ms;
            return;
        }
    }
    if (nentries < LOOPTIMES_MAX) {
        entries[nentries].name = name;
        entries[nentries].ms = ms;
        nentries++;
    }
}

#define LOOPTIME_UNSET ((DWORD)-1)

/* These run after looptimes (or after clientlog), so show a placeholder until
   first measured. */
static const char *pending[] = {"clog_looptimes", "clog_clientversion", "clog_clock", "clog_arena_usage",
                                "cpu", "disk", "memory", "msgs", "ntp_skew",
                                "procs", "svcs", "wmi", "ext_tests"};

static int has_entry(const char *name) {
    int i;
    for (i = 0; i < nentries; i++) {
        if (strcmp(entries[i].name, name) == 0) return 1;
    }
    return 0;
}

void clog_looptimes(clog_Arena scratch) {
    int i;
    unsigned long total = 0;
    for (i = 0; i < (int)(sizeof pending / sizeof pending[0]); i++) {
        if (!has_entry(pending[i])) clog_looptime_record(pending[i], LOOPTIME_UNSET);
    }
    clog_ArenaAppend(&scratch, "[looptimes]\n");
    clog_ArenaAppend(&scratch,
                     "Note: items that run after this section show the time from the previous "
                     "loop, or - on the first run\n");
    for (i = 0; i < nentries; i++) {
        if (entries[i].ms == LOOPTIME_UNSET) {
            clog_ArenaAppend(&scratch, "%s -\n", entries[i].name);
        } else {
            total += (unsigned long)entries[i].ms;
            clog_ArenaAppend(&scratch, "%s %lu ms\n", entries[i].name, (unsigned long)entries[i].ms);
        }
    }
    clog_ArenaAppend(&scratch, "total %lu ms\n", total);
    clog_utils_TrimTrailingNewlines(&scratch, NULL);
    clog_ArenaAppend(&scratch, "\n");
}

#ifdef STANDALONE
int main(void) {
    clog_ArenaState *st = clog_ArenaMake(0x1000);
    clog_looptime_record("test", 12);
    clog_looptimes(st->Memory);
    printf("%s", st->Start);
    return 0;
}
#endif
