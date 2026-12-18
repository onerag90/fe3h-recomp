// Update check and one-click update from the project's releases (runtime/updater.c; the start screen drives it)
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UPD_IDLE,           // not checked
    UPD_CHECKING,
    UPD_LATEST,         // this is the newest release
    UPD_CHECK_FAILED,   // offline, server unreachable, unexpected answer (msg)
    UPD_AVAILABLE,      // tag / version: a newer release
    UPD_DOWNLOADING,    // progress 0..1 (-1: size unknown)
    UPD_VERIFYING,
    UPD_INSTALLING,
    UPD_READY,          // installed: restart to run it (updater_restart)
    UPD_FAILED,         // the update didn't install (msg); the program as it was
    UPD_BROKEN,         // the update failed and not every file could be put back (msg: what to do)
} UpdState;

typedef struct {
    UpdState state;
    char tag[32];      // "v0.2.1"
    char version[32];  // "0.2.1"
    float progress;
    char msg[300];
} UpdStatus;

void updater_startup(void);                 // at start: removes what a finished update left (old files, .update/)
void updater_check(const char *current);    // in the background: the newest release vs this version ("0.2.1")
const char *updater_no_check(void);         // no curl (Wine / Proton): why checks can't work, else NULL (addons.c too)
void updater_install(void);                 // in the background, from UPD_AVAILABLE: download, verify, swap the files
void updater_status(UpdStatus *out);
bool updater_can_install(void);             // Windows, run from a release folder (files.txt next to fe3hrecomp.exe)
void updater_set_blocked(bool blocked);     // the start screen is setting up / building: no update until it's done
bool updater_blocked(void);
const char *updater_release_page(void);     // the found release's page (else the releases list)
void updater_restart(void);                 // start the (new) program again and end this one
// curl <url> -o <out> in the background (Windows' own curl.exe; errors in <out>.log), as the update's download uses it;
// max_s 0: as long as it moves (runtime/addons.c). A PlatProc: plat_proc_wait it; 0 = failed to start.
intptr_t updater_curl_start(const char *url, const char *out, int max_s);

#ifdef __cplusplus
}
#endif
