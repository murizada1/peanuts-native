// GPU writes into guest memory: the record the texture cache's uploads read (gw_*), the GPU-write filters and address indexes, the mapped-range log and the watch scan
#include "vka_tex_int.h"
// GPU writes into guest memory. On the Switch a texture is its storage, so a copy, fill or inline update into that memory (or a shader's store into a storage buffer over it)
// changes what the texture reads from then on, in GPU order. Here a texture is an image of its own, which the CPU uploads from the storage when the replay records its first use
// (or again after a CPU write the dirty tracker saw). A GPU write is not a CPU write: it does not fault, and the CPU sees its bytes only when the submission holding it completes.
// Donkey Kong Bananza streams textures that way (a buffer copy into the pool, then the first draw with the texture, in the same submission): the image got the bytes the storage held
// before the copy (an earlier texture's or zeros; ASTC blocks of another block size or all zero decode to NaN on the Adreno 840, so its lamps, rocks and signs rendered as black
// cores with white bloom), and kept them, since no fault ever came. So each GPU write is kept here, in recording order (seq), with its submission's fence:
//   - an upload reads the storage as the GPU will see it at that point: the copies, fills and inline updates not yet done are applied over a copy of the storage (gw_content);
//   - once a write's fence is done, the images over its range whose upload did not include it (gw_seen) are uploaded again (vka_tex_prepare): writes whose bytes the host cannot
//     know at recording (shader stores, texture → buffer copies), and images first used before the write
// Images whose content is the GPU's (gpu_owned: render targets, copy destinations) keep it, as for CPU writes
gw_t *g_gw; int g_ngw, g_gwcap; uint64_t g_gwseq = 1, g_gw_over, g_gw_late;
static _Atomic uint64_t g_gwseq_atom = 1; _Atomic int g_ngw_atom;   // lock-free mirrors of g_gwseq and g_ngw (updated under g_tmu)
// lock-free 64-KiB chunk bloom filter + 16-entry wide-range table for g_gw (g_gwf) and storage-texel-buffer writes (g_gwtbf)
gw_filt g_gwf, g_gwtbf;
void gwf_add(gw_filt *f, uint64_t lo, uint64_t hi) {   // caller holds g_tmu
    if (hi <= lo) return;
    if (hi - lo <= GW_WIDE_BYTES) {
        uint64_t c0 = lo >> 16, c1 = (hi - 1) >> 16;
        for (uint64_t c = c0; c <= c1; c++) {
            unsigned b = (unsigned)(c & (GW_BM_BITS - 1));
            uint64_t w = atomic_load_explicit(&f->bm[b >> 6], memory_order_relaxed) | (1ull << (b & 63));
            atomic_store_explicit(&f->bm[b >> 6], w, memory_order_release);
        }
    } else {
        int nw = atomic_load_explicit(&f->nwide, memory_order_relaxed);
        for (int i = 0; i < nw; i++) if (f->wlo[i] <= lo && f->whi[i] >= hi) return;
        if (nw < GW_WIDE_MAX) { f->wlo[nw] = lo; f->whi[nw] = hi; atomic_store_explicit(&f->nwide, nw + 1, memory_order_release); }
        else atomic_store_explicit(&f->ovf, 1, memory_order_release);
    }
}
void gwf_clear(gw_filt *f) {   // caller holds g_tmu
    for (int i = 0; i < GW_BM_WORDS; i++) atomic_store_explicit(&f->bm[i], 0, memory_order_relaxed);
    atomic_store_explicit(&f->nwide, 0, memory_order_relaxed);
    atomic_store_explicit(&f->ovf, 0, memory_order_release);
}
static int gwf_may_hit(const gw_filt *f, uint64_t addr, uint64_t n) {
    if (!n || n > GW_WIDE_BYTES || atomic_load_explicit(&f->ovf, memory_order_acquire)) return 1;
    int nw = atomic_load_explicit(&f->nwide, memory_order_acquire);
    uint64_t end = addr + n;
    for (int i = 0; i < nw; i++) if (f->wlo[i] < end && addr < f->whi[i]) return 1;
    uint64_t c0 = addr >> 16, c1 = (end - 1) >> 16;
    for (uint64_t c = c0; c <= c1; c++) {
        unsigned b = (unsigned)(c & (GW_BM_BITS - 1));
        if (atomic_load_explicit(&f->bm[b >> 6], memory_order_acquire) & (1ull << (b & 63))) return 1;
    }
    return 0;
}

// address indexes over g_gw (vka_spanix.h, 4 KiB cells, spans over 256 KiB in the wide list), kept in step with it under g_tmu, so a lookup visits the
// writes near its range instead of every pending one (a game that rewrites its constants with inline updates keeps thousands pending a frame, and each uniform buffer
// read walked them all): every entry (GWIX_ALL); a storage texel buffer's stores (GWIX_TB)
vksx g_gwix[GWIX_N] = {{.shift = 12, .max_cells = 64}, {.shift = 12, .max_cells = 64}};
static uint64_t *g_gwbits[2];   // the candidates of a lookup, and of one made inside its walk (sized with g_gw: gw_grow)
static vksx_cover g_gwcov;   // (vka_tex_gw_overlay)
static int gwix_in(const gw_t *w, int k) { return k == GWIX_ALL || (w->kind == GW_OPAQUE && w->value); }
static void gwix_unindex_from(int from) {   // before the entries from `from` on move or change
    for (int j = from; j < g_ngw; j++) for (int k = 0; k < GWIX_N; k++) if (gwix_in(&g_gw[j], k)) vksx_remove(&g_gwix[k], (uint32_t)j, g_gw[j].lo, g_gw[j].hi);
}
void gwix_index_from(int from) {
    for (int j = from; j < g_ngw; j++) for (int k = 0; k < GWIX_N; k++) if (gwix_in(&g_gw[j], k)) vksx_insert(&g_gwix[k], (uint32_t)j, g_gw[j].lo, g_gw[j].hi);
}
static const uint64_t *gwix_query(int k, int depth, uint64_t a, uint64_t b) { vksx_query(&g_gwix[k], a, b, (uint32_t)g_ngw, g_gwbits[depth]); return g_gwbits[depth]; }
static void gw_grow(void) {
    if (g_ngw < g_gwcap) return;
    g_gwcap = g_gwcap ? 2 * g_gwcap : 256; g_gw = realloc(g_gw, (size_t)g_gwcap * sizeof *g_gw);
    for (int d = 0; d < 2; d++) g_gwbits[d] = realloc(g_gwbits[d], (size_t)(g_gwcap + 63) / 64 * sizeof *g_gwbits[d]);
}

uint64_t g_gw_done;   // (under g_tmu) vka_done() as the last vka_tex_prepare read it for the done writes it dropped (vka_tex_gw_tbuf_pending)
_Atomic int g_gw_tb;   // the entries of g_gw that are a storage texel buffer's stores (GW_OPAQUE with value 1: vka_tex_gw_tbuf), so vka_tex_gw_tbuf_pending need not look when there is none, and answers a lookup of all of memory (0, UINT64_MAX) from the count alone. Changed under g_tmu
static _Atomic uint64_t g_gw_other;   // writes to g_gw that are not inline updates (copies, fills, opaque writes, raw global stores): a shadow of a uniform buffer made before one is stale (vka_ub_defer.h memo)
uint64_t vka_tex_gw_other(void) { return atomic_load_explicit(&g_gw_other, memory_order_relaxed); }
int vka_tex_gw_has(void) { return atomic_load_explicit(&g_ngw_atom, memory_order_acquire) != 0; }
static void gw_add(int kind, uint64_t dst, uint64_t n, uint64_t src, uint32_t value, const void *data) {
    if (kind != GW_UPDATE) atomic_fetch_add_explicit(&g_gw_other, 1, memory_order_relaxed);
    if (!n) return;
    vka_tbuf_wrote(dst, n);   // (images of buffer textures over it are copied again at their next use)
    pthread_mutex_lock(&g_tmu);
    gw_grow();   // (g_gwbits)
    if (kind == GW_OPAQUE)   // the same range again in this submission (a storage buffer bound by draw after draw): one entry, at the newest place
        for (int i = g_ngw - 1; i >= 0 && i >= g_ngw - 16 && !g_gw[i].fence; i--) if (g_gw[i].kind == GW_OPAQUE && g_gw[i].lo == dst && g_gw[i].hi == dst + n) {
            gwix_unindex_from(i);
            gw_t w = g_gw[i]; memmove(&g_gw[i], &g_gw[i + 1], (size_t)(g_ngw - 1 - i) * sizeof *g_gw); w.seq = g_gwseq++; atomic_store_explicit(&g_gwseq_atom, g_gwseq, memory_order_release); if (value && !w.value) { atomic_fetch_add_explicit(&g_gw_tb, 1, memory_order_relaxed); gwf_add(&g_gwtbf, dst, dst + n); } w.value |= value; /* a storage texel buffer's flag stays (vka_tex_gw_tbuf), counted in g_gw_tb */ g_gw[g_ngw - 1] = w;
            gwix_index_from(i); pthread_mutex_unlock(&g_tmu); return; }   // gwix_index_from
    if (kind == GW_UPDATE)   // the same inline update range again in this submission (Splatoon Raiders' 1,550 occlusion queries: 11,010 updates to 7 ranges): overwrite in place
        for (int i = g_ngw - 1; i >= 0 && i >= g_ngw - 16 && !g_gw[i].fence; i--) {
            if (g_gw[i].kind == GW_COPY) break;
            if (g_gw[i].kind == GW_UPDATE && g_gw[i].lo == dst && g_gw[i].hi == dst + n && g_gw[i].data) {
                memcpy(g_gw[i].data, data, (size_t)n);
                gwix_unindex_from(i);
                gw_t w = g_gw[i]; memmove(&g_gw[i], &g_gw[i + 1], (size_t)(g_ngw - 1 - i) * sizeof *g_gw); w.seq = g_gwseq++; atomic_store_explicit(&g_gwseq_atom, g_gwseq, memory_order_release); g_gw[g_ngw - 1] = w;
                gwix_index_from(i);
                pthread_mutex_unlock(&g_tmu); return;
            }
            if (g_gw[i].lo < dst + n && dst < g_gw[i].hi) break;
        }
    uint8_t *cp = NULL; if (kind == GW_UPDATE && (cp = malloc(n))) memcpy(cp, data, n); else if (kind == GW_UPDATE) kind = GW_OPAQUE;
    g_gw[g_ngw++] = (gw_t){dst, dst + n, src, g_gwseq++, 0, (uint32_t)kind, value, cp};
    gwf_add(&g_gwf, dst, dst + n); gwix_index_from(g_ngw - 1);
    if (kind == GW_OPAQUE && value) { gwf_add(&g_gwtbf, dst, dst + n); atomic_fetch_add_explicit(&g_gw_tb, 1, memory_order_relaxed); }   // (g_gw_tb)
    atomic_store_explicit(&g_gwseq_atom, g_gwseq, memory_order_release); atomic_store_explicit(&g_ngw_atom, g_ngw, memory_order_release);
    pthread_mutex_unlock(&g_tmu);
}
void vka_tex_gw_copy(uint64_t src, uint64_t dst, uint64_t n) { gw_add(GW_COPY, dst, n, src, 0, NULL); }
void vka_tex_gw_fill(uint64_t dst, uint64_t n, uint32_t value) { gw_add(GW_FILL, dst, n, 0, value, NULL); }
void vka_tex_gw_update(uint64_t dst, uint64_t n, const void *data) { gw_add(GW_UPDATE, dst, n, 0, 0, data); }
void vka_tex_gw_opaque(uint64_t dst, uint64_t n) { gw_add(GW_OPAQUE, dst, n, 0, 0, NULL); }
// stores through a storage texel buffer (vka_draw.c tbuf_view): an opaque write like any other (the textures over it are uploaded again once it is done),
// with value 1 so that a read-only texel buffer over the range is not read through the CPU's copy while the write is not done (vka_tbuf.h; Final Fantasy Resonance's
// particle instance counts, read from leftover memory in a scene's first frame: a GPU timeout)
void vka_tex_gw_tbuf(uint64_t dst, uint64_t n) { gw_add(GW_OPAQUE, dst, n, 0, 1, NULL); }
int vka_tex_gw_tbuf_pending(uint64_t addr, uint64_t n) {
    int r = 0;
    // (none kept: nothing to look for. Most games never store through a texel buffer, and this is asked for every read-only texel buffer of every draw. The stores
    // are recorded by the thread that asks, so a count read as 0 here is 0)
    int tb = atomic_load_explicit(&g_gw_tb, memory_order_relaxed);
    if (!tb) return 0;
    // All of memory: whether any such store is pending anywhere, answered by the count (every entry left after a prepare has fence 0 or a fence after g_gw_done;
    // a prepare's drop is followed by the next prepare's snapshot). The callers ask this once per stage's bindings and once per draw's images to skip the work
    // below: walking the whole address table and candidates for it was tens of microseconds a draw with thousands of pending writes (Marvel Ultimate Alliance 3:
    // 10 fps on an Adreno 740 where the old newest-first scan stopped at the first entry in 30 fps)
    if (addr == 0 && n == UINT64_MAX) return 1;
    if (!gwf_may_hit(&g_gwtbf, addr, n)) return 0;   // lock-free chunk filter
    pthread_mutex_lock(&g_tmu);
    // The newest completed fence as this submission's prepare read it (g_gw_done), not as it is now: the fence watcher raises it at any moment, and an answer that
    // went from 1 to 0 while a submission was recorded sent a draw to bytes that are uploaded again only at the next prepare (where the write is dropped and the
    // textures over it are re-uploaded). So the answer changes at a prepare, or by a store this thread records
    uint64_t done = g_gw_done;
    const uint64_t *cand = gwix_query(GWIX_TB, 0, addr, addr + n);   // the storage texel buffers' stores alone (gwix)
    for (int i = vksx_prev(cand, g_ngw - 1); i >= 0 && !r; i = vksx_prev(cand, i - 1)) r = vka_tbuf_gw_pending(g_gw[i].lo, g_gw[i].hi, g_gw[i].fence, g_gw[i].kind == GW_OPAQUE && g_gw[i].value, addr, addr + n, done);
    pthread_mutex_unlock(&g_tmu);
    return r;
}
// The newest write's sequence number now, and whether a write recorded after `seq` (not done) overlaps [addr, addr + n): a copy of the range taken at `seq` is still what the
// GPU will read (vka_draw.c tbuf_view's copy kept for the submission)
uint64_t vka_tex_gw_seq(void) { return atomic_load_explicit(&g_gwseq_atom, memory_order_acquire) - 1; }   // lock-free
int vka_tex_gw_since(uint64_t addr, uint64_t n, uint64_t seq) {
    // skip mutex when no write was recorded since seq (or g_gw is empty or chunk filter misses); stop early because g_gw[].seq is strictly increasing
    if (atomic_load_explicit(&g_gwseq_atom, memory_order_acquire) - 1 <= seq || !atomic_load_explicit(&g_ngw_atom, memory_order_acquire) || !gwf_may_hit(&g_gwf, addr, n)) return 0;
    int r = 0;
    pthread_mutex_lock(&g_tmu);
    const uint64_t *cand = gwix_query(GWIX_ALL, 0, addr, addr + n);   // (gwix)
    for (int i = vksx_prev(cand, g_ngw - 1); i >= 0 && !r; i = vksx_prev(cand, i - 1)) {
        if (g_gw[i].seq <= seq) break;
        r = g_gw[i].lo < addr + n && addr < g_gw[i].hi;
    }
    pthread_mutex_unlock(&g_tmu);
    return r;
}

// Stores through raw global memory (an address the shader loaded: dmsh_abi.h DMSH_GMEM_LOG_*) land where only the GPU knows: each draw or dispatch with such stores gets a write
// log of its own, read once its submission is done; its pools (or, in an older ABI's page-hash log, its pages) become writes of unknown bytes, done (the images over them are
// uploaded again). The log's format is the playing library's (vka_gml.h, vka_shader_lib_differs): each buffer holds either, each log is bound at its format's size
struct gml_log g_gml[GML_N]; int g_gml_init; uint64_t g_gml_pages, g_gml_full, g_gml_none;
int vka_tex_gml_take(VkDescriptorBufferInfo *bi) {   // 0 = no log free (the caller binds an unread one)
    unsigned differs = vka_shader_lib_differs(); uint32_t n = vka_gml_bytes(differs);
    pthread_mutex_lock(&g_tmu);
    if (!g_gml_init) { g_gml_init = 1; for (int i = 0; i < GML_N; i++) if (!vka_static(VKA_GML_MAX_BYTES, V.sb_align, &g_gml[i].s)) break; }
    for (int i = 0; i < GML_N; i++) if (!g_gml[i].used && g_gml[i].s.ptr) {
        g_gml[i].used = 1; g_gml[i].fence = 0; g_gml[i].differs = differs; memset(g_gml[i].s.ptr, 0, n);
        *bi = (VkDescriptorBufferInfo){g_gml[i].s.buf, g_gml[i].s.off, n}; pthread_mutex_unlock(&g_tmu); return 1; }
    g_gml_none++; pthread_mutex_unlock(&g_tmu);
    VRED_ONCE("more than %d raw global memory write logs in flight: stores of later draws are not followed into textures", GML_N);
    return 0;
}
int img_by_mem(const void *a, const void *b) { uintptr_t x = (uintptr_t)(*(vka_img *const *)a)->mem, y = (uintptr_t)(*(vka_img *const *)b)->mem; return x < y ? -1 : x > y; }
typedef struct { uint64_t fence, lo[DMSH_GMEM_MAP_ENTRIES], hi[DMSH_GMEM_MAP_ENTRIES], bda[DMSH_GMEM_MAP_ENTRIES]; int nchunks; } gml_ctx;
static void gml_entry(void *arg, int k) {   // the bitmap: table entry k (1 + the chunk's index, as gmem_map numbers them) was written through
    gml_ctx *c = arg;
    if (c->nchunks < 0) c->nchunks = vka_mem_chunks(c->lo, c->hi, c->bda, DMSH_GMEM_MAP_ENTRIES - 1);
    if (k - 1 >= c->nchunks) return;
    uint64_t a = c->lo[k - 1], b = c->hi[k - 1];
    for (int j = g_ngw - 1; j >= 0 && j >= g_ngw - 32; j--) if (g_gw[j].kind == GW_OPAQUE && g_gw[j].lo <= a && g_gw[j].hi >= b) return;
    // deferred uniform updates keep several shadows (vka_ub_defer.h)
    atomic_fetch_add_explicit(&g_gw_other, 1, memory_order_relaxed);
    gw_grow(); g_gw[g_ngw++] = (gw_t){a, b, 0, g_gwseq++, c->fence, GW_OPAQUE, 0, NULL}; g_gml_pages += (b - a) >> 12;
    gwf_add(&g_gwf, a, b); gwix_index_from(g_ngw - 1); atomic_store_explicit(&g_gwseq_atom, g_gwseq, memory_order_release); atomic_store_explicit(&g_ngw_atom, g_ngw, memory_order_release);
}
static void gml_page(void *arg, uint64_t a) {   // the page-hash set of an older ABI: the 4 KiB page at a was written
    gml_ctx *c = arg;
    // deferred uniform updates keep several shadows (vka_ub_defer.h)
    atomic_fetch_add_explicit(&g_gw_other, 1, memory_order_relaxed);
    gw_grow(); g_gw[g_ngw++] = (gw_t){a, a + 4096, 0, g_gwseq++, c->fence, GW_OPAQUE, 0, NULL}; g_gml_pages++;
    gwf_add(&g_gwf, a, a + 4096); gwix_index_from(g_ngw - 1); atomic_store_explicit(&g_gwseq_atom, g_gwseq, memory_order_release); atomic_store_explicit(&g_ngw_atom, g_ngw, memory_order_release);
}
void gml_poll(void) {   // caller holds g_tmu
    uint64_t done = vka_done();
    static gml_ctx c; c.nchunks = -1;   // (the chunks are read once a poll, at the first entry: gmem_map's numbering of this moment)
    for (int i = 0; i < GML_N; i++) {
        if (!g_gml[i].used || !g_gml[i].fence || g_gml[i].fence > done) continue;
        c.fence = g_gml[i].fence;
        int full = vka_gml_walk((const uint32_t *)g_gml[i].s.ptr, g_gml[i].differs, gml_entry, gml_page, &c); g_gml_full += full;
        if (full) VRED_ONCE("a raw global memory write log ran out of slots: some stores are not followed into textures");
        g_gml[i].used = 0;
    }
}
// DM_VK_NANSCAN storage watch: the first 64 bytes of every tracked texture's storage, checked at each submission; a change the dirty tracker did not see (no CPU fault) is logged
// with the compute shaders the submissions since its upload dispatched (a GPU writer)
enum { WD_N = 4096 }; static struct { uint64_t fence, key; } g_wd[WD_N]; static uint64_t g_nwd;
void vka_tex_watch_dispatch(uint64_t key) {
    uint64_t f = vka_fence_last() + 1;
    for (uint64_t i = g_nwd > 64 ? g_nwd - 64 : 0; i < g_nwd; i++) if (g_wd[i % WD_N].fence == f && g_wd[i % WD_N].key == key) return;
    g_wd[g_nwd % WD_N].fence = f; g_wd[g_nwd % WD_N].key = key; g_nwd++;
}
// The GPU's view of the same bytes: copied out of the pool's buffer in this submission, compared with what the CPU reads once it is done
typedef struct { vka_span s; const uint8_t *mem; uint64_t serial; } gv_t;
static void gview_report(void *arg) {
    gv_t *g = arg; char a[40], b[40]; for (int j = 0; j < 16; j++) { snprintf(a + 2 * j, 3, "%02x", g->s.ptr[j]); snprintf(b + 2 * j, 3, "%02x", g->mem[j]); }
    char sd[400]; void vka_mem_describe(uint64_t, char *, size_t); vka_mem_describe((uint64_t)(uintptr_t)g->mem, sd, sizeof sd);
    char mp_[200] = ""; { FILE *f = fopen("/proc/self/maps", "re"); char ln[512]; uintptr_t ad = (uintptr_t)g->mem;
        while (f && fgets(ln, sizeof ln, f)) { unsigned long lo, hi; if (sscanf(ln, "%lx-%lx", &lo, &hi) == 2 && ad >= lo && ad < hi) { ln[strcspn(ln, "\n")] = 0; snprintf(mp_, sizeof mp_, "%.120s", ln); break; } } if (f) fclose(f); }
    VLOG("NaN scan: watch: serial %llu at %p: the GPU reads %s, the CPU reads %s (%s); %s; maps %s", (unsigned long long)g->serial, (const void *)g->mem, a, b, memcmp(g->s.ptr, g->mem, 256) ? "DIFFERENT memory" : "the same", sd, mp_);
}
static void gview(VkCommandBuffer cb, const vka_img *im) {
    static gv_t g[16]; static int n; if (n >= 16 || !cb) return;
    VkBuffer b; VkDeviceSize o; if (!vka_addr((uint64_t)(uintptr_t)im->mem, 256, &b, &o, NULL)) return;
    gv_t *x = &g[n]; if (!vka_static(256, 16, &x->s)) return; n++;
    x->mem = im->mem; x->serial = im->serial;
    vka_barrier(cb); VkBufferCopy c = {o, x->s.off, 256}; vk.vkCmdCopyBuffer(cb, b, x->s.buf, 1, &c); vka_barrier(cb);
    vka_after(vka_fence_last() + 1, gview_report, x);
}
// DM_VK_NANSCAN: placed memory against mprotect, once. Six 4 KB pages of a placed pool: each written by the CPU, some protected read-only and back as the dirty tracker
// does, then copied by the GPU into a buffer; when the submission is done the GPU's bytes are compared with what the CPU reads
static uint8_t *g_pt; static vka_span g_pt_out;
static void ptest_report(void *arg) {
    (void)arg; static const char *what[6] = {"written, untouched", "written, then read-only, then read-write", "written, then read-only (still read-only)", "read-only then read-write, then written",
                                             "written, read-only, read-write, written again", "written, read-only and back 64 times"};
    for (int p = 0; p < 6; p++) { const uint8_t *c = g_pt + 4096 * p, *g = g_pt_out.ptr + 4096 * p; int d = 0; for (int i = 0; i < 4096; i++) d += c[i] != g[i];
        VLOG("NaN scan: placed memory test: page %d (%s): %d of 4096 bytes differ between the CPU (%02x%02x%02x%02x) and the GPU (%02x%02x%02x%02x)", p, what[p], d, c[0], c[1], c[2], c[3], g[0], g[1], g[2], g[3]); }
}
static void ptest(VkCommandBuffer cb) {
    static int done; if (done || !cb) return; done = 1;
    uint8_t *m = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (m == MAP_FAILED) return;
    memset(m, 0x11, 1 << 16);
    gpb_pool_add(m, 1 << 16);
    VkBuffer b; VkDeviceSize o; if (!vka_addr((uint64_t)(uintptr_t)m, 6 * 4096, &b, &o, NULL) || !vka_static(6 * 4096, 16, &g_pt_out)) { VLOG("NaN scan: placed memory test: not placed"); return; }
    g_pt = m; uint8_t *P[6]; for (int i = 0; i < 6; i++) P[i] = m + 4096 * i;
    memset(P[0], 0xa0, 4096);
    memset(P[1], 0xa1, 4096); mprotect(P[1], 4096, PROT_READ); mprotect(P[1], 4096, PROT_READ | PROT_WRITE);
    memset(P[2], 0xa2, 4096); mprotect(P[2], 4096, PROT_READ);
    mprotect(P[3], 4096, PROT_READ); mprotect(P[3], 4096, PROT_READ | PROT_WRITE); memset(P[3], 0xa3, 4096);
    memset(P[4], 0x44, 4096); mprotect(P[4], 4096, PROT_READ); mprotect(P[4], 4096, PROT_READ | PROT_WRITE); memset(P[4], 0xa4, 4096);
    memset(P[5], 0xa5, 4096); for (int k = 0; k < 64; k++) { mprotect(P[5], 4096, PROT_READ); mprotect(P[5], 4096, PROT_READ | PROT_WRITE); }
    vka_barrier(cb); VkBufferCopy c = {o, g_pt_out.off, 6 * 4096}; vk.vkCmdCopyBuffer(cb, b, g_pt_out.buf, 1, &c); vka_barrier(cb);
    vka_after(vka_fence_last() + 1, ptest_report, NULL);
}
void watch_scan(VkCommandBuffer cb) {   // caller holds g_tmu and nvn_pool_use
    ptest(cb);
    static int nlog;
    if (nlog >= 24) return;
    for (int i = 0; i < g_nlive && nlog < 24; i++) {
        vka_img *im = g_live[i];
        if (!im->track || im->gpu_owned || !im->mem || !im->up_fence || img_pool_dead(im)) continue;
        uint64_t h = mem_hash(im->mem, im->L.size < 64 ? im->L.size : 64);
        if (h == im->head) continue;
        im->head = h;
        if (nvn_dirty_since_span(im->span, im->mem, im->L.size, im->stamp)) continue;   // a CPU write the tracker saw
        char keys[300] = ""; size_t o = 0; int nk = 0;
        for (uint64_t j = g_nwd > WD_N ? g_nwd - WD_N : 0; j < g_nwd && nk < 12; j++) if (g_wd[j % WD_N].fence >= im->up_fence) { o += (size_t)snprintf(keys + o, sizeof keys - o, " %016llx@%llu", (unsigned long long)g_wd[j % WD_N].key, (unsigned long long)g_wd[j % WD_N].fence); nk++; }
        nlog++;
        char why[600], mp_[160] = ""; nvn_dirty_debug(im->span, im->mem, im->L.size, im->stamp, why, sizeof why);
        { FILE *f = fopen("/proc/self/maps", "re"); char ln[512]; uintptr_t a = (uintptr_t)im->mem; int nv = 0;
          while (f && fgets(ln, sizeof ln, f)) { nv++; unsigned long lo, hi; if (!mp_[0] && sscanf(ln, "%lx-%lx", &lo, &hi) == 2 && a >= lo && a < hi) { ln[strcspn(ln, "\n")] = 0; snprintf(mp_, sizeof mp_, "%.100s", ln); } }
          if (f) fclose(f); size_t k = strlen(mp_); snprintf(mp_ + k, sizeof mp_ - k, " (%d mappings)", nv); }
        char df[200] = ""; if (im->snap) { size_t n = im->L.size < 256 ? im->L.size : 256, k = 0; while (k < n && im->snap[k] == im->mem[k]) k++; k &= ~(size_t)15;
            size_t o = (size_t)snprintf(df, sizeof df, "first change at +%#zx: ", k); for (size_t j = k; j < k + 16 && j < n; j++) o += (size_t)snprintf(df + o, sizeof df - o, "%02x", im->snap[j]);
            o += (size_t)snprintf(df + o, sizeof df - o, " -> "); for (size_t j = k; j < k + 16 && j < n; j++) o += (size_t)snprintf(df + o, sizeof df - o, "%02x", im->mem[j]);
            memcpy(im->snap, im->mem, n); }
        VLOG("NaN scan: watch: %s; frame %llu", df, (unsigned long long)vka_frame());
        gview(cb, im);
        VLOG("NaN scan: watch: storage of texture serial %llu (%p+%#llx, format %#x %ux%u) changed with no CPU fault; uploaded in submission %llu, now %llu done / %llu recorded; compute since:%s; %s; maps: %s",
             (unsigned long long)im->serial, (const void *)im->mem, (unsigned long long)im->L.size, im->d.format, im->w, im->h, (unsigned long long)im->up_fence, (unsigned long long)vka_done(), (unsigned long long)vka_fence_last(), keys, why, mp_);
    }
}
// a part of a long submission (vka_exec.c chunk) goes to the queue before the submission is committed: the writes recorded so far are on the GPU,
// which may have made them by the time a later part's upload reads the storage, though they have no fence yet (marked queued)
void vka_tex_gw_part(void) {
    pthread_mutex_lock(&g_tmu);
    for (int i = g_ngw - 1; i >= 0 && !g_gw[i].fence && !g_gw[i].queued; i--) g_gw[i].queued = 1;
    pthread_mutex_unlock(&g_tmu);
}
// whether the source [s, s + n) of the pending copy at i may already hold a later write's bytes: a write after it in recording order over its
// source that is on the GPU (queued in a part, or in a submission not known done) may have run, and with it the copy, so the copy cannot be made again from memory
// (it would move bytes twice). LEGO CITY UNDERCOVER's texture heap defragmenter moves a run of textures up in 16 KiB copies, highest first, each one's source the next
// one's destination; a texture made at its new place in a later part of the same submission was uploaded with every copy made twice: its menu boxes were cut short
static int gw_src_overwritten(int i, uint64_t s, uint64_t n, uint64_t done) {
    const uint64_t *cand = gwix_query(GWIX_ALL, 1, s, s + n);   // (gwix; called inside a walk of depth 0)
    for (int j = vksx_next(cand, g_ngw, i + 1); j >= 0; j = vksx_next(cand, g_ngw, j + 1)) {
        const gw_t *x = &g_gw[j];
        if (x->fence ? x->fence <= done : !x->queued) continue;   // done (memory has it, and the copy before it too), or not on the GPU yet (memory has neither)
        if (x->lo < s + n && x->hi > s) return 1;
    }
    return 0;
}
void vka_tex_gw_commit(uint64_t fence) {   // the writes recorded since the last commit belong to this submission
    pthread_mutex_lock(&g_tmu);
    for (int i = g_ngw - 1; i >= 0 && !g_gw[i].fence; i--) g_gw[i].fence = fence;
    for (int i = 0; i < GML_N; i++) if (g_gml[i].used && !g_gml[i].fence) g_gml[i].fence = fence;
    pthread_mutex_unlock(&g_tmu);
}
static void gw_put(const gw_t *w, uint8_t *c, uint64_t a, uint64_t lo, uint64_t hi);
// The storage [mem, mem + n) as the GPU sees it after the writes recorded so far: NULL = memory as it is (no pending write over it), else a malloc'd copy with the pending writes
// applied in order. *seen = the newest write the content includes with every older one (the writes not done and not applied, opaque ones, cap it). Caller holds g_tmu
uint8_t *gw_content(const uint8_t *mem, uint64_t n, uint64_t *seen) {
    uint64_t a = (uint64_t)(uintptr_t)mem, b = a + n, done = vka_done(), cap = g_gwseq - 1; uint8_t *c = NULL;
    const uint64_t *cand = gwix_query(GWIX_ALL, 0, a, b);   // (gwix)
    for (int i = vksx_next(cand, g_ngw, 0); i >= 0; i = vksx_next(cand, g_ngw, i + 1)) {
        gw_t *w = &g_gw[i];
        if (w->fence && w->fence <= done) continue;   // landed: memory has it
        if (w->hi <= a || w->lo >= b) continue;
        if (w->kind == GW_OPAQUE) { if (w->seq - 1 < cap) cap = w->seq - 1; continue; }
        if (!c) { if (!(c = malloc(n))) { cap = 0; break; } dm_guest_read_mapped(c, (uintptr_t)mem, n); }
        uint64_t lo = w->lo > a ? w->lo : a, hi = w->hi < b ? w->hi : b;
        if (w->kind == GW_FILL) { for (uint64_t k = lo; k < hi; k++) { uint32_t v = w->value; c[k - a] = ((const uint8_t *)&v)[(k - w->lo) & 3]; } }
        else if (w->kind == GW_UPDATE) memcpy(c + (lo - a), w->data + (lo - w->lo), hi - lo);
        else {   // a copy: its source as the GPU will read it, which an earlier pending write over the source would change (then the write lands later: re-uploaded)
            const uint64_t *before = gwix_query(GWIX_ALL, 1, w->src + (lo - w->lo), w->src + (hi - w->lo));   // (gwix)
            for (int j = vksx_next(before, i, 0); j >= 0; j = vksx_next(before, i, j + 1)) { const gw_t *x = &g_gw[j]; if ((!x->fence || x->fence > done) && x->lo < w->src + (hi - w->lo) && x->hi > w->src + (lo - w->lo)) { if (w->seq - 1 < cap) cap = w->seq - 1; break; } }
            // its source maybe moved on already by a later write on the GPU: left as memory holds it, and uploaded again once the copy is done
            if (gw_src_overwritten(i, w->src + (lo - w->lo), hi - lo, done)) { if (w->seq - 1 < cap) cap = w->seq - 1; continue; }
            gw_put(w, c, a, lo, hi);   // (the source is a GPU address: a virtual pool's is not readable where it points)
        }
    }
    *seen = cap;
    return c;
}
// apply pending gw_t writes over guest bytes already read into out (or validate readability when out is NULL), with a lock-free fast path when g_ngw == 0 or chunk filter misses.
// Through the index (gwix), newest first: a byte takes the newest pending write over it, so a write skips the bytes newer ones have covered, a write they cover entirely
// does not count whatever its kind, and the walk stops once [addr, addr + n) is covered. The range is unknown (0) when an opaque write, or a copy whose source a pending
// write changes, still shows in it. A game that rewrites one uniform buffer with inline updates draw after draw keeps thousands over its range, and each read of it
// applied them all oldest first
static void gw_put(const gw_t *w, uint8_t *c, uint64_t a, uint64_t lo, uint64_t hi) {   // w's bytes over [lo, hi) into c, which holds [a, ...)
    if (w->kind == GW_COPY) {
        if (!vka_cpu_read_gpu(w->src + (lo - w->lo), hi - lo, c + (lo - a))) dm_guest_read_mapped(c + (lo - a), (uintptr_t)(w->src + (lo - w->lo)), (size_t)(hi - lo));   // resolve virtual pool bytes
    } else if (w->kind == GW_FILL) {
        for (uint64_t k = lo; k < hi; k++) { uint32_t v = w->value; c[k - a] = ((const uint8_t *)&v)[(k - w->lo) & 3]; }
    } else if (w->kind == GW_UPDATE) {
        memcpy(c + (lo - a), w->data + (lo - w->lo), (size_t)(hi - lo));
    }
}
int vka_tex_gw_overlay(uint64_t addr, uint64_t n, void *out) {
    if (!n || !atomic_load_explicit(&g_ngw_atom, memory_order_acquire) || !gwf_may_hit(&g_gwf, addr, n)) return 1;
    pthread_mutex_lock(&g_tmu);
    { extern uint64_t g_ubs_ov_calls, g_ubs_ov_scan; g_ubs_ov_calls++; g_ubs_ov_scan += (uint64_t)g_ngw; }   // DM_VK_UB_STATS (vka_draw.c)
    uint64_t a = addr, b = a + n, done = vka_done(); uint8_t *c = out; int ok = 1;
    const uint64_t *cand = gwix_query(GWIX_ALL, 0, a, b);
    g_gwcov.n = 0;
    for (int i = vksx_prev(cand, g_ngw - 1); i >= 0; i = vksx_prev(cand, i - 1)) {
        const gw_t *w = &g_gw[i];
        if ((w->fence && w->fence <= done) || w->hi <= a || w->lo >= b) continue;
        uint64_t lo = w->lo > a ? w->lo : a, hi = w->hi < b ? w->hi : b;
        if (vksx_covers(&g_gwcov, lo, hi)) continue;   // newer writes hide all of it
        if (w->kind == GW_OPAQUE) { ok = 0; break; }
        if (w->kind == GW_COPY) {
            const uint64_t *before = gwix_query(GWIX_ALL, 1, w->src + (lo - w->lo), w->src + (hi - w->lo));
            for (int j = vksx_next(before, i, 0); j >= 0; j = vksx_next(before, i, j + 1)) {
                const gw_t *x = &g_gw[j];
                if ((!x->fence || x->fence > done) && x->lo < w->src + (hi - w->lo) && x->hi > w->src + (lo - w->lo)) { ok = 0; break; }
            }
            if (!ok || gw_src_overwritten(i, w->src + (lo - w->lo), hi - lo, done)) { ok = 0; break; }   // (gw_src_overwritten)
        }
        if (c) for (uint64_t p = lo, q; vksx_uncovered(&g_gwcov, &p, hi, &q); p = q) gw_put(w, c, a, p, q);
        if (!vksx_cover_add(&g_gwcov, lo, hi)) { ok = 0; break; }   // (out of memory: older writes would overwrite this one's bytes)
        if (vksx_covers(&g_gwcov, a, b)) break;
    }
    pthread_mutex_unlock(&g_tmu);
    return ok;
}

// Guest range [addr, addr + n) as the GPU sees it after the writes recorded so far (for a uniform buffer shadowed in scratch while inline updates are deferred in an open pass):
// 1 = known and written to out (or, when out is NULL, known without reading), 0 = an uncompleted opaque write or a copy from a range with a pending write shows in [addr, addr + n) (newer writes do not cover all its bytes there)
int vka_tex_gw_read(uint64_t addr, uint64_t n, void *out) {
    if (!n) return 1;
    if (out) {
        if (!vka_cpu_read_gpu(addr, n, out)) dm_guest_read_mapped(out, (uintptr_t)addr, (size_t)n);   // resolve virtual pool bytes
    } else if (!vka_cpu_read_gpu(addr, n, NULL) && dm_guest_unmapped((uintptr_t)addr, n)) return 0;
    return vka_tex_gw_overlay(addr, n, out);
}
