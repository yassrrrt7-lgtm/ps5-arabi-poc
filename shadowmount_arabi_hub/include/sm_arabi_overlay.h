#ifndef SM_ARABI_OVERLAY_H
#define SM_ARABI_OVERLAY_H

#include <stdbool.h>
#include <sys/types.h>

typedef struct {
  int active_sessions;
  int bound_pid;
  char bound_tid[32];
  char mode[16];
} sm_arabi_overlay_status_t;

void sm_arabi_overlay_on_sandbox_ready(const char *title_id);
void sm_arabi_overlay_on_launch_failed(const char *title_id);
void sm_arabi_overlay_on_exec(pid_t pid, const char *title_id);
void sm_arabi_overlay_on_exit(pid_t pid);
void sm_arabi_overlay_shutdown(void);
void sm_arabi_overlay_get_status(sm_arabi_overlay_status_t *out,
                                 const char *req_tid);

#endif
