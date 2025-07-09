#ifndef _CONFIG_H
#define _CONFIG_H

#define CONFIG_PATH "/etc/watchdog.cfg"

int parseconf(const char* path);
void parseconf_free(void);
const char* getconf(const char* key);
const char* getconf2(const char* key, const char* subkey);

#endif
