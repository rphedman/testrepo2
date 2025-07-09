#ifndef _WATCHDOG_H
#define _WATCHDOG_H

#include <stdbool.h>

#define PROGNAME "watchdog"

/*
 * We want to avoid using libglobals to keep this code simple and reliable,
 * but if you insist on it define USE_PSL_LIBS below:
 */
//#define USE_PSL_LIBS

extern bool simulate;

void dbgprint(const char* fmt, ...)
    __attribute__ ((__format__ (__printf__, 1, 2)));
bool healthcheck(void);

#ifndef PERLE_ROUTER
void SYSLOG_INTERNAL(int level, const char *restrict fmt, ...);
#endif

#endif
