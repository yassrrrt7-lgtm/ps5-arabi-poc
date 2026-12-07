#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RDR2_HOST_TEST 1
#include "../ps5_hub/rdr2_menu_pic.c"

static uint64_t g_last_args[6];
static const char *g_last_str = NULL;
static uint64_t g_last_len = 0;

static uint64_t mock_orig_styled_set_text(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                                          uint64_t rcx, uint64_t r8, uint64_t r9) {
    g_last_args[0] = rdi;
    g_last_args[1] = rsi;
    g_last_args[2] = rdx;
    g_last_args[3] = rcx;
    g_last_args[4] = r8;
    g_last_args[5] = r9;
    g_last_str = (const char *)(uintptr_t)rsi;
    g_last_len = rdx;
    return 1;
}

static int has_pfb_utf8(const char *s) {
    for (size_t k = 0; s[k] && s[k + 1] && s[k + 2]; k++) {
        if ((uint8_t)s[k] == 0xEF &&
            ((uint8_t)s[k + 1] == 0xBA || (uint8_t)s[k + 1] == 0xBB)) {
            return 1;
        }
    }
    return 0;
}

static char g_mock_orig_open_url[128];
static void *g_mock_orig_gfile = (void *)0xDEADCAFEULL;
static void *g_mock_orig_last_rdi = NULL;
static void *mock_orig_open_ex(void *opener, const char *purl, void *plog, int32_t flags, int32_t mode) {
    (void)plog; (void)flags; (void)mode;
    g_mock_orig_last_rdi = opener;
    if (purl) snprintf(g_mock_orig_open_url, sizeof(g_mock_orig_open_url), "%s", purl);
    return g_mock_orig_gfile;
}

static uint64_t g_mock_create_ret = 1;
static void *g_mock_create_last_opener = NULL;

static uint64_t mock_orig_create_movie(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                                       uint64_t rcx, uint64_t r8, uint64_t r9) {
    (void)rsi; (void)rdx; (void)rcx; (void)r8; (void)r9;
    uint64_t state_bag = *(const uint64_t *)(uintptr_t)(rdi + 0x10ULL);
    g_mock_create_last_opener = state_bag ? *(void *const *)(uintptr_t)(state_bag + 0x10ULL) : NULL;
    return g_mock_create_ret;
}

static const char *mock_orig_ctext_get(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                                        uint64_t rcx, uint64_t r8, uint64_t r9) {
    (void)rdi; (void)rsi; (void)rdx; (void)rcx; (void)r8; (void)r9;
    return "Back";
}

typedef struct {
    uint64_t *vtable;
    int32_t pos;
    int32_t len;
    const uint8_t *data;
} MockRpfGFile;

static int32_t mock_rpf_tell(void *gf) { return ((MockRpfGFile *)gf)->pos; }
static int32_t mock_rpf_len(void *gf) { return ((MockRpfGFile *)gf)->len; }
static int32_t mock_rpf_seek(void *gf, int32_t off, int32_t orig) {
    MockRpfGFile *m = (MockRpfGFile *)gf;
    if (orig == 0) m->pos = off;
    return m->pos;
}
static int32_t mock_rpf_read(void *gf, uint8_t *dst, int32_t n) {
    MockRpfGFile *m = (MockRpfGFile *)gf;
    if (m->pos < 0 || m->pos >= m->len) return 0;
    int32_t avail = m->len - m->pos;
    if (n > avail) n = avail;
    memcpy(dst, m->data + m->pos, (size_t)n);
    m->pos += n;
    return n;
}
static MockRpfGFile *g_mock_rpf_ret = NULL;
static void *mock_orig_vt2_open(void *opener, const char *purl, int32_t flags, int32_t mode) {
    (void)opener; (void)purl; (void)flags; (void)mode;
    return g_mock_rpf_ret;
}

typedef struct {
    uint64_t *data;
    uint64_t count;
    uint64_t capacity;
} MockFontLibImpl;

typedef struct {
    uint64_t pad0;
    uint64_t pad1;
    MockFontLibImpl *impl;
} MockFontLib;

typedef struct {
    uint64_t pad0;
    uint64_t pad1;
    uint64_t pad2;
    uint64_t data_def; /* +0x18 */
} MockBindStates;

typedef struct {
    uint64_t pad[7];   /* +0x00..+0x30 */
    MockBindStates *bind_states; /* +0x38 */
} MockMovieDef;

static uint64_t g_mock_fontlib_ptr_trapped(uint64_t a, uint32_t b) {
    (void)a; (void)b;
    assert(0 && "FATAL: called vt[4] on *(loader_impl + 0x10) GFxLoadStates!");
    return 0;
}

static MockFontLib *g_mock_fontlib_ptr = NULL;
static uint64_t mock_bag_get_state_addref(uint64_t bag, uint32_t state_type) {
    (void)bag;
    return (state_type == 0x13U) ? (uint64_t)(uintptr_t)g_mock_fontlib_ptr : 0ULL;
}

static int g_mock_addfonts_calls = 0;
static uint64_t g_mock_last_add_impl = 0;
static void mock_add_fonts_from(uint64_t impl_va, uint64_t new_mdef) {
    g_mock_addfonts_calls++;
    g_mock_last_add_impl = impl_va;
    const MockMovieDef *md = (const MockMovieDef *)(uintptr_t)new_mdef;
    assert(md && md->bind_states && md->bind_states->data_def);
    MockFontLibImpl *impl = (MockFontLibImpl *)(uintptr_t)impl_va;
    if (impl->count < impl->capacity) {
        impl->data[impl->count++] = md->bind_states->data_def;
    }
}

static uint64_t mock_mem_open_noop(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                                   uint64_t rcx, uint64_t r8, uint64_t r9) {
    (void)rdi; (void)rsi; (void)rdx; (void)rcx; (void)r8; (void)r9;
    return 0x55551234ULL;
}

static uint64_t g_mock_inject_ret = 0;
static int g_mock_inject_inner_calls = 0;
static char g_mock_inject_seen_url[128];
static uint64_t mock_inject_create_movie(uint64_t rdi, uint64_t rsi, uint64_t rdx,
                                         uint64_t rcx, uint64_t r8, uint64_t r9) {
    (void)r8; (void)r9;
    const Rdr2LocationInfo *loc = (const Rdr2LocationInfo *)(uintptr_t)rsi;
    const Rdr2GStringDesc *fn_desc = (const Rdr2GStringDesc *)(uintptr_t)(loc->file_name_pdata & ~3ULL);
    if (fn_desc && strstr(fn_desc->data, "font_lib_efigs_ar.gfx") != NULL) {
        g_mock_inject_inner_calls++;
        snprintf(g_mock_inject_seen_url, sizeof(g_mock_inject_seen_url), "%s", fn_desc->data);
        assert(loc->use_flag == 3ULL);
        assert(rdx == 0x80041ULL);
        assert(rcx == 0ULL);
        assert((fn_desc->size & 0x8000000000000000ULL) != 0);
        assert((fn_desc->size & 0x7fffffffffffffffULL) == strlen(fn_desc->data));
        assert(fn_desc->ref == 0x10000000);
        const Rdr2GStringDesc *par_desc = (const Rdr2GStringDesc *)(uintptr_t)(loc->parent_path_pdata & ~3ULL);
        assert((par_desc->size & 0x8000000000000000ULL) != 0 && par_desc->data[0] == '\0' && par_desc->ref > 0);
        Rdr2HookState *cur_st = rdr2_get_state();
        assert(cur_st && cur_st->in_inject == 1U);
        /* Simulate fiDeviceMemory::Open firing on the internal font_lib_efigs_ar.gfx load */
        assert(rdr2_hook_entry_2(rdi, (uint64_t)(uintptr_t)fn_desc->data, 1, 0, 0, 0) == 0x55551234ULL);
        return g_mock_inject_ret;
    }
    return 0xCAFEBABEULL;
}

static uint64_t g_mock_oodle_last_args[12];
static uint8_t g_mock_oodle_fill[4096];
static size_t g_mock_oodle_fill_len = 0;
static int32_t g_mock_oodle_dec_cnt = 0;
static int32_t g_mock_oodle_comp_used = 77;
static int64_t g_mock_oodle_ret = 1;

static int g_mock_oodle_lz_dict_ok = 1;
static uint8_t *g_mock_oodle_orig_stream = NULL;
static uint64_t g_mock_oodle_stream_off = 0;

static int64_t mock_oodle_decode_some(
    uint64_t decoder, uint64_t out_ptr, uint64_t decBuf, int64_t decBufPos,
    int64_t decBufferSize, int64_t decBufAvail, uint64_t compBuf, int64_t compAvail,
    uint64_t fuzzSafe, uint64_t checkCRC, uint64_t verbosity, uint64_t threadPhase) {
    (void)decoder; (void)decBufferSize; (void)compBuf; (void)compAvail;
    (void)fuzzSafe; (void)checkCRC; (void)verbosity; (void)threadPhase;
    g_mock_oodle_last_args[0] = decoder;
    g_mock_oodle_last_args[1] = out_ptr;
    g_mock_oodle_last_args[2] = decBuf;
    g_mock_oodle_last_args[3] = (uint64_t)decBufPos;
    g_mock_oodle_last_args[4] = (uint64_t)decBufferSize;
    g_mock_oodle_last_args[5] = (uint64_t)decBufAvail;
    g_mock_oodle_last_args[6] = compBuf;
    g_mock_oodle_last_args[7] = (uint64_t)compAvail;
    g_mock_oodle_last_args[8] = fuzzSafe;
    g_mock_oodle_last_args[9] = checkCRC;
    g_mock_oodle_last_args[10] = verbosity;
    g_mock_oodle_last_args[11] = threadPhase;
    if (g_mock_oodle_orig_stream && decBuf && decBufPos >= 0) {
        /* Verify LZ back-reference dictionary: all previously decoded bytes before decBuf+decBufPos must still match original stream! */
        uint64_t cur_off = g_mock_oodle_stream_off;
        if (cur_off > 0) {
            const uint8_t *base_ptr = (const uint8_t *)(uintptr_t)(decBuf + (uint64_t)decBufPos - cur_off);
            if (memcmp(base_ptr, g_mock_oodle_orig_stream, cur_off) != 0) {
                g_mock_oodle_lz_dict_ok = 0;
            }
            /* Simulate Oodle reading a back-reference at decBuf + decBufPos - dist (dist = cur_off) */
            volatile uint8_t probe_first = *((const uint8_t *)(uintptr_t)(decBuf + (uint64_t)decBufPos - cur_off));
            volatile uint8_t probe_last  = *((const uint8_t *)(uintptr_t)(decBuf + (uint64_t)decBufPos - 1ULL));
            if (probe_first != g_mock_oodle_orig_stream[0] || probe_last != g_mock_oodle_orig_stream[cur_off - 1ULL]) {
                g_mock_oodle_lz_dict_ok = 0;
            }
        }
        size_t n = (size_t)g_mock_oodle_dec_cnt;
        memcpy((uint8_t *)(uintptr_t)decBuf + (size_t)decBufPos, g_mock_oodle_orig_stream + cur_off, n);
        g_mock_oodle_stream_off += n;
    } else if (decBuf && g_mock_oodle_fill_len > 0 && decBufPos >= 0) {
        size_t n = (g_mock_oodle_fill_len <= (size_t)decBufAvail) ? g_mock_oodle_fill_len : (size_t)decBufAvail;
        memcpy((uint8_t *)(uintptr_t)decBuf + (size_t)decBufPos, g_mock_oodle_fill, n);
    }
    if (out_ptr) {
        Rdr2OodleDecodeOut *out = (Rdr2OodleDecodeOut *)(uintptr_t)out_ptr;
        out->decodedCount = g_mock_oodle_dec_cnt;
        out->compBufUsed = g_mock_oodle_comp_used;
    }
    return g_mock_oodle_ret;
}

static int64_t mock_oodle_decodesome_mt(
    uint64_t decoder, uint64_t out_ptr, uint64_t decBuf, int64_t decBufPos,
    int64_t decBufferSize, int64_t decBufAvail, uint64_t compBuf, int64_t compAvail,
    uint64_t fuzzSafe, uint64_t checkCRC, uint64_t verbosity, uint64_t threadPhase) {
    (void)decoder; (void)decBufferSize; (void)compBuf; (void)compAvail;
    (void)fuzzSafe; (void)checkCRC; (void)verbosity; (void)threadPhase;
    uint8_t *dst = (uint8_t *)(uintptr_t)decBuf + (size_t)decBufPos;
    dst[0] = '2'; dst[1] = 'T'; dst[2] = 'X'; dst[3] = 'G';
    Rdr2OodleDecodeOut *out = (Rdr2OodleDecodeOut *)(uintptr_t)out_ptr;
    out->decodedCount = (int32_t)decBufAvail;
    out->compBufUsed = 33;
    return 1;
}

static void *gate_mt_worker(void *arg) {
    uint64_t id = (uint64_t)(uintptr_t)arg;
    uint8_t local_dst[64];
    memset(local_dst, (int)(0x20 + id), sizeof(local_dst));
    for (int i = 0; i < 16; i++) {
        Rdr2OodleDecodeOut out = {0, 0};
        assert(rdr2_hook_entry_5(1, (uint64_t)(uintptr_t)&out,
                                 (uint64_t)(uintptr_t)local_dst, 0,
                                 262144, (int64_t)sizeof(local_dst),
                                 7, 8, 9, 10, 11, 12) == 1);
        assert(out.decodedCount == (int32_t)sizeof(local_dst));
        assert(out.compBufUsed == 33);
        assert(local_dst[0] == '2' && local_dst[1] == 'T' && local_dst[2] == 'X' && local_dst[3] == 'G');
    }
    return NULL;
}

static uint32_t g_mock_zlib_chunk_sz = 128;
static uint8_t g_mock_zlib_magic[4] = {'C', 'F', 'X', 0x08};
static int32_t mock_zlib_inflate(uint64_t strm_va, uint64_t flush) {
    (void)flush;
    Rdr2ZStreamRaw *zs = (Rdr2ZStreamRaw *)(uintptr_t)strm_va;
    uint8_t *dst = (uint8_t *)(uintptr_t)zs->next_out;
    for (uint32_t i = 0; i < g_mock_zlib_chunk_sz; i++) dst[i] = (uint8_t)(0x30 + (i & 0x1F));
    if (zs->total_out == 0) memcpy(dst, g_mock_zlib_magic, 4);
    zs->next_out += g_mock_zlib_chunk_sz;
    zs->total_out += g_mock_zlib_chunk_sz;
    return 0; /* Z_OK */
}

static void *zlib_mt_worker(void *arg) {
    uint64_t id = (uint64_t)(uintptr_t)arg;
    uint8_t local_dst[64];
    for (int i = 0; i < 16; i++) {
        Rdr2ZStreamRaw zs;
        memset(&zs, 0, sizeof(zs));
        zs.next_out = (uint64_t)(uintptr_t)local_dst;
        zs.avail_out = sizeof(local_dst);
        zs.total_out = 0;
        memset(local_dst, (int)(0x10 + id), sizeof(local_dst));
        assert(rdr2_hook_entry_6((uint64_t)(uintptr_t)&zs, 0ULL) == 0);
        assert(zs.total_out == 64ULL);
    }
    return NULL;
}

int main(void) {
    Rdr2HookState st;
    memset(&st, 0, sizeof(st));
    st.orig_get_text = (uint64_t)(uintptr_t)mock_orig_styled_set_text;
    rdr2_set_state(&st);

    /* 1. Test settings & menu entries via rdr2_translate_and_shape_str (case-insensitive) */
    char buf[256];
    const char *sample_cases[] = {
        "Controls", "Invert Look", "Vibration", "Targeting", "Third Person",
        "First Person", "Display", "Audio", "Camera", "General", "Map",
        "Help", "Progress", "Player", "Story", "Social Club", "Settings",
        "Back", "Select", "Restore All", "Restore Default"
    };
    size_t n_cases = sizeof(sample_cases) / sizeof(sample_cases[0]);
    for (size_t i = 0; i < n_cases; i++) {
        size_t n = rdr2_translate_and_shape_str(sample_cases[i], buf, sizeof(buf));
        assert(n > 0);
        assert(buf[n] == '\0');
        assert(has_pfb_utf8(buf));
    }
    assert(rdr2_translate_and_shape_str("NotInTable", buf, sizeof(buf)) == 0);

    /* 2. Test GFxStyledText::SetText: Mode 1 (Passthrough Test) */
    st.mode = ARABI_MODE_PASSTHROUGH;
    assert(rdr2_hook_entry_0(0x11, (uint64_t)(uintptr_t)"Settings", (uint64_t)-1, 1, 0x55, 0x66) == 1);
    assert(strcmp(g_last_str, "Settings") == 0);
    assert(g_last_len == (uint64_t)-1);
    assert(st.hit_count == 0);

    /* 3. Test Mode 2 (Live Injection) with text_submode=1 (Latin "[AR] <orig>") and explicit len */
    st.mode = ARABI_MODE_LIVE_INJECTION;
    st.text_submode = 1;
    const char *non_nul_slice = "Invert LookXYZ";
    assert(rdr2_hook_entry_0(0x11, (uint64_t)(uintptr_t)non_nul_slice, 11, 1, 0, 0) == 1);
    assert(strcmp(g_last_str, "[AR] Invert Look") == 0);
    assert(g_last_len == strlen("[AR] Invert Look"));
    assert(st.log_count == 1);
    assert(strcmp(st.logs[0].orig, "Invert Look") == 0);

    /* 4. Test HTML tag skip ('<') & [AR] skip (no double prefix, no logging) */
    uint32_t prev_logs = st.log_count;
    const char *html_str = "<font size='18'>Settings</font>";
    assert(rdr2_hook_entry_0(0x11, (uint64_t)(uintptr_t)html_str, (uint64_t)-1, 1, 0, 0) == 1);
    assert(strcmp(g_last_str, html_str) == 0);
    assert(st.log_count == prev_logs);

    assert(rdr2_hook_entry_0(0x11, (uint64_t)(uintptr_t)"[AR] Controls", 13, 1, 0, 0) == 1);
    assert(strcmp(g_last_str, "[AR] Controls") == 0);
    assert(st.log_count == prev_logs);

    /* 5. Test Mode 2 (Live Injection) with text_submode=0 (Arabic shaped + Visual RTL byte-by-byte + updated len) */
    st.mode = ARABI_MODE_LIVE_INJECTION;
    st.text_submode = 0;
    assert(rdr2_hook_entry_0(0x11, (uint64_t)(uintptr_t)"Settings", (uint64_t)-1, 0, 0, 0) == 1);
    assert(has_pfb_utf8(g_last_str));
    assert(g_last_len == strlen(g_last_str));
    /* "الإعدادات" in Visual RTL starts with isolated Teh (U+FE95: EF BA 95) and ends with isolated Alef (U+FE8D: EF BA 8D) */
    assert((uint8_t)g_last_str[0] == 0xEF && (uint8_t)g_last_str[1] == 0xBA && (uint8_t)g_last_str[2] == 0x95);
    assert((uint8_t)g_last_str[g_last_len - 3] == 0xEF && (uint8_t)g_last_str[g_last_len - 2] == 0xBA && (uint8_t)g_last_str[g_last_len - 1] == 0x8D);

    /* 5b. Test CText::Get footer hook (rdr2_hook_entry_1) */
    st.orig_get_text_1 = (uint64_t)(uintptr_t)mock_orig_ctext_get;
    const char *footer_res = (const char *)(uintptr_t)rdr2_hook_entry_1(0x1234, 0, 0, 0, 0, 0);
    assert(footer_res != NULL && has_pfb_utf8(footer_res));

    /* 5c. Test GFile + GFxFileOpener vtable simulation (OpenFileEx at slot 4, GetFileModifyTime at slot 3, Seek32, Read, forwarding) */
    static const uint8_t fake_gfx[16] = {'G', 'F', 'X', 8, 16, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8};
    st.font_gfx_va = (uint64_t)(uintptr_t)fake_gfx;
    st.font_gfx_size = sizeof(fake_gfx);
    memcpy(st.mem_gfile.path, "font_lib_efigs.gfx", 19);
    pic_init_gfile_vtables(&st);
    typedef int64_t (*mtime_fn_t)(void *, const char *);
    typedef void *(*open_fn_t)(void *, const char *, int32_t, int32_t);
    typedef void *(*open_ex_fn_t)(void *, const char *, void *, int32_t, int32_t);
    typedef int32_t (*read_fn_t)(void *, uint8_t *, int32_t);
    typedef int64_t (*tell_fn_t)(void *);
    typedef int32_t (*seek32_fn_t)(void *, int32_t, int32_t);
    typedef int64_t (*rel_fn_t)(void *);
    assert(((mtime_fn_t)(uintptr_t)st.opener_vtable[3])(&st.fake_opener, "font_lib_efigs.gfx") == 0x10001);
    assert(st.mtime_hits == 1 && (st.font_step_mask & RDR2_STEP_MTIME));
    Rdr2MemGFile *gf = (Rdr2MemGFile *)((open_ex_fn_t)(uintptr_t)st.opener_vtable[4])(&st.fake_opener, "font_lib_efigs.gfx", NULL, 0x21, 0x1b6);
    assert(gf == &st.mem_gfile);
    assert(st.font_open_hits == 1);
    assert(((tell_fn_t)(uintptr_t)st.gfile_vtable[5])(gf) == 0);
    assert(((tell_fn_t)(uintptr_t)st.gfile_vtable[7])(gf) == 16);
    uint8_t hdr_rd[4] = {0};
    assert(((read_fn_t)(uintptr_t)st.gfile_vtable[11])(gf, hdr_rd, 4) == 4);
    assert(hdr_rd[0] == 'G' && hdr_rd[1] == 'F' && hdr_rd[2] == 'X' && hdr_rd[3] == 8);
    assert(((tell_fn_t)(uintptr_t)st.gfile_vtable[5])(gf) == 4);
    assert(((seek32_fn_t)(uintptr_t)st.gfile_vtable[15])(gf, 8, 0) == 8);
    assert(((seek32_fn_t)(uintptr_t)st.gfile_vtable[15])(gf, -2, 1) == 6);
    assert(((seek32_fn_t)(uintptr_t)st.gfile_vtable[15])(gf, 8, 0) == 8);
    assert(((read_fn_t)(uintptr_t)st.gfile_vtable[11])(gf, hdr_rd, 4) == 4);
    assert(st.font_read_hits == 2);
    assert(hdr_rd[0] == 1 && hdr_rd[1] == 2 && hdr_rd[2] == 3 && hdr_rd[3] == 4);
    assert((st.font_step_mask & (RDR2_STEP_OPEN_ANY | RDR2_STEP_OPEN_SERVED | RDR2_STEP_TELL | RDR2_STEP_READ | RDR2_STEP_SEEK | RDR2_STEP_LEN)) ==
           (RDR2_STEP_OPEN_ANY | RDR2_STEP_OPEN_SERVED | RDR2_STEP_TELL | RDR2_STEP_READ | RDR2_STEP_SEEK | RDR2_STEP_LEN));
    gf->ref = 0;
    assert(((rel_fn_t)(uintptr_t)st.gfile_vtable[1])(gf) == 0);
    assert(gf->ref == 0x100000 && gf->pos == 0 && st.release_hits == 1 && (st.font_step_mask & RDR2_STEP_RELEASE));
    assert(((rel_fn_t)(uintptr_t)st.gfile_vtable[0])(gf) == 0 && st.release_hits == 2);
    Rdr2MemGFile *gf2 = (Rdr2MemGFile *)((open_fn_t)(uintptr_t)st.opener_vtable[2])(&st.fake_opener, "font_lib_efigs.gfx", 0, 0);
    assert(gf2 == &st.mem_gfiles[1] && st.font_open_hits == 2);
    assert(((open_ex_fn_t)(uintptr_t)st.opener_vtable[4])(&st.fake_opener, "other_movie.gfx", NULL, 0x21, 0x1b6) == NULL);

    /* 5c2. URL-agnostic serving: armed + built URL that does NOT contain the file name (INT<hash>) */
    uint32_t hits_before = st.font_open_hits;
    assert(((open_ex_fn_t)(uintptr_t)st.opener_vtable[4])(&st.fake_opener, "INT1442468227", NULL, 0x21, 0x1b6) == NULL);
    assert(st.font_open_hits == hits_before);
    st.font_armed = 1; st.font_serve_pending = 1;
    assert(((mtime_fn_t)(uintptr_t)st.opener_vtable[3])(&st.fake_opener, "INT1442468227") == 0x10001);
    void *gfa = ((open_ex_fn_t)(uintptr_t)st.opener_vtable[4])(&st.fake_opener, "INT1442468227", NULL, 0x21, 0x1b6);
    assert(gfa != NULL && st.font_open_hits == hits_before + 1 && st.font_serve_pending == 0);
    assert(strcmp(st.last_open_url, "INT1442468227") == 0);
    assert(((open_ex_fn_t)(uintptr_t)st.opener_vtable[4])(&st.fake_opener, "INT999", NULL, 0x21, 0x1b6) == NULL); /* serve-once */
    st.font_armed = 0;

    /* 5c3. Native memory:$ forwarding when orig_opener_va is present */
    uint64_t orig_vt[8] = {0};
    orig_vt[4] = (uint64_t)(uintptr_t)mock_orig_open_ex;
    struct { uint64_t *vt; } mock_orig_opener = { orig_vt };
    st.orig_opener_va = (uint64_t)(uintptr_t)&mock_orig_opener;
    st.font_armed = 1; st.font_serve_pending = 1;
    void *gf_nat = ((open_ex_fn_t)(uintptr_t)st.opener_vtable[4])(&st.fake_opener, "INT99999", NULL, 0x21, 0x1b6);
    assert(gf_nat == g_mock_orig_gfile);
    char expected_mem[128];
    snprintf(expected_mem, sizeof(expected_mem), "memory:$%llx,%u,0:font_lib_efigs.gfx",
             (unsigned long long)st.font_gfx_va, st.font_gfx_size);
    assert(strcmp(g_mock_orig_open_url, expected_mem) == 0);
    st.orig_opener_va = 0;
    st.font_armed = 0;

    /* 5c4. Pass-through capture mode (Mode 0): copy original memory:$ bytes (1000..2500000) & forward original URL untouched */
    uint8_t fake_orig_font[2048];
    for (size_t i = 0; i < sizeof(fake_orig_font); i++) fake_orig_font[i] = (uint8_t)(0xA0 + (i & 0x1F));
    uint8_t cap_buf[4096];
    memset(cap_buf, 0, sizeof(cap_buf));
    st.orig_opener_va = (uint64_t)(uintptr_t)&mock_orig_opener;
    st.mode = ARABI_MODE_PURE_CAPTURE;
    st.capture_mode = 1;
    st.orig_font_captured = 0;
    st.arena_rw_base = (uint64_t)(uintptr_t)cap_buf;
    st.arena_rw_size = sizeof(cap_buf);
    st.orig_font_buf_va = (uint64_t)(uintptr_t)cap_buf;
    st.orig_font_buf_cap = sizeof(cap_buf);
    char orig_mem_url[128];
    snprintf(orig_mem_url, sizeof(orig_mem_url), "memory:$%llx,%zu,0:font_lib_efigs.gfx",
             (unsigned long long)(uintptr_t)fake_orig_font, sizeof(fake_orig_font));
    st.font_armed = 1; st.font_serve_pending = 1;
    g_mock_orig_last_rdi = NULL;
    void *gf_cap = ((open_ex_fn_t)(uintptr_t)st.opener_vtable[4])(&st.fake_opener, orig_mem_url, NULL, 0x21, 0x1b6);
    assert(gf_cap == g_mock_orig_gfile);
    assert(g_mock_orig_last_rdi == (void *)&mock_orig_opener); /* orig_opener in rdi, NOT fake_opener */
    assert(strcmp(g_mock_orig_open_url, orig_mem_url) == 0);
    assert(st.orig_font_captured == 1 && st.orig_font_size == sizeof(fake_orig_font));
    assert(st.orig_font_addr == (uint64_t)(uintptr_t)fake_orig_font);
    assert(memcmp(cap_buf, fake_orig_font, sizeof(fake_orig_font)) == 0);

    /* 5c5. Real RDR2 memory:$1583200000,1487443,0:str:00005(329248).gfx simulation in Mode 0:
     * 64-bit VA parsing, 4 MB arena_rw bounds check, zero text modification, all 16 opener vtable slots safe */
    uint64_t parsed_va = 0;
    uint32_t parsed_sz = 0;
    assert(pic_parse_mem_url("memory:$1583200000,1487443,0:str:00005(329248).gfx", &parsed_va, &parsed_sz) == 1);
    assert(parsed_va == 0x1583200000ULL); /* full 64-bit without 32-bit truncation */
    assert(parsed_sz == 1487443U);

    /* Bounds fail test: 1487443 bytes for font_lib_efigs must be rejected when arena_rw_size is too small */
    st.orig_font_captured = 0;
    st.arena_rw_base = 0x200000000ULL;
    st.arena_rw_size = 4ULL * 1024ULL * 1024ULL;
    st.orig_font_buf_va = st.arena_rw_base + (3ULL * 1024ULL * 1024ULL); /* only 1 MB left (< 1,487,443) */
    st.orig_font_buf_cap = 2U * 1024U * 1024U;
    pic_capture_orig_font(&st, "memory:$1583200000,1487443,0:font_lib_efigs.gfx");
    assert(st.orig_font_captured == 0);
    assert(st.last_hook_stage == ARABI_STAGE_CAPTURE_BOUNDS_FAIL);

    /* Mode 0 must NEVER modify text in SetText or CText::Get */
    uint32_t hits_before_m0 = st.hit_count;
    uint32_t logs_before_m0 = st.log_count;
    assert(rdr2_hook_entry_0(0x11, (uint64_t)(uintptr_t)"Story", (uint64_t)-1, 0, 0, 0) == 1);
    assert(strcmp(g_last_str, "Story") == 0);
    const char *m0_footer = (const char *)(uintptr_t)rdr2_hook_entry_1(0x1234, 0, 0, 0, 0, 0);
    assert(m0_footer != NULL && strcmp(m0_footer, "Back") == 0);
    assert(st.hit_count == hits_before_m0 && st.log_count == logs_before_m0);

    /* All 16 opener_vtable slots including dtors (vt[0]/vt[1]) and vt[6..15] must be non-NULL & safe */
    for (size_t vi = 0; vi < 16; vi++) {
        assert(st.opener_vtable[vi] != 0);
    }
    st.fake_opener.ref = 0;
    assert(((rel_fn_t)(uintptr_t)st.opener_vtable[0])(&st.fake_opener) == 0 && st.fake_opener.ref == 0x100000);
    assert(((rel_fn_t)(uintptr_t)st.opener_vtable[1])(&st.fake_opener) == 0 && st.fake_opener.ref == 0x100000);
    assert(((rel_fn_t)(uintptr_t)st.opener_vtable[15])(&st.fake_opener) == 0);

    st.mode = ARABI_MODE_LIVE_INJECTION;
    st.capture_mode = 0;
    st.arena_rw_base = 0;
    st.arena_rw_size = 0;
    st.orig_opener_va = 0;
    st.font_armed = 0;

    /* 5d. Test direct fiDeviceMemory::Open hook (rdr2_hook_entry_2) with GFX/CFX magic-header smart capture */
    uint8_t *big_cap_buf = (uint8_t *)calloc(1, 2000000);
    uint8_t *cfx_font_buf = (uint8_t *)malloc(1600000);
    assert(big_cap_buf != NULL && cfx_font_buf != NULL);
    for (size_t i = 0; i < 1600000; i++) cfx_font_buf[i] = (uint8_t)(0x20 + (i % 95));

    st.mode = ARABI_MODE_PURE_CAPTURE;
    st.capture_mode = 1;
    st.orig_font_captured = 0;
    st.orig_font_size = 0;
    st.orig_font_addr = 0;
    st.font_hits = 0;
    st.font_create_ok = 0;
    st.arena_rw_base = (uint64_t)(uintptr_t)big_cap_buf;
    st.arena_rw_size = 2000000;
    st.orig_font_buf_va = (uint64_t)(uintptr_t)big_cap_buf;
    st.orig_font_buf_cap = 2000000;
    st.orig_get_text_2 = (uint64_t)(uintptr_t)mock_orig_create_movie;

    /* Non-GFX/CFX memory:$ URL without .gfx must pass through untouched without capturing */
    struct { uint64_t pad0; uint64_t pad1; uint64_t state_bag; } mock_loader = {0, 0, 0};
    g_mock_create_ret = 0xCAFE;
    cfx_font_buf[0] = 'R'; cfx_font_buf[1] = 'A'; cfx_font_buf[2] = 'G'; cfx_font_buf[3] = 'E';
    char non_gfx_url[128];
    snprintf(non_gfx_url, sizeof(non_gfx_url), "memory:$%llx,200000,0:str:00001.bin",
             (unsigned long long)(uintptr_t)cfx_font_buf);
    assert(rdr2_hook_entry_2((uint64_t)(uintptr_t)&mock_loader, (uint64_t)(uintptr_t)non_gfx_url, 1, 0, 0, 0) == 0xCAFE);
    assert(st.orig_font_captured == 0 && st.font_hits == 0);

    /* Small CFX (< 100,000) with .gfx increments font_hits & logs, but is NOT captured */
    cfx_font_buf[0] = 'C'; cfx_font_buf[1] = 'F'; cfx_font_buf[2] = 'X'; cfx_font_buf[3] = 0x0A;
    char small_cfx_url[128];
    snprintf(small_cfx_url, sizeof(small_cfx_url), "memory:$%llx,2048,0:str:small.gfx",
             (unsigned long long)(uintptr_t)cfx_font_buf);
    assert(rdr2_hook_entry_2((uint64_t)(uintptr_t)&mock_loader, (uint64_t)(uintptr_t)small_cfx_url, 1, 0, 0, 0) == 0xCAFE);
    assert(st.orig_font_captured == 0 && st.font_hits == 1 && st.last_hook_stage == ARABI_STAGE_ENTRY2_EXIT);

    /* Real RDR2 CFX font (1,487,443 bytes) without "font_lib_efigs" in URL must be captured! */
    char real_cfx_url[128];
    snprintf(real_cfx_url, sizeof(real_cfx_url), "memory:$%llx,1487443,0:str:00005(329248).gfx",
             (unsigned long long)(uintptr_t)cfx_font_buf);
    assert(rdr2_hook_entry_2((uint64_t)(uintptr_t)&mock_loader, (uint64_t)(uintptr_t)real_cfx_url, 1, 0, 0, 0) == 0xCAFE);
    assert(st.orig_font_captured == 1 && st.orig_font_size == 1487443U);
    assert(st.orig_font_addr == (uint64_t)(uintptr_t)cfx_font_buf);
    assert(memcmp(big_cap_buf, cfx_font_buf, 1487443U) == 0);
    assert(st.font_hits == 2 && st.font_create_ok == 1);
    assert(strstr(st.last_open_url, "[4346580a|1487443]") != NULL);
    assert(strstr(st.last_open_url, "str:00005(329248).gfx") != NULL);

    /* Smaller GFX (150,000 bytes) passing later must NOT overwrite the larger 1,487,443-byte font */
    cfx_font_buf[0] = 'G'; cfx_font_buf[1] = 'F'; cfx_font_buf[2] = 'X'; cfx_font_buf[3] = 0x0A;
    char mid_gfx_url[128];
    snprintf(mid_gfx_url, sizeof(mid_gfx_url), "memory:$%llx,150000,0:str:hud.gfx",
             (unsigned long long)(uintptr_t)cfx_font_buf);
    assert(rdr2_hook_entry_2((uint64_t)(uintptr_t)&mock_loader, (uint64_t)(uintptr_t)mid_gfx_url, 1, 0, 0, 0) == 0xCAFE);
    assert(st.orig_font_captured == 1 && st.orig_font_size == 1487443U && st.font_create_ok == 1);
    assert(st.font_hits == 3);

    /* Larger GFX (1,600,000 bytes) replaces smaller captured file */
    char larger_gfx_url[128];
    snprintf(larger_gfx_url, sizeof(larger_gfx_url), "memory:$%llx,1600000,0:str:bigfont.gfx",
             (unsigned long long)(uintptr_t)cfx_font_buf);
    assert(rdr2_hook_entry_2((uint64_t)(uintptr_t)&mock_loader, (uint64_t)(uintptr_t)larger_gfx_url, 1, 0, 0, 0) == 0xCAFE);
    assert(st.orig_font_captured == 1 && st.orig_font_size == 1600000U && st.font_create_ok == 2);
    assert(st.font_hits == 4);

    /* 5b. ExporterInfo (Tag 1000) universal Scaleform font detector: ignore minimap_v2 (386KB), capture font_lib_efigs */
    {
        Rdr2HookState st2;
        memset(&st2, 0, sizeof(st2));
        st2.mode = ARABI_MODE_PURE_CAPTURE;
        st2.capture_mode = 1;
        st2.arena_rw_base = (uint64_t)(uintptr_t)big_cap_buf;
        st2.arena_rw_size = 2000000;
        st2.orig_font_buf_va = (uint64_t)(uintptr_t)big_cap_buf;
        st2.orig_font_buf_cap = 2000000;
        st2.orig_get_text_2 = (uint64_t)(uintptr_t)mock_orig_create_movie;
        rdr2_set_state(&st2);

        auto void build_mock_gfx(uint8_t *b, uint32_t total_sz, const char *ename);
        void build_mock_gfx(uint8_t *b, uint32_t total_sz, const char *ename) {
            memset(b, 0, total_sz);
            b[0] = 'G'; b[1] = 'F'; b[2] = 'X'; b[3] = 0x08;
            b[4] = (uint8_t)(total_sz & 0xFF);
            b[5] = (uint8_t)((total_sz >> 8) & 0xFF);
            b[6] = (uint8_t)((total_sz >> 16) & 0xFF);
            b[7] = (uint8_t)((total_sz >> 24) & 0xFF);
            /* RECT: nbits=0 -> 1 byte at offset 8 (0x00), then FrameRate/FrameCount (4 bytes) -> Tag at offset 13 */
            uint8_t nlen = (uint8_t)strlen(ename);
            uint32_t tlen = 10U + nlen + 1U;
            uint16_t tc = (uint16_t)((1000U << 6) | (tlen & 0x3FU));
            b[13] = (uint8_t)(tc & 0xFF);
            b[14] = (uint8_t)(tc >> 8);
            b[15] = 0x6F; b[16] = 0x03; /* ver 3.111 */
            b[17] = 0x02; /* flags */
            b[21] = 0x0E; /* format */
            b[23] = 0x00; /* prefix_len = 0 */
            b[24] = nlen; /* name_len */
            memcpy(b + 25, ename, nlen);
        }

        /* minimap_v2 (386,314 bytes) must be logged in logs[] but NOT captured */
        build_mock_gfx(cfx_font_buf, 386314U, "minimap_v2");
        char u1[128];
        snprintf(u1, sizeof(u1), "memory:$%llx,386314,0:str:00001.gfx", (unsigned long long)(uintptr_t)cfx_font_buf);
        assert(rdr2_hook_entry_2((uint64_t)(uintptr_t)&mock_loader, (uint64_t)(uintptr_t)u1, 1, 0, 0, 0) == 0xCAFE);
        assert(st2.orig_font_captured == 0);
        assert(st2.log_count == 1);
        assert(strcmp(st2.logs[0].orig, "minimap_v2|386314|47465808") == 0);

        /* font_lib_efigs (120,000 bytes) with opaque URL must be captured and logged */
        build_mock_gfx(cfx_font_buf, 120000U, "font_lib_efigs");
        char u2[128];
        snprintf(u2, sizeof(u2), "memory:$%llx,120000,0:str:00007.gfx", (unsigned long long)(uintptr_t)cfx_font_buf);
        assert(rdr2_hook_entry_2((uint64_t)(uintptr_t)&mock_loader, (uint64_t)(uintptr_t)u2, 1, 0, 0, 0) == 0xCAFE);
        assert(st2.orig_font_captured == 1 && st2.orig_font_size == 120000U);
        assert(st2.log_count == 2);
        assert(strcmp(st2.logs[1].orig, "font_lib_efigs|120000|47465808") == 0);

        /* minimap_v2 (386,314 bytes) arriving later must NOT overwrite font_lib_efigs */
        build_mock_gfx(cfx_font_buf, 386314U, "minimap_v2");
        assert(rdr2_hook_entry_2((uint64_t)(uintptr_t)&mock_loader, (uint64_t)(uintptr_t)u1, 1, 0, 0, 0) == 0xCAFE);
        assert(st2.orig_font_captured == 1 && st2.orig_font_size == 120000U);

        /* Large non-font GFX (600,000 bytes) arriving later must NOT overwrite named font_lib_efigs */
        build_mock_gfx(cfx_font_buf, 600000U, "pause_menu");
        char u3[128];
        snprintf(u3, sizeof(u3), "memory:$%llx,600000,0:str:00009.gfx", (unsigned long long)(uintptr_t)cfx_font_buf);
        assert(rdr2_hook_entry_2((uint64_t)(uintptr_t)&mock_loader, (uint64_t)(uintptr_t)u3, 1, 0, 0, 0) == 0xCAFE);
        assert(st2.orig_font_captured == 1 && st2.orig_font_size == 120000U);
        assert(st2.log_count == 3);
        assert(strcmp(st2.logs[2].orig, "pause_menu|600000|47465808") == 0);

        rdr2_set_state(&st);
    }

    /* 5f. Pure read-only CreateMovie_LoadState (0x54d7bb0 -> rdr2_hook_entry_3) with real LocationInfo/GString/DataDesc:
     * *(rsi + 0x08) -> (pData & ~3ULL) + 0x0C -> URL; state_bag untouched; captures 1,487,443 bytes */
    {
        Rdr2HookState st3;
        memset(&st3, 0, sizeof(st3));
        st3.mode = ARABI_MODE_PURE_CAPTURE;
        st3.capture_mode = 1;
        st3.arena_rw_base = (uint64_t)(uintptr_t)big_cap_buf;
        st3.arena_rw_size = 2000000;
        st3.orig_font_buf_va = (uint64_t)(uintptr_t)big_cap_buf;
        st3.orig_font_buf_cap = 2000000;
        st3.orig_create_movie = (uint64_t)(uintptr_t)mock_orig_create_movie;
        rdr2_set_state(&st3);

        cfx_font_buf[0] = 'C'; cfx_font_buf[1] = 'F'; cfx_font_buf[2] = 'X'; cfx_font_buf[3] = 0x0A;
        for (size_t i = 4; i < 1487443U; i++) cfx_font_buf[i] = (uint8_t)(i & 0xFF);
        uint8_t desc_buf[256];
        memset(desc_buf, 0, sizeof(desc_buf));
        snprintf((char *)(desc_buf + 0x0C), sizeof(desc_buf) - 0x0C,
                 "memory:$%llx,1487443,0:str:00005(329248).gfx",
                 (unsigned long long)(uintptr_t)cfx_font_buf);
        struct { uint64_t use_flag; uint64_t gstr_pdata; } loc_info = {
            1ULL, ((uint64_t)(uintptr_t)desc_buf) | 1ULL
        };
        struct { uint64_t f0, f1, state_bag; } mock_ldr_ro = {0x1111, 0x2222, 0xDEADBEEF};
        st3.probe_logged = 1U;
        memset(big_cap_buf, 0, 2000000);
        g_mock_create_ret = 0xBEEF;
        assert(rdr2_hook_entry_3((uint64_t)(uintptr_t)&mock_ldr_ro, (uint64_t)(uintptr_t)&loc_info, 0, 0, 0, 0) == 0xBEEF);
        assert(mock_ldr_ro.state_bag == 0xDEADBEEF); /* untouched! */
        assert(st3.orig_font_captured == 1 && st3.orig_font_size == 1487443U);
        assert(memcmp(big_cap_buf, cfx_font_buf, 1487443U) == 0);
        assert(st3.log_count == 1 && strstr(st3.logs[0].orig, "1487443") != NULL);
        assert(strstr(st3.last_open_url, "str:00005(329248).gfx") != NULL);

        rdr2_set_state(&st);
    }

    /* 5g. Real naked-asm sfFileOpener::OpenFile (0x5456ad0 -> rdr2_hook_entry_4) ABI + capture tests */
    {
        Rdr2HookState st4;
        memset(&st4, 0, sizeof(st4));
        st4.mode = ARABI_MODE_PURE_CAPTURE;
        st4.capture_mode = 1;
        st4.arena_rw_base = (uint64_t)(uintptr_t)big_cap_buf;
        st4.arena_rw_size = 2000000;
        st4.orig_font_buf_va = (uint64_t)(uintptr_t)big_cap_buf;
        st4.orig_font_buf_cap = 2000000;
        st4.orig_open_file = (uint64_t)(uintptr_t)mock_orig_vt2_open;
        rdr2_set_state(&st4);

        typedef void *(*of_fn_t)(void *, const char *, int32_t, int32_t);
        of_fn_t entry4 = (of_fn_t)(uintptr_t)rdr2_hook_entry_4;

        /* Non-font .gfx must return GFile* immediately without dereferencing GFile* vtable */
        MockRpfGFile nonfont_gf = { NULL, 0, 100, NULL };
        g_mock_rpf_ret = &nonfont_gf;
        assert(entry4((void *)0x1234, "gamepad_icons.gfx", 0x21, 0x1b6) == &nonfont_gf);
        assert(st4.orig_font_captured == 0);
        assert(st4.log_count == 0);

        /* font_lib_efigs.gfx via actual asm wrapper: captures GFile, restores Seek(orig_pos), logs OF|<size>|<url> */
        st4.probe_logged = 1U;
        memset(big_cap_buf, 0, 2000000);
        cfx_font_buf[0] = 'C'; cfx_font_buf[1] = 'F'; cfx_font_buf[2] = 'X'; cfx_font_buf[3] = 0x0A;
        for (size_t i = 4; i < 1487443U; i++) cfx_font_buf[i] = (uint8_t)(i & 0xFF);
        uint64_t mock_gf_vt[20] = {0};
        mock_gf_vt[5] = (uint64_t)(uintptr_t)mock_rpf_tell;
        mock_gf_vt[7] = (uint64_t)(uintptr_t)mock_rpf_len;
        mock_gf_vt[11] = (uint64_t)(uintptr_t)mock_rpf_read;
        mock_gf_vt[15] = (uint64_t)(uintptr_t)mock_rpf_seek;
        MockRpfGFile rpf_gf = { mock_gf_vt, 128, 1487443, cfx_font_buf };
        g_mock_rpf_ret = &rpf_gf;
        assert(entry4((void *)0x1234, "font_lib_efigs.gfx", 0x21, 0x1b6) == &rpf_gf);
        assert(st4.orig_font_captured == 1 && st4.orig_font_size == 1487443U);
        assert(rpf_gf.pos == 128); /* Seek(orig_pos) restored! */
        assert(memcmp(big_cap_buf, cfx_font_buf, 1487443U) == 0);
        assert(st4.log_count == 1 && strcmp(st4.logs[0].orig, "OF|1487443|font_lib_efigs.gfx") == 0);

        rdr2_set_state(&st);
    }

    /* 5h. One-shot GFxFontLib::AddFontsFrom injection via CreateMovie_LoadState (rdr2_hook_entry_3) */
    {
        uint64_t bag_vt[8] = {0};
        bag_vt[4] = (uint64_t)(uintptr_t)mock_bag_get_state_addref;
        uint64_t *mock_bag_ptr = bag_vt;

        /* Trapped GFxLoadStates at *(loader_impl + 0x10) must NEVER have vt[4] called */
        uint64_t trap_vt[8] = {0};
        trap_vt[4] = (uint64_t)(uintptr_t)g_mock_fontlib_ptr_trapped;
        uint64_t *mock_load_states_ptr = trap_vt;

        /* Real GFxLoader (+0x10 embedded GFxStateBag) & GFxStateBagImpl (+0x10 embedded GFxStateBag) */
        struct { uint64_t pad0; uint64_t pad1; void *bag_vt_ptr; } mock_gfx_loader = {0, 0, bag_vt};
        struct { uint64_t pad0; uint64_t pad1; void *bag_vt_ptr; } mock_state_bag_impl = {0, 0, bag_vt};
        struct { uint64_t pad0; uint64_t pad1; void *bag; void *loader; } mock_ctx = {
            0, 0, &mock_bag_ptr, &mock_gfx_loader
        };
        struct { uint64_t pad0; void *ctx; } mock_mgr = {0, &mock_ctx};
        uint64_t p_mgr_global = (uint64_t)(uintptr_t)&mock_mgr;

        uint64_t font_arr[4] = {0x11110000ULL, 0, 0, 0};
        MockFontLibImpl impl = {font_arr, 1, 4};
        MockFontLib flib = {0, 0, &impl};

        MockBindStates mock_bs = {0, 0, 0, 0x33330000ULL};
        MockMovieDef mock_mdef = {{0}, &mock_bs};

        uint8_t dummy_ar_gfx[64];
        memset(dummy_ar_gfx, 0, sizeof(dummy_ar_gfx));

        Rdr2HookState st5;
        memset(&st5, 0, sizeof(st5));
        st5.mode = ARABI_MODE_PURE_CAPTURE;
        st5.font_gfx_va = (uint64_t)(uintptr_t)dummy_ar_gfx;
        st5.font_gfx_size = 723239U;
        st5.orig_get_text_2 = (uint64_t)(uintptr_t)mock_mem_open_noop;
        st5.orig_create_movie = (uint64_t)(uintptr_t)mock_inject_create_movie;
        st5.fn_add_fonts_from = (uint64_t)(uintptr_t)mock_add_fonts_from;
        st5.p_mgr_global_va = (uint64_t)(uintptr_t)&p_mgr_global;
        rdr2_set_state(&st5);

        uint8_t menu_desc[128];
        memset(menu_desc, 0, sizeof(menu_desc));
        snprintf((char *)(menu_desc + 0x0C), sizeof(menu_desc) - 0x0C, "pause_menu.gfx");
        Rdr2GStringDesc par_null = {0x8000000000000000ULL, 0x1a6, {0}};
        Rdr2LocationInfo caller_loc = {3ULL, (uint64_t)(uintptr_t)menu_desc, (uint64_t)(uintptr_t)&par_null};
        uint64_t mock_ldr[16] = {0};
        mock_ldr[2] = (uint64_t)(uintptr_t)&mock_load_states_ptr; /* +0x10 = trapped GFxLoadStates */
        mock_ldr[13] = (uint64_t)(uintptr_t)&mock_state_bag_impl; /* +0x68 = pStateBagImpl */

        /* Stage 1 (mode == 0): read-only PROBE, never calls CreateMovie_LoadState or AddFontsFrom */
        g_mock_fontlib_ptr = &flib;
        g_mock_addfonts_calls = 0;
        g_mock_inject_inner_calls = 0;
        assert(rdr2_hook_entry_3((uint64_t)(uintptr_t)mock_ldr, (uint64_t)(uintptr_t)&caller_loc, 0x80041ULL, 0, 0, 0) == 0xCAFEBABEULL);
        assert(st5.probe_logged == 1U && st5.load_done == 0U && st5.injected_done == 0U);
        assert(g_mock_inject_inner_calls == 0 && g_mock_addfonts_calls == 0);
        assert(st5.log_count >= 1 && strncmp(st5.logs[0].orig, "PROBE|mgr=", 10) == 0);
        assert(strstr(st5.logs[0].orig, "|cnt=1|loc=") != NULL);

        /* Stage 2 (mode == 3): CreateMovie_LoadState only, saves pending_new_mdef, does NOT touch GFxFontLib */
        st5.mode = ARABI_MODE_FONT_LOAD_ONLY;
        st5.log_count = 0U;
        st5.log_write_idx = 0U;
        g_mock_inject_ret = (uint64_t)(uintptr_t)&mock_mdef;
        g_mock_inject_seen_url[0] = '\0';
        assert(rdr2_hook_entry_3((uint64_t)(uintptr_t)mock_ldr, (uint64_t)(uintptr_t)&caller_loc, 0x80041ULL, 0, 0, 0) == 0xCAFEBABEULL);
        assert(st5.load_done == 1U && st5.injected_done == 0U && st5.in_inject == 0U);
        assert(st5.pending_new_mdef == (uint64_t)(uintptr_t)&mock_mdef);
        assert(g_mock_inject_inner_calls == 1 && g_mock_addfonts_calls == 0);
        assert(impl.count == 1);
        char expect_ld[64];
        snprintf(expect_ld, sizeof(expect_ld), "LOAD_OK|0x%llx", (unsigned long long)(uintptr_t)&mock_mdef);
        assert(st5.log_count >= 1 && strcmp(st5.logs[0].orig, expect_ld) == 0);

        /* Stage 3 (mode == 4): AddFontsFrom(pending_new_mdef) + move to index 0 */
        st5.mode = ARABI_MODE_FONT_INSERT;
        st5.log_count = 0U;
        st5.log_write_idx = 0U;
        assert(rdr2_hook_entry_3((uint64_t)(uintptr_t)mock_ldr, (uint64_t)(uintptr_t)&caller_loc, 0x80041ULL, 0, 0, 0) == 0xCAFEBABEULL);
        assert(st5.injected_done == 1U && st5.in_inject == 0U);
        assert(g_mock_inject_inner_calls == 1 && g_mock_addfonts_calls == 1);
        assert(g_mock_last_add_impl == (uint64_t)(uintptr_t)&impl);
        assert(impl.count == 2);
        assert(font_arr[0] == 0x33330000ULL);
        assert(font_arr[1] == 0x11110000ULL);
        assert(strstr(g_mock_inject_seen_url, ",723239,0:font_lib_efigs_ar.gfx") != NULL);
        assert(st5.font_hits == 0U);
        char expect_ok[64];
        snprintf(expect_ok, sizeof(expect_ok), "AR_INJECT_OK|0x%llx|2", (unsigned long long)(uintptr_t)&mock_mdef);
        int saw_ok = 0;
        for (uint32_t li = 0; li < st5.log_count; li++) {
            if (strcmp(st5.logs[li].orig, expect_ok) == 0) saw_ok = 1;
        }
        assert(saw_ok == 1);

        /* Safety test: mode == 2 with p_mgr_global_va = 0 -> must defer safely without touching loader_impl + 0x68 */
        impl.count = 1;
        font_arr[0] = 0x11110000ULL;
        font_arr[1] = 0ULL;
        st5.mode = ARABI_MODE_LIVE_INJECTION;
        st5.injected_done = 0U;
        st5.p_mgr_global_va = 0ULL;
        assert(rdr2_hook_entry_3((uint64_t)(uintptr_t)mock_ldr, (uint64_t)(uintptr_t)&caller_loc, 0x80041ULL, 0, 0, 0) == 0xCAFEBABEULL);
        assert(st5.injected_done == 0U && impl.count == 1 && font_arr[0] == 0x11110000ULL);
        st5.p_mgr_global_va = (uint64_t)(uintptr_t)&p_mgr_global;

        /* Failure path: CreateMovie returns MovieDef with NULL data_def -> AR_LOAD_FAIL, GFxFontLib untouched */
        impl.count = 1;
        font_arr[0] = 0x11110000ULL;
        font_arr[1] = 0ULL;
        st5.injected_done = 0U;
        st5.log_count = 0U;
        st5.log_write_idx = 0U;
        mock_bs.data_def = 0ULL;
        assert(rdr2_hook_entry_3((uint64_t)(uintptr_t)mock_ldr, (uint64_t)(uintptr_t)&caller_loc, 0x80041ULL, 0, 0, 0) == 0xCAFEBABEULL);
        assert(st5.injected_done == 1U);
        assert(st5.in_inject == 0U);
        assert(g_mock_addfonts_calls == 1);
        assert(impl.count == 1 && font_arr[0] == 0x11110000ULL);
        int saw_fail = 0;
        for (uint32_t li = 0; li < st5.log_count; li++) {
            if (strcmp(st5.logs[li].orig, "AR_LOAD_FAIL") == 0) saw_fail = 1;
        }
        assert(saw_fail == 1);

        g_mock_fontlib_ptr = NULL;
        rdr2_set_state(&st);
    }

    free(cfx_font_buf);
    free(big_cap_buf);

    st.mode = ARABI_MODE_LIVE_INJECTION;
    st.capture_mode = 0;

    /* NULL / len==0 safety */
    assert(rdr2_hook_entry_0(0, 0, 0, 0, 0, 0) == 1);
    assert(rdr2_hook_entry_0(0, (uint64_t)(uintptr_t)"Controls", 0, 0, 0, 0) == 1);

    /* 6. Test 128-entry ring buffer wraparound */
    for (uint32_t i = 0; i < 150; i++) {
        char dyn[32];
        snprintf(dyn, sizeof(dyn), "MENU_%04u", i);
        rdr2_hook_entry_0(0, (uint64_t)(uintptr_t)dyn, (uint64_t)-1, 0, 0, 0);
    }
    assert(st.log_count == RDR2_LOG_CAP);
    assert(st.log_write_idx >= 150);

    /* 7. Universal Decompression Gate v2: 6-slice read-only DecodeSome + reserved 8 text_hits slots (2TXG/GXT2/.locres/GMSG) */
    {
        Rdr2HookState stg;
        memset(&stg, 0, sizeof(stg));
        stg.orig_oodle_decompress = (uint64_t)(uintptr_t)mock_oodle_decode_some;
        rdr2_set_state(&stg);

        uint8_t dst_buf[512];
        /* 7a. 6-slice Shadow-Window Streaming Swap (1,487,443 bytes):
         * First 256 bytes of orig_stream give exact hash 0x53bd9bae9f5dd870;
         * Mock DecodeSome verifies LZ back-reference dictionary in shadow_buf remains 100% original across all 6 slices,
         * while caller receives 723,239 bytes of AR GFX + 764,204 zero-padding! */
        uint8_t *orig_stream = (uint8_t *)malloc(1487443U);
        uint8_t *caller_out  = (uint8_t *)calloc(1, 1487443U);
        uint8_t *shadow_mem  = (uint8_t *)calloc(1, 2U * 1024U * 1024U);
        uint8_t *ar_mem      = (uint8_t *)malloc(723239U);
        assert(orig_stream && caller_out && shadow_mem && ar_mem);

        for (size_t i = 0; i < 1487443U; i++) orig_stream[i] = (uint8_t)(0x11 + (i % 211));
        for (size_t i = 0; i < 723239U; i++) ar_mem[i] = (uint8_t)(0xA0 + (i % 79));
        memcpy(ar_mem, "GFX\x08", 4);

        memcpy(orig_stream, "GFX\x08", 4);
        uint64_t h_orig = 14695981039346656037ULL;
        for (int k = 0; k < 256; k++) { h_orig ^= orig_stream[k]; h_orig *= 1099511628211ULL; }
        for (int b = 0; b < 8; b++) { h_orig ^= ((uint64_t)262144 >> (b * 8)) & 0xFFULL; h_orig *= 1099511628211ULL; }

        /* Non-matching hash with default swap_target_hash (0 -> 0x53bd9bae9f5dd870) must NOT swap */
        stg.font_gfx_va = (uint64_t)(uintptr_t)ar_mem;
        stg.font_gfx_size = 723239U;
        stg.shadow_buf_va = (uint64_t)(uintptr_t)shadow_mem;
        stg.shadow_buf_size = 2U * 1024U * 1024U;
        {
            Rdr2OodleDecodeOut out = {0, 0};
            g_mock_oodle_orig_stream = orig_stream;
            g_mock_oodle_stream_off = 0;
            g_mock_oodle_dec_cnt = 262144;
            g_mock_oodle_ret = 1;
            assert(rdr2_hook_entry_5(0xBADULL, (uint64_t)(uintptr_t)&out, (uint64_t)(uintptr_t)caller_out, 0,
                                     1487443, 262144, 1, 2, 3, 4, 5, 6) == 1);
            assert(stg.swap_decoder == 0ULL && stg.swap_done == 0U && stg.text_hits == 0U);
            assert(memcmp(caller_out, orig_stream, 262144U) == 0);
        }

        /* Test swap_mode = 1 (Identity Swap: shadow_buf -> orig_decBuf, logs ID_SWAP_OK) */
        memset(&stg, 0, sizeof(stg));
        stg.orig_oodle_decompress = (uint64_t)(uintptr_t)mock_oodle_decode_some;
        stg.font_gfx_va = (uint64_t)(uintptr_t)ar_mem;
        stg.font_gfx_size = 723239U;
        stg.shadow_buf_va = (uint64_t)(uintptr_t)shadow_mem;
        stg.shadow_buf_size = 2U * 1024U * 1024U;
        stg.swap_target_hash = h_orig;
        stg.swap_mode = 1U;
        g_mock_oodle_orig_stream = orig_stream;
        g_mock_oodle_stream_off = 0;
        g_mock_oodle_lz_dict_ok = 1;
        memset(caller_out, 0, 1487443U);
        memset(shadow_mem, 0, 2U * 1024U * 1024U);

        static const uint32_t slice_lens[6] = {262144U, 262144U, 262144U, 262144U, 262144U, 176723U};
        uint64_t cum = 0;
        for (int si = 0; si < 6; si++) {
            Rdr2OodleDecodeOut out = {0, 0};
            g_mock_oodle_dec_cnt = (int32_t)slice_lens[si];
            g_mock_oodle_comp_used = 100 + si;
            g_mock_oodle_ret = 1;
            int64_t r = rdr2_hook_entry_5(
                0xDEADBEEF02ULL, (uint64_t)(uintptr_t)&out, (uint64_t)(uintptr_t)(caller_out + cum), 0,
                1487443, (int64_t)slice_lens[si], 0xA7, 0xA8, 0xA9, 0xAA, 0xAB, 0xAC);
            assert(r == 1);
            cum += slice_lens[si];
        }
        g_mock_oodle_orig_stream = NULL;
        assert(cum == 1487443ULL && g_mock_oodle_lz_dict_ok == 1);
        assert(stg.swap_done == 1U && stg.swap_decoder == 0ULL);
        assert(strcmp(stg.logs[RDR2_MAIN_LOG_CAP].orig, "ID_SWAP_OK|tot=1487443|h=53bd9bae9f5dd870") == 0);
        assert(memcmp(caller_out, orig_stream, 1487443U) == 0);
        assert(memcmp(shadow_mem, orig_stream, 1487443U) == 0);

        /* Reset and test swap_mode = 2 (AR GFX Swap: full 6-slice Shadow-Window Streaming Swap) */
        memset(&stg, 0, sizeof(stg));
        stg.orig_oodle_decompress = (uint64_t)(uintptr_t)mock_oodle_decode_some;
        stg.font_gfx_va = (uint64_t)(uintptr_t)ar_mem;
        stg.font_gfx_size = 723239U;
        stg.shadow_buf_va = (uint64_t)(uintptr_t)shadow_mem;
        stg.shadow_buf_size = 2U * 1024U * 1024U;
        stg.swap_target_hash = h_orig;
        stg.swap_mode = 2U;
        g_mock_oodle_orig_stream = orig_stream;
        g_mock_oodle_stream_off = 0;
        g_mock_oodle_lz_dict_ok = 1;
        memset(caller_out, 0, 1487443U);

        cum = 0;
        for (int si = 0; si < 6; si++) {
            Rdr2OodleDecodeOut out = {0, 0};
            g_mock_oodle_dec_cnt = (int32_t)slice_lens[si];
            g_mock_oodle_comp_used = 100 + si;
            g_mock_oodle_ret = 1;
            /* Simulate 0x49e9c30's 256 KB window reset (decBufPos=0 per window, decBuf advances by cum) */
            int64_t r = rdr2_hook_entry_5(
                0xDEADBEEF01ULL, (uint64_t)(uintptr_t)&out, (uint64_t)(uintptr_t)(caller_out + cum), 0,
                1487443, (int64_t)slice_lens[si], 0xA7, 0xA8, 0xA9, 0xAA, 0xAB, 0xAC);
            assert(r == 1);
            assert(out.decodedCount == (int32_t)slice_lens[si]);
            cum += slice_lens[si];
        }
        g_mock_oodle_orig_stream = NULL;
        assert(cum == 1487443ULL);
        assert(g_mock_oodle_lz_dict_ok == 1);
        assert(stg.swap_done == 1U && stg.swap_decoder == 0ULL);
        assert(stg.oodle_hits == 6U && stg.gate_hits == 1U && stg.text_hits == 1U && stg.log_count == 1U);
        assert(strncmp(stg.logs[0].orig, "DEC|magic=47465808|out=262144|bsz=1487443|h=", 44) == 0);
        assert(strcmp(stg.logs[RDR2_MAIN_LOG_CAP].orig, "SWAP_OK|tot=1487443|ar=723239|h=53bd9bae9f5dd870") == 0);
        assert(memcmp(caller_out, ar_mem, 723239U) == 0);
        for (size_t zi = 723239U; zi < 1487443U; zi++) assert(caller_out[zi] == 0);
        assert(memcmp(shadow_mem, orig_stream, 1487443U) == 0);

        free(orig_stream);
        free(caller_out);
        free(shadow_mem);
        free(ar_mem);
        stg.text_hits = 0U;
        stg.font_gfx_va = 0ULL;
        stg.font_gfx_size = 0U;
        stg.shadow_buf_va = 0ULL;
        stg.shadow_buf_size = 0U;

        /* 7b. Saturate main 120 slots with 150 GFX calls, then inject 2TXG/GXT2/.locres/GMSG -> must land in logs[120..123] */
        for (int gi = 0; gi < 150; gi++) {
            Rdr2OodleDecodeOut out = {0, 0};
            memset(g_mock_oodle_fill, (uint8_t)(0x20 + (gi & 0x3F)), 64);
            memcpy(g_mock_oodle_fill, "GFX\x08", 4);
            g_mock_oodle_fill_len = 64;
            g_mock_oodle_dec_cnt = 64;
            g_mock_oodle_ret = 1;
            assert(rdr2_hook_entry_5(1, (uint64_t)(uintptr_t)&out, (uint64_t)(uintptr_t)dst_buf, 0,
                                     4096, 256, 7, 8, 9, 10, 11, 12) == 1);
        }
        assert(stg.log_count == RDR2_MAIN_LOG_CAP);
        assert(stg.text_hits == 0U);

        static const uint8_t text_magics[4][4] = {
            {'2', 'T', 'X', 'G'},
            {'G', 'X', 'T', '2'},
            {0x0E, 0x14, 0x74, 0x75},
            {'G', 'M', 'S', 'G'}
        };
        static const char *text_hex[4] = {"32545847", "47585432", "0e147475", "474d5347"};
        for (int ti = 0; ti < 4; ti++) {
            Rdr2OodleDecodeOut out = {0, 0};
            memset(g_mock_oodle_fill, (uint8_t)(0x50 + ti), 128);
            memcpy(g_mock_oodle_fill, text_magics[ti], 4);
            g_mock_oodle_fill_len = 128;
            g_mock_oodle_dec_cnt = 128;
            g_mock_oodle_ret = 1;
            assert(rdr2_hook_entry_5(1, (uint64_t)(uintptr_t)&out, (uint64_t)(uintptr_t)dst_buf, 0,
                                     128, 256, 7, 8, 9, 10, 11, 12) == 1);
        }
        assert(stg.text_hits == 4U);
        assert(stg.log_count == RDR2_MAIN_LOG_CAP);
        for (uint32_t li = 0; li < RDR2_MAIN_LOG_CAP; li++) {
            assert(strncmp(stg.logs[li].orig, "DEC|magic=47465808|", 19) == 0);
        }
        for (int ti = 0; ti < 4; ti++) {
            char pfx[48];
            snprintf(pfx, sizeof(pfx), "DEC|magic=%s|out=128|bsz=128|h=", text_hex[ti]);
            assert(strncmp(stg.logs[RDR2_MAIN_LOG_CAP + ti].orig, pfx, strlen(pfx)) == 0);
        }

        /* 7c. Multi-threaded lock-free stress test (4 threads x 16 2TXG calls = 64 text_hits, 64 gate_hits) */
        memset(&stg, 0, sizeof(stg));
        stg.orig_oodle_decompress = (uint64_t)(uintptr_t)mock_oodle_decodesome_mt;
        pthread_t th[4];
        for (int ti = 0; ti < 4; ti++) {
            assert(pthread_create(&th[ti], NULL, gate_mt_worker, (void *)(uintptr_t)ti) == 0);
        }
        for (int ti = 0; ti < 4; ti++) {
            pthread_join(th[ti], NULL);
        }
        assert(stg.oodle_hits == 64U);
        assert(stg.gate_hits == 64U);
        assert(stg.text_hits == 64U);
        for (uint32_t li = 0; li < RDR2_TEXT_LOG_SLOTS; li++) {
            assert(strncmp(stg.logs[RDR2_MAIN_LOG_CAP + li].orig, "DEC|magic=32545847|out=64|bsz=262144|h=", 39) == 0);
        }

        /* 8. Universal zlib inflate hook (rdr2_hook_entry_6): tot_before==0 & total_out>=16 + 4-thread concurrency */
        memset(&stg, 0, sizeof(stg));
        stg.orig_zlib_inflate = (uint64_t)(uintptr_t)mock_zlib_inflate;
        g_mock_zlib_chunk_sz = 128;
        memcpy(g_mock_zlib_magic, "RSC8", 4);
        {
            uint8_t zbuf[256];
            Rdr2ZStreamRaw zs;
            memset(&zs, 0, sizeof(zs));
            zs.next_out = (uint64_t)(uintptr_t)zbuf;
            zs.avail_out = sizeof(zbuf);
            zs.total_out = 0;
            assert(rdr2_hook_entry_6((uint64_t)(uintptr_t)&zs, 0ULL) == 0);
            assert(stg.zlib_hits == 1U && stg.zlib_gate_hits == 1U && stg.log_count == 1U);
            assert(strncmp(stg.logs[0].orig, "ZLIB|magic=52534338|sz=128|h=", 29) == 0);

            /* Subsequent chunk (tot_before == 128 != 0) must NOT log */
            assert(rdr2_hook_entry_6((uint64_t)(uintptr_t)&zs, 0ULL) == 0);
            assert(stg.zlib_hits == 2U && stg.zlib_gate_hits == 1U && stg.log_count == 1U);

            /* Small output (< 16 bytes) must NOT log */
            g_mock_zlib_chunk_sz = 8;
            memset(&zs, 0, sizeof(zs));
            zs.next_out = (uint64_t)(uintptr_t)zbuf;
            zs.avail_out = sizeof(zbuf);
            assert(rdr2_hook_entry_6((uint64_t)(uintptr_t)&zs, 0ULL) == 0);
            assert(stg.zlib_hits == 3U && stg.zlib_gate_hits == 1U && stg.log_count == 1U);
        }

        /* 4-thread zlib stress test */
        memset(&stg, 0, sizeof(stg));
        stg.orig_zlib_inflate = (uint64_t)(uintptr_t)mock_zlib_inflate;
        g_mock_zlib_chunk_sz = 64;
        memcpy(g_mock_zlib_magic, "CFX\x08", 4);
        for (int ti = 0; ti < 4; ti++) {
            assert(pthread_create(&th[ti], NULL, zlib_mt_worker, (void *)(uintptr_t)ti) == 0);
        }
        for (int ti = 0; ti < 4; ti++) {
            pthread_join(th[ti], NULL);
        }
        assert(stg.zlib_hits == 64U);
        assert(stg.zlib_gate_hits == 64U);
        assert(stg.log_count == 64U);
        for (uint32_t li = 0; li < 64U; li++) {
            assert(strncmp(stg.logs[li].orig, "ZLIB|magic=43465808|sz=64|h=", 28) == 0);
        }
        rdr2_set_state(&st);
    }

    printf("PASS: test_rdr2_menu_pic (GFxStyledText::SetText, Universal Gate v2 DecodeSome 12-arg + zlib 4-thread, mode 0/1/2/3/4, 128-entry ring)\n");
    return 0;
}
