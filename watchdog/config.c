/*
 * Very stupid config file parser.
 *
 * - Values MUST be of the form:
 *
 *   key = val
 *
 * - Blank lines are allowed.
 *
 * - Comments ("#") MUST be at the start of the line.
 */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <ctype.h>

#include "config.h"

// Max entries
#define CONFSIZ (64)

// All the key/val pairs
static struct {
    const char* key;
    const char* val;
} conftbl[CONFSIZ];
static size_t conftbl_sz = 0;

/*
 * Parse config file.
 * Return nonzero on error.
 */
int parseconf(const char* path)
{
    FILE* fp = fopen(path, "r");
    if (!fp) {
        return -1;
    }

    int ret = 0;
    while (!feof(fp)) {
        char buf[128];
        if (!fgets(buf, sizeof buf, fp)) {
            break;
        }

        char* p = buf;
        if (*p == '#' || *p == '\n') { continue; }

        if (conftbl_sz >= CONFSIZ) {
            errno = ENOMEM;
            ret = -1;
            break;
        }

        buf[strlen(buf) - 1] = '\0'; // zapnl

        /* Skip leading space to find key start */
        while (*p && isspace(*p) && *p != '=') { p++; }
        if (!*p) { continue; }

        /* Find end of key */
        char* key = p;
        while (*p && *p != '=') {
            if (isspace(*p)) { *p++ = '\0'; continue; }
            p++;
        }
        if (!*p) { continue; }
        *p++ = '\0';

        /* Skip leading space to find val start */
        while (*p && isspace(*p)) { p++; }
        if (!*p) { continue; }
        char* val = p;

        /* Stash the key/val pair */
        conftbl[conftbl_sz].key = strdup(key);
        conftbl[conftbl_sz].val = strdup(val);
        conftbl_sz++;
    }

    fclose(fp);
    return ret;
}

/*
 * Free previously read config
 */
void parseconf_free(void)
{
    for (size_t i = 0; i < conftbl_sz; i++) {
        free((void*) conftbl[i].key);
        free((void*) conftbl[i].val);
    }
    conftbl_sz = 0;
}

/*
 * Get a config value by key and subkey.
 *
 * subkey may be NULL if not needed.
 */
const char* getconf2(const char* key, const char* subkey)
{
    char fullkey[64];

    if (subkey) {
        snprintf(fullkey, sizeof fullkey, "%s.%s", key, subkey);
    } else {
        strncpy(fullkey, key, sizeof(fullkey) - 1);
        fullkey[sizeof(fullkey)-1] = '\0';
    }

    for (size_t i = 0; i < conftbl_sz; i++) {
        if (strcmp(conftbl[i].key, fullkey)) {
            continue;
        }
        return conftbl[i].val; // Found
    }

    return NULL; // Not found
}

/*
 * Get a config value.
 */
const char* getconf(const char* key)
{
    return getconf2(key, NULL);
}
