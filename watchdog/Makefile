#
# Watchdog.
#
# This is watchdog code based on:
# 
# commit 4de41728240fe5c54c77c678b704450793d4ea94
# 
# git@github.com:Perle-Systems-Limited/router_project.git
# 
CFLAGS := -ggdb -MMD -I/usr/include/google $(CFLAGS)
TARG := watchdog
SRCS := $(TARG).c config.c health.c health_docker.c health_performance.c
OBJS := $(SRCS:%.c=%.o)
#LIBS += -ldockerapi -lpthread
LIBS += -lpthread

all: $(TARG)

$(TARG): $(OBJS)
	$(CC) -s $(CFLAGS) $(LD_CCFLAGS) $(OBJS) -o $@ $(LIBS)

clean:
	rm -f $(TARG) $(OBJS) tags $(TESTF) *.d *.gch

# Install to $(FS).
#
# NOTE:
#
# Ultimately ../build-deb "postinst" does the install on the target system
# when the .deb is installed.
#
# Be sure to update that with things like service enabling.
#
install: $(TARG)
	@if [ -z $(FS) ]; then echo "FATAL: FS not set" >&2; exit 1; fi
	@echo "=== $@ $< to temporary $(FS) for deb build"
	mkdir -p $(FS)/usr/sbin $(FS)/etc $(FS)/usr/lib/systemd/system
	cp -p $(TARG) $(FS)/usr/sbin/watchdog.psl
	cp -p conf/watchdog.cfg $(FS)/etc
	cp -p conf/perle-watchdog.service $(FS)/usr/lib/systemd/system

tags: $(SRCS)
	ctags $(SRCS)

-include $(SRCS:%.c=%.d)
