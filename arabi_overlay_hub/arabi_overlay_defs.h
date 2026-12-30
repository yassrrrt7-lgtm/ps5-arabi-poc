#ifndef ARABI_OVERLAY_DEFS_H
#define ARABI_OVERLAY_DEFS_H

/* Shared by C and the position-independent SceShellCore bridge assembly. */
#define ARABI_OVERLAY_SOCKET_PATH         "/system_tmp/arabi_overlay.sock"
#define ARABI_OVERLAY_PROTOCOL_MAGIC      0x41524f56 /* "AROV" */
#define ARABI_OVERLAY_PROTOCOL_VERSION    1

#define ARABI_REQ_LAUNCH_VALUE            1
#define ARABI_REQ_LAUNCH_FAILED_VALUE     2
#define ARABI_REQ_SANDBOX_READY_VALUE     3
#define ARABI_REQ_PING_VALUE              4

#define ARABI_REQ_TITLE_ID_SIZE           32
#define ARABI_REQ_SIZE                    40
#define ARABI_RESP_SIZE                   4

#define ARABI_BRIDGE_MAX_PROLOGUE_SIZE    16
#define ARABI_BRIDGE_ABS_JUMP_SIZE        12
#define ARABI_BRIDGE_REL_JUMP_SIZE        5
#define ARABI_BRIDGE_MAX_BLOB_SIZE        2048
#define ARABI_BRIDGE_IO_TIMEOUT_SEC       15
#define ARABI_BRIDGE_SANDBOX_TIMEOUT_SEC  5

/* FreeBSD sockaddr_un: sun_len(1) + AF_UNIX(1) + "/system_tmp/arabi_overlay.sock\0"(31) = 33 */
#define ARABI_BRIDGE_SOCKADDR_SIZE        33
#define ARABI_BRIDGE_SOL_SOCKET           0xffff
#define ARABI_BRIDGE_SO_SNDTIMEO          0x1005
#define ARABI_BRIDGE_SO_RCVTIMEO          0x1006
#define ARABI_BRIDGE_TIMEVAL_SIZE         16

#define ARABI_BRIDGE_TRAMPOLINE_SIZE      \
    (ARABI_BRIDGE_MAX_PROLOGUE_SIZE + ARABI_BRIDGE_REL_JUMP_SIZE)

#endif
