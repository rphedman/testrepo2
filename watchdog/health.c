/*
 * Watchdog health checks
 */

#define _DEFAULT_SOURCE

#include <stdlib.h>
#include <stdio.h>
#include <signal.h>
#include <unistd.h>
#include <syslog.h>
#include <paths.h>
#include <string.h>

#include "watchdog.h"
#include "config.h"
#include "health.h"

#ifdef PERLE_ROUTER
# include "pinit.h"
# ifdef USE_PSL_LIBS
#  include "funcs.h"
# else
#  include "perle_traps.h"
#  include "perle_debug.h"
# endif
#endif

// Max total failures before reboot (default)
#define DEFAULT_WATCHDOG_REBOOTFAILS (5)

// Max allowed 1m load (default)
#define DEFAULT_REBOOTLOAD    (30.0)


/******************************
 * HEALTHCHECK ROUTINES BEGIN
 *
 * Add these to healthchecks[]
 *
 * Each routine should return a string indicating the healthcheck
 * failure or NULL if things are fine.
 *
 * *** THESE MUST BE FAST AND SIMPLE! ***
 *
 * Anything that blocks for too long might trigger a reboot.
 *
 ******************************/

#ifdef PERLE_ROUTER
/*
 * reqhandler healthcheck
 */
static const char* check_reqhandler(void)
{
    /*
     * reqhandler must be running
     */
    if (system("systemctl --quiet is-active " PSL_REQHANDLERD_SERVICE_NAME)) {
        return "reqhandler not running!";
    }

    return NULL;
}
#endif


/*
 * System load healthcheck (1 min load average)
 */
double curload = 0.0;
static const char* check_load(void)
{
    static char err[256];
    static double rebootload = -1;
    static double maxload_seen = 5.0;

    if (rebootload == -1) {
        /*
         * Establish max permissible load
         */
        const char* p = getconf2("load", "rebootload");
        if (p) {
            rebootload = atof(p);
        }
        if (rebootload <= 1) {
            rebootload = DEFAULT_REBOOTLOAD;
        }
        syslog(LOG_DEBUG, "load.rebootload=%.2f", rebootload);
    }


    double ld[3];
    if (getloadavg(ld, 3) >= 1) {
        curload = ld[0];

        // syslog record highs.
        if (curload > maxload_seen) {
            maxload_seen = curload;
            syslog(LOG_INFO, "Highest load seen is now: %.2f", maxload_seen);
        }

        if (curload > rebootload) {
            // Request reboot!
            snprintf(err, sizeof err, "system load %.2f > %.2f",
                    curload, rebootload);
            return err;
        }
    }

    return NULL;
}


/*
 * Watchdog testing
 */
static const char* check_test(void)
{
    // Only if this test file exists
#define WDTESTFILE "/tmp/wd"
    FILE* fp = fopen(WDTESTFILE, "r");
    if (fp) {
        int val = 1;
        (void) fscanf(fp, "%d", &val);
        fclose(fp);
        (void) remove(WDTESTFILE);

        if (val > 0) {
            syslog(LOG_INFO, "%s: will sleep %ds\n", __func__, val);
            sleep(val);
        } else if (val < 0) {
            return "SIMULATED HEALTH FAILURE";
        }
    }

    return NULL;
#undef WDTESTFILE
}

/*
 * Healthchecks to run
 */
static struct healthcheck_st {
    int nfails;                 // Number of failures counter
    int nruns;                  // Runs counter (out of howoften)
    const int howoften;         // How often to run (0 to disable)
    const char* name;           // Test name
    const char* (*func)(void);  // Test function
} healthchecks[] = {
#ifdef PERLE_ROUTER
    { 0, 0, 2, "reqhandler",    check_reqhandler    },
#endif
    { 0, 0, 1, "load",          check_load          },
#ifdef PERLE_ROUTER
    { 0, 0, 2, "docker",        check_docker        },
#endif
    { 0, 0, 2, "performance",   health_performance  },
    { 0, 0, 1, "test",          check_test          },
};

/******************************
 * HEALTHCHECK ROUTINES END
 ******************************/

/*
 * Perform healthchecks
 *
 * Returns true if all is okay.
 * Returning false means a reboot is requested.
 */
bool healthcheck(void)
{
    const size_t n_healthchecks = sizeof(healthchecks)/sizeof(*healthchecks);
    int nfails = 0;

    static int rebootfails = -1;
    if (rebootfails <= 0) {
        const char* p = getconf2("wd", "rebootfails");
        if (p) {
            rebootfails = atoi(p);
        }
        if (rebootfails <= 0) {
            rebootfails = DEFAULT_WATCHDOG_REBOOTFAILS;
        }
        syslog(LOG_DEBUG, "wd.rebootfails=%d", rebootfails);
    }

    /*
     * Process all healthchecks.
     */
    for (size_t i = 0; i < n_healthchecks; i++) {
        struct healthcheck_st* hc = &healthchecks[i];

        if (hc->howoften <= 0) {
            // Disabled
            continue;
        }

        if (hc->nruns--) {
            // Not time for this check yet
            continue;
        }

        hc->nruns = hc->howoften - 1;
        dbgprint("Running check %s\n", hc->name);

        const char* err = hc->func();
        if (err) {
            nfails += ++hc->nfails;
            dbgprint("health %s fails %d: %s\n",
                    hc->name, hc->nfails, err);
            syslog(LOG_WARNING, "health %s fails %d: %s\n",
                    hc->name, hc->nfails, err);
            if (nfails >= (rebootfails - 1)) {
                // Getting close to forced reboot; also log internally!
                SYSLOG_INTERNAL(LOG_CRIT, "health %s fails %d: %s\n",
                        hc->name, hc->nfails, err);
            }
        } else {
            hc->nfails = 0;
        }
    }

    if (nfails >= rebootfails) {
        // Things are unacceptable!
        SYSLOG_INTERNAL(LOG_CRIT, "%d total health fails; requesting reboot",
                nfails);
        return false;
    }

    // All is okay
    return true;
}
