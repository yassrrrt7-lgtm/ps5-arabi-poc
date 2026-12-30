#ifndef HUB_BRIDGE_137_H
#define HUB_BRIDGE_137_H

#include <signal.h>
#include <stddef.h>

typedef struct {
    int  hooks_installed;
    int  active_sessions;
    int  bound_pid;
    char bound_tid[32];
    char mode[16];
} hub137_overlay_status_t;

typedef void (*hub137_status_cb_t)(hub137_overlay_status_t *out,
                                   const char *req_tid);

void hub137_set_log_path(const char *path);
void hub137_set_overlay_status_cb(hub137_status_cb_t cb);
int  hub137_start(volatile sig_atomic_t *stop_flag);
void hub137_stop_and_join(void);

#endif
