/*
 * Performance monitor.
 *
 * Create the directory flash:/perflog and the system will start logging.
 * Rename the directory and it will stop.
 *
 * See LOGDIR below for the current value.
 */

#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE (199309L)

#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <signal.h>
#include <unistd.h>
#include <syslog.h>
#include <paths.h>
#include <string.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>

#ifdef PERLE_ROUTER
# include "pathname.h"
#endif

#include "watchdog.h"
#include "config.h"
#include "health.h"

#ifdef TESTMAIN
# undef CISCO_FLASH
# define CISCO_FLASH "./"
#endif

#ifndef CISCO_FLASH
# define CISCO_FLASH "/var/log"
#endif

#define TOPCMDFMT "top -b -o RES -d %d"

#define TOPLINELEN (128)
#define LOGDIR CISCO_FLASH "perflog"
#define LOGPATH LOGDIR "/load.log"

#define MAXLOGSIZE (10240)
#define LOGINTERVAL (30)
#define MAXLINES (5)
#define MINCPU (5.0)

/*
 * Configuration values with defaults.
 */
static struct perfconf_st {
    int maxlogsize;
    int interval;
    int lines;
    double mincpu;
} perfconf = {
    .maxlogsize = MAXLOGSIZE,
    .interval = LOGINTERVAL,
    .lines = MAXLINES,
    .mincpu = MINCPU
};

/*
 * Handler for controlled shutdown
 */
static bool topkeeprunning = false;
static void topsighandler(int sig)
{
    if (sig == SIGTERM) {
        topkeeprunning = false;
    }
}

/*
 * Holds candidate %CPU lines
 */
#define NTOPLINES (32)
static size_t ntoplines;
static char toplines[NTOPLINES][TOPLINELEN];

/*
 * For %CPU processing
 */
static struct topcpu_st {
    double cpu;
    char* topline; // points into toplines
} topcpu[NTOPLINES];

/*
 * index of %CPU column in output
 */
#define PERCPU_START " %CPU"
static int percpu_colstart = 0;

/*
 * For qsort() sorting by %CPU (reversed)
 */
static int topcmp(const void *a, const void *b)
{
    const struct topcpu_st* aa = a;
    const struct topcpu_st* bb = b;

    // Stats are in tenths of percent, so convert to int.
    return (int) ((bb->cpu * 1000) - (aa->cpu * 1000));
}

/*
 * Add a topline to %CPU stash (maybe)
 */
static void __attribute__((noinline)) add_cpuline(const char* line)
{
    if (ntoplines >= NTOPLINES) {
        return; // No more room
    }

    if (!percpu_colstart) {
        return; // Cannot process yet
    }

    if (ntoplines >= (size_t) perfconf.lines) {
        return; // Enough collected
    }

    double cpu = 0;
    if (1 != sscanf(line + percpu_colstart, "%lf", &cpu)) {
        return; // Cannot parse
    }

    if (cpu < perfconf.mincpu) {
        return; // Too low
    }

    strncpy(toplines[ntoplines], line, TOPLINELEN-1);
    toplines[ntoplines][TOPLINELEN-1] = '\0';
    topcpu[ntoplines].cpu = cpu;
    topcpu[ntoplines].topline = toplines[ntoplines];
    ntoplines++;
}

/*
 * Output the %CPU statistics
 */
static void output_cpulines(FILE* fpo)
{
    qsort(topcpu, ntoplines, sizeof(*topcpu), topcmp);

    fprintf(fpo, "Top by %%CPU:\n");
    for (size_t i = 0; i < ntoplines; i++) {
        fputs(topcpu[i].topline, fpo);
    }
    fputc('\n', fpo);

    // Clear for next round.
    ntoplines = 0;
}

/*
 * Run top in batch mode, process and log.
 */
static int runtop(const struct perfconf_st* perf)
{
    int ret = 0;
    ntoplines = 0;

    // Handle SIGTERM by shutting down
    struct sigaction sigact;
    sigemptyset(&sigact.sa_mask);
    sigact.sa_flags = 0;
    sigact.sa_handler = topsighandler;
    sigaction(SIGTERM, &sigact, NULL);
    char topcmd[64];

    snprintf(topcmd, sizeof(topcmd), TOPCMDFMT, perf->interval);

    /*
     * Logfile output
     */
    FILE* fpo = fopen(LOGPATH, "a");
    if (!fpo) {
        syslog(LOG_ERR, "Cannot open " LOGPATH " (%s)", strerror(errno));
        ret = 3;
        return ret;
    }

    /*
     * top status input
     */
    FILE* fpi = popen(topcmd, "r");
    if (!fpi) {
        const char* err = strerror(errno);
        syslog(LOG_ERR, "Cannot start top command (%s)", err);
        fprintf(fpo, "Cannot start top command (%s)", err);
        fclose(fpo);
        return -1;
    }

    // lines_saved is -1 until we reach the "  PID USER..." header.
    // It then becomes 0 and increments for every process line saved.
    int lines_saved = -1;
    char buf[TOPLINELEN];

    /*
     * Process top output.
     */
#define PERCPU_START    " %CPU"     // Start of %CPU column
#define TOP_START       "top - "    // Start of top batch output
    topkeeprunning = true;
    while (!feof(fpi) && topkeeprunning) {
        if (!fgets(buf, sizeof(buf) - 1, fpi)) {
            ret = 1;
            syslog(LOG_DEBUG, "EOF on top output");
            break;
        }

        if (!strncmp(buf, TOP_START, sizeof(TOP_START) - 1)) {
            /*
             * New top output, so finish any previous.
             */
            if (lines_saved > 0) {
                output_cpulines(fpo);
            }

            fflush(fpo);
            lines_saved = -1;

            /*
             * Rotate logs if too big
             */
            if (ftell(fpo) >= perf->maxlogsize) {
                fclose(fpo);
                (void) rename(LOGPATH ".1", LOGPATH ".2");
                (void) rename(LOGPATH, LOGPATH ".1");
                fpo = fopen(LOGPATH, "w");
                if (!fpo) {
                    syslog(LOG_ERR, "Cannot open " LOGPATH " (%s)",
                            strerror(errno));
                    ret = 2;
                    break;
                }
            }
        } // if new top output

        if (buf[0] == '\n') {
            // Blank line, so start of data output
            if (-1 == lines_saved) {
                fputs("Top by RES:\n", fpo);
            }
            lines_saved = 0;
        }

        if (lines_saved > 0 && !percpu_colstart) {
            // Determine %CPU column start
            const char* p = strstr(buf, PERCPU_START);
            if (p) {
                percpu_colstart = p - buf;
            }
        }

        // Save RES output for perf->lines worth.
        // +2 for blank line and "PID USER"... header.
        if (lines_saved < (perf->lines + 2)) {
            if (buf[0] != '\n') {
                fputs(buf, fpo);
            }
            if (lines_saved >= 0) {
                lines_saved++;
            }
        }

        if (lines_saved > 0) {
            // Add line for %CPU processing if any
            add_cpuline(buf);
        }
    } // while topkeeprunning

    /*
     * End of collection
     */
    if (fpo) { fclose(fpo); }
    pclose(fpi);

    if (topkeeprunning) {
        // Stopped due to some error
        syslog(LOG_ERR, "runtop unexpectedly exiting %d", ret);
    } else {
        // Controlled exit
        ret = 0;
        syslog(LOG_DEBUG, "runtop exiting %d", ret);
    }

    return ret;
}

/*
 * Health performance.  Logging, really.
 * To be used for developer debugging.
 *
 * The logging is done in a separate process for robustness reasons.
 */
const char* health_performance(void)
{
#define NO_LOGPID (-2) // indicates not logging (as opposed to an error)
    static pid_t logpid = NO_LOGPID;
    static bool initted = false;

    if (!initted) {
        // First time; read config vars
        initted = true;
        const char *p;
        int v;
        double vf;

        #define CONF_SECTION "perf"
        p = getconf2(CONF_SECTION, "maxlogsize");
        if (p) {
            v = atoi(p);
            if (v >= 512) {
                perfconf.maxlogsize = v;
            }
        }

        p = getconf2(CONF_SECTION, "interval");
        if (p) {
            v = atoi(p);
            if (v >= 3) {
                perfconf.interval = v;
            }
        }

        p = getconf2(CONF_SECTION, "lines");
        if (p) {
            v = atoi(p);
            if (v > 3 && v < 30) {
                perfconf.lines = v;
            }
        }

        p = getconf2(CONF_SECTION, "mincpu");
        if (p) {
            vf = atof(p);
            if (vf >= 0.0 && vf < 100.0) {
                perfconf.mincpu = vf;
            }
        }

        syslog(LOG_DEBUG, CONF_SECTION ".maxlogsize=%d", perfconf.maxlogsize);
        syslog(LOG_DEBUG, CONF_SECTION ".interval=%d", perfconf.interval);
        syslog(LOG_DEBUG, CONF_SECTION ".lines=%d", perfconf.lines);
        syslog(LOG_DEBUG, CONF_SECTION ".mincpu=%lf", perfconf.mincpu);
        #undef CONF_SECTION
    }

    struct stat sb;
    bool have_logdir = !stat(LOGDIR, &sb) && S_ISDIR(sb.st_mode);

    if (logpid != NO_LOGPID) {
        // Currently logging.  Check if logger is still alive
        if (logpid == waitpid(logpid, NULL, WNOHANG)) {
            if (have_logdir) {
                // Died spontaneously!  Stop further logging.
                syslog(LOG_WARNING, "Logger exited unexpectedly!\n");
                (void) rename(LOGDIR, LOGDIR ".old");
            }
            logpid = NO_LOGPID;
        }
        // Stop?
        if (!have_logdir && logpid != NO_LOGPID) {
            // Directory removed/renamed, so stop.
            syslog(LOG_NOTICE, "Requesting performance logging stop");
            kill(logpid, SIGTERM);
        }
    } else {
        // Not currently logging.  Start?
        if (have_logdir) {
            // Directory present, so start.
            syslog(LOG_NOTICE, "Starting performance logging");
            logpid = fork();
            if (0 == logpid) {
                // Child (logger)
                int st = runtop(&perfconf);
                syslog(LOG_NOTICE, "Stopping performance logging");
                _exit(st);
            }
        }
    }

    return NULL; // Logger, so never return an error condition to watchdog
}

#ifdef TESTMAIN
/*
    cc -DTESTMAIN -Wall -ggdb -I../../include health_performance.c config.c
 */
int main(void)
{
    return runtop(&perfconf);
}
#endif
