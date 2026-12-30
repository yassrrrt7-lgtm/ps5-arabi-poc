#ifndef SM_ARABI_SELF_UPDATE_H
#define SM_ARABI_SELF_UPDATE_H

#include <stdbool.h>
#include <stddef.h>

#define SM_ARABI_LATEST_ELF_PATH  "/user/data/shadowmount_arabi_hub.latest.elf"
#define SM_ARABI_LATEST_META_PATH "/user/data/shadowmount_arabi_hub.latest.sha256"
#define SM_ARABI_STAGING_ELF_PATH "/user/data/shadowmount_arabi_hub.new.elf.tmp"
#define SM_ARABI_CHAIN_LOCK_PATH  "/system_tmp/sm_arabi_self_chain.lock"

int sm_arabi_self_update_rev(void);
const char *sm_arabi_self_update_git(void);
const char *sm_arabi_self_update_tag(void);

/* Must be called as the very first statement in main() before any init. */
void sm_arabi_self_update_try_boot_latest(void);

/* Verify ELF header, size bounds, optional size & SHA-256, then atomically
 * install to SM_ARABI_LATEST_ELF_PATH (0755) + sidecar metadata (0644). */
int sm_arabi_self_update_save_latest(const char *staging_path,
                                     const char *expected_sha256,
                                     long long expected_size,
                                     long long *verified_size_out,
                                     char sha_out[65],
                                     const char **err_out);

/* Arm post-shutdown handoff to elfldr (127.0.0.1:9021). */
void sm_arabi_self_update_arm_reload(const char *sha256_hex);

/* Called at the very end of main() after ALL hooks, sockets, ports, and
 * worker threads have been completely shut down. */
void sm_arabi_self_update_exec_pending(void);

#endif
