#ifndef RDR2_HOOK_TYPES_H
#define RDR2_HOOK_TYPES_H

#include <stdint.h>

#define RDR2_LOG_CAP 128
#define RDR2_LOG_STR_MAX 128
#define RDR2_OUT_SLOTS 16
#define RDR2_OUT_SLOT_SZ 256
#define ARABI_BREADCRUMB_CAP 32

/* Isolated operating modes for the shared Arabi Hub core */
#define ARABI_MODE_PURE_CAPTURE    0u  /* Mode 0: Recon/Capture/Probe only; no CreateMovie/AddFontsFrom */
#define ARABI_MODE_PASSTHROUGH     1u  /* Mode 1: All hooks installed, 100% passthrough (no text/font mod) */
#define ARABI_MODE_LIVE_INJECTION  2u  /* Mode 2: Full live injection (Arabic text + font swap) */
#define ARABI_MODE_FONT_LOAD_ONLY  3u  /* Mode 3: Stage 2 - CreateMovie_LoadState only, save pending_new_mdef */
#define ARABI_MODE_FONT_INSERT     4u  /* Mode 4: Stage 3 - AddFontsFrom(pending_new_mdef) + index 0 move */

/* Black-box stage markers for instant crash root-cause identification */
#define ARABI_STAGE_IDLE                0x00u
#define ARABI_STAGE_ENTRY0_ENTER        0x10u
#define ARABI_STAGE_ENTRY0_EXIT         0x11u
#define ARABI_STAGE_ENTRY1_ENTER        0x20u
#define ARABI_STAGE_ENTRY1_EXIT         0x21u
#define ARABI_STAGE_ENTRY2_ENTER        0x30u
#define ARABI_STAGE_ENTRY2_SWAP         0x31u
#define ARABI_STAGE_ENTRY2_ORIG         0x32u
#define ARABI_STAGE_ENTRY2_RESTORE      0x33u
#define ARABI_STAGE_ENTRY2_EXIT         0x34u
#define ARABI_STAGE_OPENER_MTIME        0x40u
#define ARABI_STAGE_OPENER_OPEN         0x41u
#define ARABI_STAGE_OPENER_OPEN_EX      0x42u
#define ARABI_STAGE_OPENER_SLOT5        0x43u
#define ARABI_STAGE_OPENER_FWD          0x44u
#define ARABI_STAGE_CAPTURE_START       0x50u
#define ARABI_STAGE_CAPTURE_OK          0x51u
#define ARABI_STAGE_CAPTURE_BOUNDS_FAIL 0x52u
#define ARABI_STAGE_GFILE_READ          0x60u
#define ARABI_STAGE_GFILE_SEEK          0x61u
#define ARABI_STAGE_GFILE_DTOR          0x62u

typedef struct {
    uint32_t stage;
    uint32_t _pad;
    uint64_t arg;
} ArabiBreadcrumb;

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
    uint64_t size;
    volatile int32_t ref;
    char data[128];
} Rdr2GStringDesc;

typedef struct {
    uint64_t use_flag;
    uint64_t file_name_pdata;
    uint64_t parent_path_pdata;
} Rdr2LocationInfo;

typedef struct {
    uint64_t orig_get_text;   /* arena_rx trampoline -> 0x561cf90 + 6 (GFxStyledText::SetText) */
    uint32_t mode;            /* ARABI_MODE_PURE_CAPTURE(0), ARABI_MODE_PASSTHROUGH(1), ARABI_MODE_LIVE_INJECTION(2) */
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
    uint64_t opener_vtable[16];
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
    /* --- generic isolation + black-box crash telemetry --- */
    uint32_t text_submode;       /* 0 = Arabic shaped+RTL, 1 = Latin "[AR] <orig>" (in Mode 2) */
    uint32_t _pad_submode;
    uint64_t arena_rw_base;      /* base VA of arena_rw for strict bounds validation */
    uint64_t arena_rw_size;      /* total byte size of arena_rw (4 MB) */
    volatile uint32_t last_hook_stage;
    volatile uint32_t breadcrumb_idx;
    volatile uint64_t last_hook_arg;
    ArabiBreadcrumb breadcrumb_ring[ARABI_BREADCRUMB_CAP];
    uint32_t top_mem_sz[5];
    uint32_t _pad_top_mem;
    uint64_t orig_create_movie; /* arena_rx trampoline -> 0x54d7bb0 + 6 (CreateMovie_LoadState) */
    uint64_t orig_get_mtime;    /* original vt[3] of State_FileOpener (0x55b17f0 + slide) */
    uint32_t mtime_cache_broken;/* one-shot guard */
    uint32_t _pad_mtime;
    uint64_t orig_open_file;    /* original vt[2] of State_FileOpener (0x5456ad0 + slide) */
    /* --- one-shot GFxFontLib::AddFontsFrom injection --- */
    uint64_t fn_add_fonts_from; /* 0x55cb830 + slide */
    uint64_t p_mgr_global_va;   /* 0x88b4fd8 + slide */
    volatile uint32_t in_inject;
    volatile uint32_t injected_done;
    Rdr2GStringDesc ar_url_desc;
    Rdr2GStringDesc empty_str_desc;
    uint64_t pending_new_mdef;
    volatile uint32_t probe_logged;
    volatile uint32_t load_done;
    /* --- Universal Decompression Gate v2 (OodleLZDecoder_DecodeSome + zlib inflate) --- */
    uint64_t orig_oodle_decompress;
    volatile uint32_t oodle_hits;
    volatile uint32_t gate_hits;
    uint64_t orig_zlib_inflate;
    volatile uint32_t zlib_hits;
    volatile uint32_t zlib_gate_hits;
    volatile uint32_t oodle_raw_hits;
    volatile uint32_t text_hits;
    /* --- Shadow-Window Streaming Swap (font_lib_efigs.gfx) --- */
    uint64_t shadow_buf_va;
    uint32_t shadow_buf_size;
    volatile uint32_t swap_done;
    volatile uint64_t swap_decoder;
    uint64_t swap_stream_off;
    uint64_t swap_total;
    uint64_t swap_target_hash; /* 0 -> default 0x53bd9bae9f5dd870ULL (font_lib_efigs.gfx) */
    uint32_t swap_mode;        /* 0=read-only, 1=identity swap (shadow_buf->decBuf), 2=AR gfx swap */
    uint32_t _pad_swap;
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
