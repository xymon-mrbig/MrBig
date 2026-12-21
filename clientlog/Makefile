

# Used for Standalone versions or clientlog.exe
EXTRA_CFLAGS =

ifeq ($(DEV),1)
# Dev/Beta: 1.2.3.4-betaYYMMDDHHMM+HASH[-dirty]
	GIT_HASH?=$(shell git rev-parse --short HEAD)
	GIT_DIRTY?=$(shell git diff --quiet || echo -dirty)
	VERSION?=dev+$(GIT_HASH)$(GIT_DIRTY)
	CFLAGS=-Wall -g -ggdb -DDEBUG -O -DPACKAGE=\"$(PACKAGE)\" -DVERSION=\"$(VERSION)\"
else
# Release: 1.2.3.4
	CFLAGS = -Wall -Werror -O2 -g -ggdb -DPACKAGE=\"$(PACKAGE)\" -DVERSION=\"$(VERSION)\"
endif

ODIR = .
_OBJ = applications.o bios.o certificates.o clientversion.o clock.o cpuinfo.o date.o domain.o dotnet.o diskinfo.o eventlog.o ipconfig.o kbs.o looptimes.o osversion.o processes.o reboots.o registry.o runningservices.o startargs.o tcpconnections.o who.o windows_features.o winmemory.o winports.o winroute.o winuptime.o watchdog.o
OBJ = $(patsubst %,$(ODIR)/%,$(_OBJ))

exe: x86.exe x64.exe

objectfile: x86.o x64.o

x86.exe x86.o: build_x86
	$(MAKE) -C $< clientlog$(suffix $@)

x64.exe x64.o: build_x64
	$(MAKE) -C $< clientlog$(suffix $@)

build_x86 build_x64:
	mkdir -p ./$@

$(ODIR)/%.o: %.c
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -c -o $@ $<

$(CURDIR)/%_script.h: %.ps1
	sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' $< > $@

$(ODIR)/windows_features.o: windows_features.c $(CURDIR)/windows_features_script.h
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -I. -c -o $@ $<

$(ODIR)/dotnet.o: dotnet.c $(CURDIR)/iis_modules_script.h
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -I. -c -o $@ $<

clientlog.o: clientlog.c clientlog.h $(OBJ) $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -c -o $@ $<

clientlog.exe: EXTRA_CFLAGS = -DCLIENTLOGEXE
clientlog.exe: clientlog.o $(OBJ) $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) -o $@ $^  -lcrypt32 -lwevtapi -lpdh -lwtsapi32 -lws2_32 -liphlpapi -lole32 -lnetapi32 -lsecur32 -loleaut32

standalone:
	$(MAKE) .clean
	$(MAKE) DEV=1 PACKAGE=$(TARGET).exe $(TARGET) EXTRA_CFLAGS="-DSTANDALONE"

applications: $(ODIR)/applications.o $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^

certificates: $(ODIR)/certificates.o $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^ -lcrypt32

bios: $(ODIR)/bios.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^

looptimes: $(ODIR)/looptimes.o $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^

clientversion: $(ODIR)/clientversion.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^

clock: $(ODIR)/clock.o $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^

cpuinfo: $(ODIR)/cpuinfo.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) -o $@ $^

date: $(ODIR)/date.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^

domain: $(ODIR)/domain.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^ -lnetapi32 -lsecur32

dotnet: $(ODIR)/dotnet.o $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^

diskinfo: $(ODIR)/diskinfo.o $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^

eventlog: $(ODIR)/eventlog.o $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^ -lwevtapi

ipconfig: $(ODIR)/ipconfig.o $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^

kbs: $(ODIR)/kbs.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^ -lole32 -loleaut32

osversion: $(ODIR)/osversion.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS)  -o $@ $^

processes:  $(ODIR)/processes.o $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^ -lpdh

reboots: $(ODIR)/reboots.o $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^

registry: $(ODIR)/registry.o $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^

runningservices: $(ODIR)/runningservices.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^

startargs: $(ODIR)/startargs.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^

tcpconnections: $(ODIR)/tcpconnections.o $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^ -lws2_32 -liphlpapi

who: $(ODIR)/who.o $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^ -lwtsapi32

windows_features: $(ODIR)/windows_features.o $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^

winmemory: $(ODIR)/winmemory.o $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^ -lpdh

winports: $(ODIR)/winports.o $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^  -lws2_32  -liphlpapi

winroute: $(ODIR)/winroute.o $(ODIR)/utils.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^

winuptime: $(ODIR)/winuptime.o $(ODIR)/arena.o
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $^  -lpdh

dev:
	$(MAKE) DEV=1 exe


.PHONY: clean
clean:
	$(MAKE) -C build_x64 .clean
	$(MAKE) -C build_x86 .clean

.clean:
	find . -type f \( -name '*.o' -or -name '*.exe' \)  -exec rm {} +
	rm -f windows_features_script.h iis_modules_script.h
