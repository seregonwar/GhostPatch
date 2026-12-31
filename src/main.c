#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <ps5/kernel.h>

#include "cr_log.h"
#include "privilege.h"
#include "target.h"
#include "version.h"
#include "web.h"

static void *game_monitor(void *arg)
{
    (void)arg;
    char last[256] = "";
    for (;;) {
        cr_target_t t;
        char err[160] = "";
        if (cr_target_resolve(&t, err, sizeof err) == 0) {
            char sig[256];
            snprintf(sig, sizeof sig, "%d %s %s %llx", (int)t.pid, t.title, t.version,
                     (unsigned long long)t.base);
            if (strcmp(sig, last) != 0) {
                cr_log("game monitor: running pid=%d title=%s version=%s exe=%s "
                       "base=0x%llx size=0x%llx",
                       (int)t.pid, t.title, t.version[0] ? t.version : "?",
                       t.exe_path[0] ? t.exe_path : "?",
                       (unsigned long long)t.base, (unsigned long long)t.size);
                snprintf(last, sizeof last, "%s", sig);
            }
        } else if (last[0]) {
            cr_log("game monitor: game closed / not running (%s)", err);
            last[0] = '\0';
        }
        sleep(2);
    }
    return NULL;
}

int main(void)
{
    cr_mkdirs(CR_DATA_DIR);
    cr_mkdirs(CR_DATA_DIR "/patches/xml_prospero");
    cr_mkdirs(CR_DATA_DIR "/patches/xml");
    cr_log_rotate();
    cr_log("GhostPatch %s starting (fw 0x%08x)", CR_VERSION, kernel_get_fw_version());
    if (cr_unjail_self() != 0)
        cr_log("continuing without full sandbox escape; game file access may be limited");

    pthread_t mon;
    if (pthread_create(&mon, NULL, game_monitor, NULL) == 0)
        pthread_detach(mon);

    if (cr_web_serve() != 0) {
        cr_log("web server could not start; exiting");
        return 1;
    }
    return 0;
}
