#ifndef RDR2_HOOK_TYPES_H
#define RDR2_HOOK_TYPES_H

#include <stdint.h>

#define RDR2_LOG_CAP 128
#define RDR2_LOG_STR_MAX 56
#define RDR2_OUT_SLOTS 16
#define RDR2_OUT_SLOT_SZ 256

typedef struct {
    uint32_t hash;
    uint32_t seen_count;
    char orig[RDR2_LOG_STR_MAX];
} Rdr2LogEntry;

typedef struct {
    uint64_t orig_get_text; /* arena_rx trampoline -> 0x21b6b70 + 6 */
    uint32_t mode;          /* 0=passthrough, 1=Arabic shaped+RTL, 2=Latin "[AR] <orig>" */
    uint32_t log_count;     /* number of populated entries (<= RDR2_LOG_CAP) */
    uint32_t log_write_idx; /* ring buffer write cursor */
    uint32_t hit_count;     /* matched translations count */
    uint64_t call_count;    /* total calls intercepted */
    volatile int32_t log_lock;
    uint32_t out_slot;
    Rdr2LogEntry logs[RDR2_LOG_CAP];
    char out_tls[RDR2_OUT_SLOTS][RDR2_OUT_SLOT_SZ];
    uint64_t orig_get_text_1; /* arena_rx trampoline -> 0x21b1ca0 + 6 */
    uint64_t orig_get_text_2; /* arena_rx trampoline -> 0x21b69c0 + 6 */
} Rdr2HookState;

#endif /* RDR2_HOOK_TYPES_H */
