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
    uint64_t vtable;        /* +0x00 */
    volatile int32_t ref;   /* +0x08 */
    uint32_t _pad;          /* +0x0C */
    uint64_t data;          /* +0x10 */
    uint64_t size;          /* +0x18 */
    uint64_t pos;           /* +0x20 */
    char path[32];          /* +0x28 */
} Rdr2MemGFile;

typedef struct {
    uint64_t vtable;        /* +0x00 */
    volatile int32_t ref;   /* +0x08 */
    uint32_t _pad;
} Rdr2FakeOpener;

typedef struct {
    uint64_t orig_get_text;   /* arena_rx trampoline -> 0x561cf90 + 6 (GFxStyledText::SetText) */
    uint32_t mode;            /* 0=passthrough, 1=Arabic shaped+RTL, 2=Latin "[AR] <orig>" */
    uint32_t log_count;       /* number of populated entries (<= RDR2_LOG_CAP) */
    uint32_t log_write_idx;   /* ring buffer write cursor */
    uint32_t hit_count;       /* matched translations count */
    uint64_t call_count;      /* total calls intercepted */
    volatile int32_t log_lock;
    uint32_t out_slot;
    Rdr2LogEntry logs[RDR2_LOG_CAP];
    char out_tls[RDR2_OUT_SLOTS][RDR2_OUT_SLOT_SZ];
    uint64_t orig_get_text_1; /* arena_rx trampoline -> 0x21b6b70 + 6 (CText::Get footer) */
    uint64_t orig_get_text_2; /* arena_rx trampoline -> 0x54d7bb0 + 6 (CreateMovie_LoadState) */
    uint32_t font_hits;       /* number of font_lib_efigs CreateMovie_LoadState hits */
    uint32_t font_gfx_size;   /* byte length of font_lib_efigs_ar.gfx in arena_rw */
    uint64_t font_gfx_va;     /* VA of font_lib_efigs_ar.gfx buffer in arena_rw */
    uint64_t gfile_vtable[20];
    uint64_t opener_vtable[8];
    Rdr2MemGFile mem_gfile;
    Rdr2FakeOpener fake_opener;
    char last_gfx_url[96];
    uint64_t orig_opener_va;  /* saved original GFxFileOpener* for forwarding */
    uint32_t font_open_hits;  /* number of OpenFile/OpenFileEx calls serving mem_gfile */
    uint32_t gfile_next;      /* round-robin index into mem_gfiles pool */
    Rdr2MemGFile mem_gfiles[4];
    uint32_t font_read_hits;  /* number of GFile::Read calls on mem_gfile */
    uint32_t font_create_ok;  /* CreateMovie_LoadState returned non-zero for font_lib_efigs */
    uint32_t font_create_fail;/* CreateMovie_LoadState returned 0 for font_lib_efigs */
    uint32_t _pad_font;
} Rdr2HookState;

#endif /* RDR2_HOOK_TYPES_H */
