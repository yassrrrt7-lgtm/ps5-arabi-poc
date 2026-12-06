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
    /* --- diagnostics / bypass state (appended: older offsets unchanged) --- */
    uint32_t font_step_mask;  /* RDR2_STEP_* bits: which stages of the font path really executed */
    uint32_t font_armed;      /* 1 while rdr2_hook_entry_2 is inside CreateMovie_LoadState for font_lib */
    uint32_t font_serve_pending; /* 1 = next OpenFile/OpenFileEx (any URL) serves our GFile */
    uint32_t open_any_hits;   /* OpenFile/OpenFileEx calls seen on fake_opener (any URL) */
    uint32_t mtime_hits;      /* GetFileModifyTime calls seen on fake_opener */
    uint32_t release_hits;    /* GFile destructor (vt[0]/vt[1]) calls on our GFile */
    uint32_t fwd_open_hits;   /* OpenFile/OpenFileEx forwarded to the original opener */
    uint32_t font_attempts;   /* times the font swap was armed */
    char last_open_url[96];   /* URL seen by the last OpenFile/OpenFileEx while armed */
    /* --- safe pass-through capture for original font_lib_efigs --- */
    uint32_t capture_mode;       /* 1 = capture original memory:$ buffer & pass through to orig_opener */
    uint32_t orig_font_captured; /* 1 once captured */
    uint64_t orig_font_addr;     /* parsed VA from memory:$<hex>,<dec>,... */
    uint32_t orig_font_size;     /* parsed byte length */
    uint32_t orig_font_buf_cap;  /* capacity of capture buffer in arena_rw */
    uint64_t orig_font_buf_va;   /* VA of capture buffer in arena_rw */
} Rdr2HookState;

#define RDR2_STEP_HOOK_ENTER   (1u << 0)  /* hook entry_2 reached for font_lib_efigs */
#define RDR2_STEP_SWAPPED      (1u << 1)  /* state_bag->opener replaced by fake_opener */
#define RDR2_STEP_MTIME        (1u << 2)  /* vt[3] GetFileModifyTime called (cache key built) */
#define RDR2_STEP_OPEN_ANY     (1u << 3)  /* vt[2]/vt[4] reached (cache miss -> real open) */
#define RDR2_STEP_OPEN_SERVED  (1u << 4)  /* our GFile handed to the loader */
#define RDR2_STEP_TELL         (1u << 5)  /* GFile vt[5] Tell */
#define RDR2_STEP_READ         (1u << 6)  /* GFile vt[11] Read */
#define RDR2_STEP_SEEK         (1u << 7)  /* GFile vt[15] Seek */
#define RDR2_STEP_GETPATH      (1u << 8)  /* GFile vt[2] GetFilePath */
#define RDR2_STEP_RELEASE      (1u << 9)  /* GFile destructor reached via refcount==0 */
#define RDR2_STEP_ORIG_OK      (1u << 10) /* CreateMovie_LoadState returned non-NULL */
#define RDR2_STEP_ORIG_NULL    (1u << 11) /* CreateMovie_LoadState returned NULL */
#define RDR2_STEP_FWD_OPEN     (1u << 12) /* open forwarded to original opener */
#define RDR2_STEP_LEN          (1u << 13) /* GFile vt[7]/vt[8] GetLength */
#define RDR2_STEP_SKIP         (1u << 14) /* GFile vt[12] SkipBytes */


#endif /* RDR2_HOOK_TYPES_H */
