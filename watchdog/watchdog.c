/*
 * PSL Watchdog.
 *
 * This performs similar functions to the very simple default Debian watchdog,
 * but in addition does health checks.  It can force a reboot if the
 * system starts appearing unstable.
 *
 * This is intended to be started as an independent system service
 * after perle-reqhandlerd.service
 *
 * Tune via /etc/watchdog.cfg
 */

#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE (199309L)

#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <syslog.h>
#include <getopt.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <stdarg.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <linux/watchdog.h>
#include <linux/reboot.h>

#include "watchdog.h"
#include "config.h"
#ifdef PERLE_ROUTER
# include "pinit.h"
#endif

#ifdef PERLE_ROUTER
# ifdef USE_PSL_LIBS
#  include "funcs.h"
# else
#  include "pathname.h"
# endif
#endif

/*
 * Watchdog stuff.
 *
 * The below default timeout value can be overridden via the commandline.
 */

#define DEVWATCHDOG "/dev/watchdog"
#define DEFAULT_WATCHDOG_TIMEOUT_SEC    (60)
#define DEFAULT_WATCHDOG_PING_SEC       (10)

bool simulate = false;          // for testing

static int watchdog_timeout_sec = -1;
static int watchdog_ping_sec = -1;

static time_t lastping;         // last time watchdog was pinged

/*
 * Return current time as monotonic seconds.
 * Not affected by RTC changes which is critical for a watchdog.
 */
static time_t curtime(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);

    return ts.tv_sec + (ts.tv_nsec / (1000000000/2));
}

/*
 * Debug print when -s used
 */
void dbgprint(const char* fmt, ...)
{
    if (!simulate) {
        return;
    }

    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    vsyslog(LOG_DEBUG, fmt, ap);
    va_end(ap);
}

/*
 * Like sleep(3) but with automatic retry on signal
 */
static int sleep_with_retry(time_t secs)
{
    struct timespec ts;
    ts.tv_sec = secs;
    ts.tv_nsec = 0;

    for (;;) {
        struct timespec rem = { 0 };

        int st;
        if ((st = nanosleep(&ts, &rem))) {
            if (errno != EINTR) {
                syslog(LOG_CRIT, "nanosleep error %d (%m)!\n", errno);
                return st; // fatal error
            }
        }

        if (!rem.tv_sec && !rem.tv_nsec) {
            return st; // success
        }

        ts = rem; // need resleep
    }
}

/*
 * Signal handler for safe shutdown, etc.
 */
static bool keeprunning = true;
static void sighandler(int sig)
{
    if (sig == SIGTERM) {
        keeprunning = false;
    }
}

/*
 * Do a watchdog tickle.
 *
 * If doexit is true, stop the dogging.
 * Returns true iff the ping happened.
 * Do not bother with a healthcheck otherwise.
 */
static bool wdogPing(void)
{
    static int fd = -1;
    static char c = 0;

    if (!keeprunning) {
        if (fd >= 0 && !simulate) {
            /*
             * Linux watchdog API: writing this value disables kernel
             * watchdog reboot on close (unless the driver prevents it).
             */
            syslog(LOG_WARNING, "Controlled watchdog close!\n");
            write(fd, "V", 1);
            close(fd);
            fd = -1;
        }

        return false;
    }

    if (fd < 0) {
        /*
         * First time -- initialize
         */

#ifdef PERLE_ROUTER
        // We require reqhandlerd to have completed initializations.
        // Historically this is what we did with the default watchdog.
# ifdef USE_PSL_LIBS
        extern BOOL is_req_handler_init_complete(void);
        if (!is_req_handler_init_complete())
# else
        if (access(REQHANDLER_RUNPID_PATH, F_OK))
# endif
        {
            // Too soon; try later.
            syslog(LOG_DEBUG,
                    "Deferring watchdog init (reqhandler not complete)\n");
            sleep_with_retry(watchdog_ping_sec); // extra delay
            lastping = curtime();
            return false;
        }
#endif

        // Ensure that it really is a device file.
        struct stat sb;
        const char* devwatchdog = getconf2("wd", "dev");
        if (!devwatchdog) {
            devwatchdog = DEVWATCHDOG;
        }

        if (0 == stat(devwatchdog, &sb)) {
            if (!S_ISCHR(sb.st_mode)) {
                syslog(LOG_ALERT, "%s is not a chr device!\n",
                        devwatchdog);
                return false;
            }
        }

        // Open and leave open.
        if (simulate) {
            fd = 0x10000; // anything nonnegative
            dbgprint("Faking open\n");
        } else {
            fd = open(devwatchdog, O_WRONLY);
            if (fd < 0) {
                syslog(LOG_CRIT, "Cannot open %s: error %d (%s)",
                        devwatchdog, errno, strerror(errno));
                return false;
            }
        }
        lastping = curtime();

        // Record startup
        syslog(LOG_NOTICE, "Starting watchdog%s\n",
            simulate ? " (simulated)" : "");
        syslog(LOG_DEBUG, "wd.timeout=%d", watchdog_timeout_sec);
        syslog(LOG_DEBUG, "wd.ping=%d", watchdog_ping_sec);

        // Set timeout (when kernel reboot happens).
        // This might fail if the driver does not support it.
        if (!simulate && ioctl(fd, WDIOC_SETTIMEOUT, &watchdog_timeout_sec)) {
            syslog(LOG_ERR, "Set watchdog timeout: Error %d (%s)\n",
                    errno, strerror(errno));
            int oerrno = errno;
            int to;
            if (ioctl(fd, WDIOC_GETTIMEOUT, &to) == 0) {
                char* explain = "";
                if (oerrno == EOPNOTSUPP) {
                    explain = "Watchdog driver does not support "
                              "setting timeout. ";
                }
                syslog(LOG_ERR, "%sUsing default timeout of %d seconds.\n",
                    explain, to);
            }
        } 
    }

    /*
     * Do the watchdog write.  You can see the value changing via:
     *  /sys/class/watchdog/watchdog0/status
     */
    lastping = curtime();
    c = !c;
    if (simulate) {
        dbgprint("PING @%ld %d\n", lastping, c);
    } else {
        write(fd, (void *)&c, 1);
        fsync(fd);
    }

    return true;
}

/*
 * Sleep to adjusted watchdog_ping_sec
 *
 * The intent is to compensate for time already spent on health checks.
 *
 * Also some time accounting so we can check how much "slack" we have.
 * Too little can cause needless reboots.
 * Too much will make the watchdogging pointless.
 */
static void wdogSleep(void)
{
    static time_t maxt = 0;
    time_t now = curtime();
    time_t delta = now - lastping;

    if (delta > maxt) {
        maxt = delta;
        if ((maxt * 4) >= watchdog_ping_sec) {
            // Getting significant, so log it.
            syslog(LOG_WARNING,
                    "max watchdog sleep delta now %lds (ping interval=%ds)\n",
                    maxt, watchdog_ping_sec);
        }
    }

    int sleeptime = watchdog_ping_sec - delta;
    if (sleeptime > 0) {
        sleep_with_retry(sleeptime);
    } else {
        // Falling behind!
        syslog(LOG_WARNING, "nonpositive sleeptime %d!"
                " Healthchecks too slow or wd.ping/wd.timeout too small?",
                sleeptime);
        sleep_with_retry(1);
    }
}

/*
 * The watchdog.
 *
 * Runs until SIGTERM
 */
static void watchdog(void)
{
    /*
     * Main watchdog loop
     */
    while (keeprunning) {

        /*
         * Suitable delay
         */
        wdogSleep();

        /*
         * The critical regular ping
         */
        if (!wdogPing()) {
            continue;
        }

        /*
         * Perform healthchecks
         */
        if (!healthcheck()) {
            syslog(LOG_CRIT, "REBOOTING!\n");
            if (simulate) {
                dbgprint("SYSTEM WOULD HEALTHCHECK REBOOT NOW\n");
            } else {
#ifdef USE_PSL_LIBS
                sleep_with_retry(1);
                reboot_device_server(-1);
#else
                /*
                 * Standard linux reboot.  The presence on the debug
                 * console of a message like this:
                 *
                 *  sam_kernel: system RESTART
                 *
                 * ...means that the SAM kernel is correctly power cycling
                 * which is what we want.
                 */
                sync();
                sleep_with_retry(1);
                reboot(LINUX_REBOOT_CMD_RESTART);
#endif
            }
        }

        if (simulate) {
            time_t now = curtime();
            if ((now - lastping) > watchdog_timeout_sec) {
                dbgprint("SYSTEM WOULD TIMEOUT REBOOT NOW\n");
                exit(EXIT_FAILURE);
            }
        }

    }

    /* Make sure it closes safely */
    wdogPing();
    syslog(LOG_WARNING, "exiting!\n");
}

/*
 * MAINLINE
 */
int main(int argc, char** argv)
{
    /* Handle options */
    int opt;
    while ((opt = getopt(argc, argv, "T:t:s")) != -1) {
        switch (opt) {

        case 'T':
            watchdog_timeout_sec = atoi(optarg);
            if (watchdog_timeout_sec <= 0) {
                fprintf(stderr, "Invalid -t argument %d\n",
                        watchdog_timeout_sec);
                return EXIT_FAILURE;
            }
            break;

        case 't':
            watchdog_ping_sec = atoi(optarg);
            if (watchdog_ping_sec <= 0) {
                fprintf(stderr, "Invalid -t argument %d\n", watchdog_ping_sec);
                return EXIT_FAILURE;
            }
            break;

        case 's':
            simulate = true;
            break;

        default:
            fprintf(stderr, "Usage: " PROGNAME " [-t N] [-T N] [-F]\n");
            fprintf(stderr, " Tune via " CONFIG_PATH "\n");
            fprintf(stderr, " -T N\tReboot after N seconds if not reset "
                    "(default %d or wd.timeout)\n",
                    DEFAULT_WATCHDOG_TIMEOUT_SEC);
            fprintf(stderr, " -t N\tPing every N seconds "
                    "(default %d or wd.ping)\n",
                    DEFAULT_WATCHDOG_PING_SEC);
            fprintf(stderr, " -s\tSimulate only (and run in foreground"
                    "with debug messages)\n");
            return EXIT_FAILURE;
        }
    }

    /*
     * Parse config file
     */
    if (parseconf(CONFIG_PATH)) {
        #define FMT "Cannot parse " CONFIG_PATH " : %m"
        syslog(LOG_ERR, FMT);
        fprintf(stderr, FMT "\n");
        #undef FMT
        return EXIT_FAILURE;
    }

    /*
     * Set defaults if not set from options
     */
    if (watchdog_timeout_sec <= 0) {
        const char* p = getconf2("wd", "timeout");
        if (p) {
            watchdog_timeout_sec = atoi(p);
        }
        if (watchdog_timeout_sec <= 0) {
            watchdog_timeout_sec = DEFAULT_WATCHDOG_TIMEOUT_SEC;
        }
    }

    if (watchdog_ping_sec <= 0) {
        const char* p = getconf2("wd", "ping");
        if (p) {
            watchdog_ping_sec = atoi(p);
        }
        if (watchdog_ping_sec <= 0) {
            watchdog_ping_sec = DEFAULT_WATCHDOG_PING_SEC;
        }
    }

    if (watchdog_ping_sec * 2 > watchdog_timeout_sec) {
        #define FMT "Watchdog ping %d too small for timeout %d\n"
        syslog(LOG_ERR, FMT, watchdog_ping_sec, watchdog_timeout_sec);
        fprintf(stderr, FMT, watchdog_ping_sec, watchdog_timeout_sec);
        #undef FMT
        return EXIT_FAILURE;
    }

    /*
     * Set up signal handling
     */
    struct sigaction sigact;
    sigemptyset(&sigact.sa_mask);
    sigact.sa_flags = 0;

    /*
     * Exit gracefully when asked
     */
    sigact.sa_handler = sighandler;
    sigaction(SIGTERM, &sigact, NULL);
    //sigaction(SIGUSR1, &sigact, NULL); // eventual debug support?

    // So things start off sane
    lastping = curtime();

    if (!simulate) {
        for (int fd = STDERR_FILENO + 1; fd < 64; fd++) {
            (void) close(fd);
        }
    }

    watchdog();

    parseconf_free();

    return EXIT_SUCCESS;
}

#ifndef PERLE_ROUTER
#include <stdarg.h>

void SYSLOG_INTERNAL(int level, const char *restrict fmt, ...)
{
// TODO
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
}
#endif
