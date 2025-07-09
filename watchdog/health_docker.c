/*
 * Docker health checks
 */
#ifdef PERLE_ROUTER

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
#include "docker/docker_api.h"

/*
 * Define this to have the docker pausing run threaded.
 * Recommended so that watchdog does not fall behind at high load.
 */
#define THREADED_PAUSE_DOCKER

// Max total failures before reboot (default)
#define DEFAULT_WATCHDOG_REBOOTFAILS (5)

// Max allowed 1m load (default)
#define DEFAULT_REBOOTLOAD    (30.0)

// Load threshold for pausing docker (default)
#define DEFAULT_DOCK_PAUSELOAD  (20.0)

// Load threshold for unpausing docker (default)
#define DEFAULT_DOCK_UNPAUSELOAD  (15.0)

#ifdef THREADED_PAUSE_DOCKER
# include <pthread.h>
/*
 * A weird bug in ARM64 Deb10 means you cannot return a 1-byte
 * (e.g. bool) from a thread without causing stack corruption.
 * Use something that is more void* aligned.
 */
typedef unsigned long thread_return_t;
#endif

/*
 * Actual docker container paused state as reported per API
 */
static bool dock_paused = false;

/*
 * Is docker alive?
 */
static bool is_docker_alive(void)
{
#define DOCKER_RUNPID_PATH _PATH_VARRUN "docker.pid"
    FILE* fp = fopen(DOCKER_RUNPID_PATH, "r");
    if (fp) {
        pid_t pid = 0;
        (void) fscanf(fp, "%d", &pid);
        fclose(fp);
        return 0 == kill(pid, 0);
    }
    return false;
}

/*
 * Is dockpslapi alive?
 */
static bool is_dockpslapi_alive(void)
{
    return 0 == access(_PATH_VARRUN "/" DOCKERAPI_SOCK_PATH, F_OK);
}

/*
 * Is container management fully up?
 */
static bool is_container_management_up(void)
{
    return is_docker_alive() && is_dockpslapi_alive();
}

/*
 * Does the actual docker pause using dockpslapi.
 * Returns true on success and sets dock_paused.
 */
static bool pauseDockerByApi(bool pause)
{
    bool ret = true;

    double load = curload;
    DockPause* pret;

    if (!is_docker_alive()) {
        // Probably got disabled in the meanwhile
        syslog(LOG_NOTICE, "Could not %spause containers because "
               "docker is not running", pause ? "" : "un");
        return false;
    }

    if (!is_dockpslapi_alive()) {
        // Can't do it
        syslog(LOG_NOTICE, "Could not %spause containers because "
               "docker API is not running", pause ? "" : "un");
        return false;
    }

#define WDPF "/tmp/wdpausefail"
    if (0 == access(WDPF, F_OK)) {
        // TESTING: force an API failure
        dbgprint("%s: FAKING %sPAUSE FAILURE (%s)\n",
            __func__, pause ? "" : "UN", WDPF);
        (void) remove(WDPF);
        pret = NULL;
        sleep(20); // simulate being bogged down
#undef WDPF
    } else {
        // Do the pause/unpause!
        pret = dockPause("", pause);
    }

    if (!pret || *pret->err) {
        // Failed
        const char* err = pret ? pret->err : "no response";
        syslog(LOG_ERR, "Could not %spause containers: %s",
                pause ? "" : "un", err);
        ret = false;
    } else {
        // It worked; record success
        bool changed = dock_paused != pause;
        dock_paused = pause;

        if (changed) {
            if (pause) {
                syslog(LOG_NOTICE,
                        "Load too high (%.2f); paused all containers",
                        load);
            } else {
                syslog(LOG_NOTICE,
                        "Load now okay (%.2f); unpaused all containers",
                        load);
            }
        }
    }

    dock_pause__free_unpacked(pret, NULL);

    return ret;
}

#ifdef THREADED_PAUSE_DOCKER
static pthread_t tid;

// Thread states
static enum taskstate_e {
    TASK_IDLE,
    TASK_BUSY_PAUSE,
    TASK_BUSY_UNPAUSE,
    TASK_COMPLETE, // only the thread is allowed to set this
} taskstate = TASK_IDLE;

// Above as strings for debugging
static const char* taskstate_str[] = {
    [TASK_IDLE]         = "TASK_IDLE",
    [TASK_BUSY_PAUSE]   = "TASK_BUSY_PAUSE",
    [TASK_BUSY_UNPAUSE] = "TASK_BUSY_UNPAUSE",
    [TASK_COMPLETE]     = "TASK_COMPLETE",
};

/*
 * Set tasks state
 */
static inline void set_taskstate(enum taskstate_e e)
{
    dbgprint("%s: %s\n", __func__, taskstate_str[e]);
    taskstate = e;
}

/*
 * The actual docker pause task (mostly wraps pauseDockerByApi())
 */
static void* pauseDockerTask(void* arg)
{
    thread_return_t pauseDockerOk = pauseDockerByApi((bool) arg);
    set_taskstate(TASK_COMPLETE);
    return (void*) pauseDockerOk;
}

/*
 * Threaded version of pauseDockerByApi()
 *
 * Starts task as per pause.
 * Does nothing if already in progress.
 * Returns 0 on success, >0 on nonfatal errors, <0 on fatal errors.
 */
static int startPauseDockerThread(bool pause)
{
    const char* taskname = pause ? "pausing" : "unpausing";

    if (taskstate == TASK_COMPLETE) {
        syslog(LOG_INFO, "Docker %s thread complete; needs collecting",
                taskname);
        return 1;
    }

    if (taskstate != TASK_IDLE) {
        syslog(LOG_INFO,
                "Docker %s thread already in progress; not restarting",
                taskname);
        return 2;
    }

    pthread_attr_t attr;
    if (pthread_attr_init(&attr)) {
        syslog(LOG_ERR, "Could not initialize docker %s thread", taskname);
        return -3;
    }

    if (pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_JOINABLE)) {
        syslog(LOG_ERR, "Could not prepare docker %s thread", taskname);
        pthread_attr_destroy(&attr);
        return -4;
    }

    // Try to start up and change state
    set_taskstate(pause ? TASK_BUSY_PAUSE : TASK_BUSY_UNPAUSE);
    int err = pthread_create(&tid, &attr, pauseDockerTask, (void*) pause);
    if (err) {
        set_taskstate(TASK_IDLE);
        syslog(LOG_ERR, "Could not start docker %s thread (%s)",
                taskname, strerror(err));
        pthread_attr_destroy(&attr);
        return -5;
    }

    // Ok, task in progress.
    dbgprint("Started task %ld\n", tid);

    pthread_attr_destroy(&attr);
    return 0;
}
#endif

/*
 * Pause or unpause docker (threaded or direct)
 */
static void pauseDocker(bool pause)
{
#ifdef THREADED_PAUSE_DOCKER
    int ret = startPauseDockerThread(pause);
    int lvl = -1;
    if (ret < 0) {
        lvl = LOG_WARNING;
    } else if (ret > 0) {
        lvl = LOG_DEBUG;
    }
    if (lvl > 0) {
        syslog(lvl, "startPauseDockerThread() -> %d", ret);
    }
#else
    pauseDockerByApi(pause);
#endif
}

/*
 * Docker throttling
 */
const char* check_docker(void)
{
    static double pauseload = -1;
    static double unpauseload = -1;

    if (pauseload == -1) {
        /*
         * Establish pause/unpause load levels
         */
        const char* p = getconf2("docker", "pauseload");
        if (p) {
            pauseload = atof(p);
        }
        if (pauseload <= 1) {
            pauseload = DEFAULT_DOCK_PAUSELOAD;
        }

        p = getconf2("docker", "unpauseload");
        if (p) {
            unpauseload = atof(p);
        }
        if (unpauseload <= 1) {
            unpauseload = DEFAULT_DOCK_UNPAUSELOAD;
        }

        // Sanity check
        if (unpauseload >= pauseload) {
            syslog(LOG_ERR,
                    "ERROR: docker.unpauseload >= docker.pauseload"
                    "(%.2f >= %.2f). Setting both to system defaults",
                    unpauseload, pauseload);
            pauseload = DEFAULT_DOCK_PAUSELOAD;
            unpauseload = DEFAULT_DOCK_UNPAUSELOAD;
        }
        syslog(LOG_DEBUG, "docker.pauseload=%.2f", pauseload);
        syslog(LOG_DEBUG, "docker.unpauseload=%.2f", unpauseload);
    }

    /*
     * See if docker is actually enabled.
     * We try several times before giving up completely.
     */
    static enum {
        DOCKER_UNKNOWN,
        DOCKER_ENABLED,
        DOCKER_DISABLED
    } docker_status = DOCKER_UNKNOWN;

    static int dockerchecks = 0;
    if (docker_status == DOCKER_UNKNOWN) {
        const int maxdockerchecks = 5;
        /*
         * Check for live docker process
         */
        dockerchecks++;
        if (is_container_management_up()) {
            syslog(LOG_NOTICE, "docker is running and will be monitored");
            docker_status = DOCKER_ENABLED;
            /*
             * Unpause containers in case they were left paused.
             *
             * TODO if "pause" exposed via CLI, this must be
             * readdressed because maybe the user may actually
             * wants them paused!
             */
            pauseDocker(false);
        } else if (dockerchecks > maxdockerchecks) {
            /* Missing too long; give up */
            syslog(LOG_NOTICE,
                   "docker is not running and so will not be monitored");
            docker_status = DOCKER_DISABLED;
        }

        return NULL;
    }

    if (docker_status == DOCKER_DISABLED) {
        // Disabled
        if (is_container_management_up()) {
            // Maybe alive again
            dockerchecks = 0;
            docker_status = DOCKER_UNKNOWN;
            syslog(LOG_DEBUG, "docker might be running again");
        }

        return NULL;
    }

    /*
     * If we got here, state is DOCKER_ENABLED
     */

    if (!is_docker_alive()) {
        // Oops, seems to have gone away. Restart checking.
        dockerchecks = 0;
        docker_status = DOCKER_UNKNOWN;
        syslog(LOG_DEBUG, "docker might have stopped");
        return NULL;
    }

    /*
     * Docker is really alive
     */
#ifdef THREADED_PAUSE_DOCKER
    if (taskstate == TASK_COMPLETE) {
        // Finished from previous run; collect results and continue.
        thread_return_t pauseDockerOk;
        dbgprint("joining TASK_COMPLETE task %ld\n", tid);
        int st = pthread_join(tid, (void**) &pauseDockerOk);
        if (st) {
            syslog(LOG_ERR, "pthread_join failed: %d", st); // unlikely
        } else {
            // Collected, so now idle (i.e. ready to start again)
            tid = 0;
            set_taskstate(TASK_IDLE);
            if (!pauseDockerOk) {
                syslog(LOG_ERR, "docker pause/unpause failed");
            }
        }
    } else if (taskstate != TASK_IDLE) {
        // Task still busy; cannot proceed at this time
        dbgprint("%s: not TASK_IDLE (%s); do nothing this time\n",
            __func__, taskstate_str[taskstate]);
        return NULL;
    }
#endif

    if (dock_paused) {
        // unpause if things have settled
        if (curload < unpauseload) {
            pauseDocker(false);
        }
    } else {
        // pause if things are getting nasty
        if (curload > pauseload) {
            pauseDocker(true);
        }
    }

    return NULL;
}
#endif
