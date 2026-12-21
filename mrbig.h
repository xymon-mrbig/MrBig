
/* Designed for Windows Vista / Windows Server 2008 and above */
#define _WIN32_WINNT 0x0600

/* All required headers */
//#include <windows.h>
#include <winsock2.h>
#include <psapi.h>
#include <limits.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <stdint.h>
#include <unistd.h>
#include <ctype.h>
#include <inttypes.h>
#include <tchar.h>
#include "clientlog/clientlog.h"

/* Never sleep for less than 10 seconds */
#define SLEEP_MIN (10)

/* from readperf.c */
struct perfcounter {
	char *instance;
	uint64_t *value;
};
extern struct perfcounter *read_perfcounters(DWORD object, DWORD *counters,
			long long *perf_time, long long *perf_freq);
extern void free_perfcounters(struct perfcounter *pc);
extern void print_perfcounters(struct perfcounter *pc, int ncounters);

/* from readlog.c */
struct event {
	time_t gtime, wtime;
	long long record, id;
	long type;
	char *source;
	char *message;
	struct event *next;
};
extern struct event *read_log(char *log, int maxage, int fast);
extern void free_log(struct event *e);
extern void print_log(struct event *e);

extern char mrmachine[256],
bind_addr[256];
//extern char mrdisplay[256];
extern char cfgdir[256];
extern char now[1024];
extern char pickupdir[256];
//extern int mrport;
//extern int mrsleep;
extern int bootyellow, bootred;
extern double dfyellow, dfred;
extern int memyellow, memred;
extern int dirsep;
extern int msgage;
extern int cpuyellow, cpured;
extern int ntpskewyellow, ntpskewred;
extern int report_size;
extern int debug;
extern int start_winsock(void);
extern void stop_winsock(void);

extern int install_service(char *service_name, char *display_name);
extern int delete_service(char *service_name);
extern void check_chunks(char *);
extern void *big_malloc(char *, size_t);
extern void *big_realloc(char *, void *, size_t);
extern void big_free(char *, void *);
extern char *big_strdup(char *, char *);
extern FILE *big_fopen(char *, char *, char *);
extern int big_fclose(char *, FILE *);
extern int snprcat(char *str, size_t size, const char *fmt, ...);
extern char *get_option(char *name, int partial);
extern void no_return(char *);
extern void mrsend(char *machine, char *test, char *color, char *message);
extern void mrlog(char *fmt, ...);
extern void startup_log(char *fmt, ...);
extern void cpu(void);
extern void disk(void);
extern void memory(void);
extern void msgs(void);
extern void ntp_skew(void);
extern void procs(void);
extern void svcs(void);
extern void wmi(void);
extern int service_main(int argc, char **argv);
extern void mrbig(void);
//extern void SvcDebugOut(LPSTR, DWORD);
extern void ext_tests(int is_filter_enabled);
extern void clear_cfg(void);
extern void add_cfg(char *name, char *cfg);
extern int get_cfg(char *name, char *b, size_t n, int line);
extern long get_cfg_timeout(char *category);
extern void read_cfg(char *cat, char *filename);
extern const char *get_cfg_cache_path(void);
extern void msg_add_clog_iframe(char *msg, size_t msgpos, size_t size, const char *clog_section, char *machine);


/* snarfed from openbsd */
extern size_t strlcat(char *, const char *, size_t);
extern size_t strlcpy(char *, const char *, size_t);
