// NVN textures as Vulkan images, and the texture / sampler pools as update-after-bind descriptor arrays.
// An image lives in its own device memory, not over the pool: Vulkan's optimal tiling is not the Tegra block-linear layout. A texture the CPU filled (packaged data, WriteTexels,
// a CPU write the dirty tracker saw: gpb_tex_cpu_written) is deswizzled from its pool storage (nvn_tex.c layout, tex/nvn_deswizzle.c) into scratch memory and copied in;
// every other texture starts cleared to zero and is GPU content from then on (render targets, copy destinations), as nvn_mtl.m's private textures are.
// Images are found by the texture's serial (the game copies texture objects by value). A texture over the same storage and shape as a live one shares its image, so a clear through
// one object and a present through another meet. Every image stays in VK_IMAGE_LAYOUT_GENERAL after its first use: no layout tracking until the draw path needs it
// This file is the image cache: images by serial, the live list, making, sharing and evicting images. The cache's other jobs: vka_tex_fmt.c (formats),
// vka_tex_gw.c (GPU writes into guest memory), vka_tex_upload.c (uploads), vka_tex_sync.c (guest storage and images both ways), vka_tex_desc.c (the descriptor
// tables and per-draw lookups); what they share: vka_tex_int.h
#include "vka_tex_int.h"
_Static_assert(VKIF_NVN_TARGET_2D == NVN_TEXTURE_TARGET_2D && VKIF_NVN_FLAGS == (NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE)
               && VKIF_NVN_POOL_CPU_NO_ACCESS == NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS, "vka_imgfam.h's NVN values");

__attribute__((weak)) int dm_codec_is_video_mem(const void *mem, uint64_t size, uint32_t *stride) { (void)mem; (void)size; (void)stride; return 0; }
__attribute__((weak)) uint64_t dm_codec_video_gen(const void *mem) { (void)mem; return 0; }
__attribute__((weak)) uint64_t dm_codec_video_epoch(void) { return 1; }    // (no codec: no video pool, ever)
__attribute__((weak)) uint64_t dm_codec_video_writes(void) { return 0; }
__attribute__((weak)) int dm_movie_playing(void) { return 0; }

uint64_t vka_n_bar;    // full barriers recorded (vka_exec.c replay statistics)
uint64_t vka_n_sbar;   // stage-scoped barriers recorded (vka_exec.c replay statistics)
// DM_VK_XP_TS=mask (experiment, live): a bottom-of-pipe timestamp (Turnip: a wait for idle) at chosen sites, to find which one the Turnip LRZ hang needs
// (peanuts-docs/reference/rendering.md "Turnip hangs in the first 3D frame of a cold run"): 1 after a pass end's barrier, 2 at an upload batch's end, 4 before a depth pass begins,
// 8 after every other full barrier
void vka_xp_ts(VkCommandBuffer cb, int site) {
    static PFN_vkCmdWriteTimestamp wr; static PFN_vkCmdResetQueryPool rs; static VkQueryPool qp; static int ok = -1; static _Atomic uint32_t qi;
    if (!(VKA_ENV("DM_VK_XP_TS", 0) & site) || !cb) return;
    if (ok < 0) {
        ok = 0; wr = (PFN_vkCmdWriteTimestamp)vk.vkGetDeviceProcAddr(V.dev, "vkCmdWriteTimestamp"); rs = (PFN_vkCmdResetQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCmdResetQueryPool");
        PFN_vkCreateQueryPool cr = (PFN_vkCreateQueryPool)vk.vkGetDeviceProcAddr(V.dev, "vkCreateQueryPool");
        VkQueryPoolCreateInfo ci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 4096};
        if (wr && rs && cr && !cr(V.dev, &ci, NULL, &qp)) ok = 1; else VRED("DM_VK_XP_TS: no timestamp query pool");
    }
    if (!ok) return;
    uint32_t q = atomic_fetch_add(&qi, 1) % 4096;
    if (cb == vka_rp_cb()) vka_enc_sync();
    rs(cb, qp, q, 1); wr(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, q);
}
void vka_barrier_at(VkCommandBuffer cb, const char *file, int line) {
    vka_n_bar++;
    { extern uint64_t vka_disp_cleared; VkCommandBuffer p = cb; if (cb && atomic_compare_exchange_strong(&vka_disp_pend, &p, VK_NULL_HANDLE)) vka_disp_cleared++; }   // this barrier also orders the dispatches before it (vka_disp_settle)
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    if (vka_gp_active) vka_gp_mark(cb, file, line);
    vka_xp_ts(cb, 8);
}
// stage-scoped memory barrier (avoids ALL_COMMANDS -> ALL_COMMANDS drain when src/dst are narrower)
// DM_VK_BAR_SCOPED=0 (live): the full barrier instead, at every site (the pass end, clears outside a pass, the dispatch settle, inline uniform copies, transform
// feedback copies), as before #505/#562; the two sites that had no barrier before (the copies' first barrier, transform feedback's) get a full one too
int vka_bar_scoped(void) { return VKA_ENV("DM_VK_BAR_SCOPED", 1) != 0; }
void vka_barrier_stages_at(VkCommandBuffer cb, VkPipelineStageFlags src, VkAccessFlags src_acc, VkPipelineStageFlags dst, VkAccessFlags dst_acc, const char *file, int line) {
    if (!vka_bar_scoped()) { vka_barrier_at(cb, file, line); return; }
    vka_n_sbar++;
    if ((src & VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT) && (src_acc & VK_ACCESS_SHADER_WRITE_BIT) &&
        dst == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT && (dst_acc & (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT)) == (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT)) {
        extern uint64_t vka_disp_cleared; VkCommandBuffer p = cb;
        if (cb && atomic_compare_exchange_strong(&vka_disp_pend, &p, VK_NULL_HANDLE)) vka_disp_cleared++;
    }
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = src_acc, .dstAccessMask = dst_acc};
    vk.vkCmdPipelineBarrier(cb, src, dst, 0, 1, &mb, 0, NULL, 0, NULL);
    if (vka_gp_active) vka_gp_mark(cb, file, line);
    vka_xp_ts(cb, 8);
}

void vka_img_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img,
        .subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

// ---------- Images by serial ----------
vksm g_smap;   // (under g_tmu) texture serial -> image; the entry's im NULL = a texture that has no image (format refused)
vka_img **g_live; int g_nlive, g_livecap; uint64_t g_live_gen;   // g_live_gen: raised when an image joins or leaves g_live (vka_tex_prepare's sorted list)
// Live images (2026-11-10): the list (g_live), each image's place in it and chains by storage address (vka_livemap.h). A new texture looked for an image of its storage and
// shape (vka_tex_get, same_shape) and for a GPU-written image over its storage (gpu_image_over) by walking every live image, and an image that went was looked for in the list
// the same way: Mario Kart World's race starts make 750-1,100 textures in one frame beside 2,600 live images, 2-6 million image reads, in frames where the replay thread
// spent 160-217 ms of its own CPU time (phone, Adreno 840 at a heat-capped 2.2 GHz; the walks' share was not measured: the [longframe] line's "new images" says it now)
#define VKA_LIVE_T vka_img
#include "vka_livemap.h"
static vkl_index g_lvx;   // (under g_tmu)
static void live_add(vka_img *im) { if (vkl_add(&g_live, &g_nlive, &g_livecap, &g_lvx, im)) g_live_gen++; }   // caller holds g_tmu
static void live_del(vka_img *im) { if (vkl_del(g_live, &g_nlive, &g_lvx, im)) g_live_gen++; }                // caller holds g_tmu; nothing when im is not live
static vka_img *live_first(const uint8_t *mem, int *k) { return vkl_first(g_live, g_nlive, &g_lvx, mem, k); }   // the live images whose storage starts at mem: the first, then live_next
static vka_img *live_next(const vka_img *im, const uint8_t *mem, int *k) { return vkl_next(g_live, g_nlive, &g_lvx, im, mem, k); }
static vksm g_cpuw;   // (under g_tmu) serials the CPU wrote before their image existed (a set: vksm with no images)
pthread_mutex_t g_tmu = PTHREAD_MUTEX_INITIALIZER;
// Texture follow (vka_texfollow.h): DM_VK_TEX_FOLLOW, the GPU-written ranges, the GPU-write epoch and the rule's counters. g_tfcpuw: serials g_cpuw holds through the
// follow rule's flush mark (their image follows with the rule's checks: vka_img.tf). All under g_tmu except the mode
vksm g_tfcpuw; vka_gwr g_tfgw; uint64_t g_tf_epoch, g_tf_n[VKA_TF_N];
static _Thread_local int g_tf_first, g_tf_empty, g_tf_rule, g_tf_rkey;   // storage_mode's answer for the texture it decided: tracked by the follow rule's first-use path / its storage all zero then /
                                                                         // tracked by the rule alone (vka_tf_takes: vka_img.tf) / the profile key the rule stood in for is set (vka_img.tf_key)
int nvn_tex_follow(void) { return vka_tf_mode(VKA_ENV("DM_VK_TEX_FOLLOW", 1)); }   // on for every game (0: the old path, the profile keys alone; nvn_texture.c reads it too)
// Mode 0's own paths (a key's or WriteTexels' CPU-write mark, a CPU write over a live image, WriteTexels ending its tracking) take a texture back from the rule: from then on it
// is mode 0's, so the rule decides neither its uploads nor its write-back (vka_tf_wb_tracked). Caller holds g_tmu
void tf_mark_mode0(uint64_t serial) { vksm_del(&g_tfcpuw, serial); }   // a mark in g_cpuw of mode 0's own: no longer the rule's alone
void tf_img_mode0(vka_img *im) { if (im->par) im = im->par; im->tf = 0; }   // tracked through mode 0's path from now on (vka_img.tf_key no longer needed)
void tf_img_untracked(vka_img *im) { im->tf = im->tf_key = 0; }   // no longer tracked, as in mode 0
// highest fence whose recording has begun, under g_tmu. An upload or region copy at prepare can use
// an image without a draw updating last_fence, even when the copy drops its last reference. Neither its image
// nor its views may be destroyed before that command buffer finishes.
uint64_t g_recorded_fence;
static void rb_created_locked(vka_img *im);   // texture readback (vka_readback.inc, included below)
uint64_t g_img_bytes;
// Since start, for the diagnostics (`ctl stats`, the `image cache pressure` line): what the cache made and what it took back. An eviction a scene undoes by asking for the same
// texture again is the cost the whole limit exists to weigh, so both sides are counted
static uint64_t g_img_made_n, g_img_made_b, g_img_evict_n, g_img_evict_b;
static vksoft_set g_soft_hard; static uint64_t g_soft_n, g_soft_bytes, g_soft_made, g_soft_whole;   // (under g_tmu) soft textures ("Soft textures" below): live, the storage bytes left out, made, made whole
static int g_zwant;   // (under g_tmu) img_create_ may make a zero-shared image: vka_tex_get's new image whose content is ST_ZERO ("Zero-shared images" below)
static int g_rswant;   // (under g_tmu) img_create_ makes the image at DM_RES_SCALE times the texture's size (vka_resscale.inc rs_set_locked)

// The images' memory for the stats line: all of it, and the part whose content the GPU wrote (render targets, copy and storage destinations); the rest was filled from the
// texture's storage in guest memory, which stays in its memory pool, so those bytes are held twice
uint64_t vka_tex_mem_nolock(int *n) { if (n) *n = g_nlive; return g_img_bytes + vka_imem_zbytes_nolock(); }   // (zero-shared allocations counted once each)
uint64_t vka_tex_mem(int *n, uint64_t *gpu_written) {
    pthread_mutex_lock(&g_tmu); uint64_t all = g_img_bytes + vka_imem_zbytes(), gw = 0;
    for (int i = 0; i < g_nlive; i++) if (g_live[i]->gpu_owned) gw += g_live[i]->bytes;
    if (n) *n = g_nlive; if (gpu_written) *gpu_written = gw;
    pthread_mutex_unlock(&g_tmu); return all;
}
// The images' bytes by where their content came from, and the part whose memory requirements would let it live on its texture's storage in the pool (the memory type the
// pools use, a size within the storage, the storage's offset aligned as the image needs): what binding images onto pool memory could give back. Only measured: an image over
// its storage would overwrite the guest's block-linear bytes with the driver's layout, so a texture the CPU rewrites in part (streamed mip levels) would re-upload garbage;
// only content no CPU write follows is a candidate (peanuts-docs/reference/rendering.md "Images filled from pool storage hold texture bytes twice on the Vulkan replay")
void vka_tex_alias_stats(char *b, size_t n) {
    uint64_t by[3][2] = {{0}}, gw = 0; int cnt[3] = {0};
    pthread_mutex_lock(&g_tmu);
    for (int i = 0; i < g_nlive; i++) { const vka_img *im = g_live[i]; if (im->gpu_owned) { gw += im->bytes; continue; }
        int m = im->mode < 3 ? im->mode : 0; by[m][0] += im->bytes; cnt[m]++; if (im->pool_fit) by[m][1] += im->bytes; }
    pthread_mutex_unlock(&g_tmu);
    snprintf(b, n, "images not GPU-written: cleared %.0f MB (%d, %.0f MB would fit their storage), filled once %.0f MB (%d, %.0f MB fit), tracked %.0f MB (%d, %.0f MB fit); GPU-written %.0f MB",
             by[0][0] / 1e6, cnt[0], by[0][1] / 1e6, by[1][0] / 1e6, cnt[1], by[1][1] / 1e6, by[2][0] / 1e6, cnt[2], by[2][1] / 1e6, gw / 1e6);
}
// a removed mapping invalidates the memo entries for its serial's bucket.
// Image replacement and retirement still invalidate every bucket, since an image can have several serials.
vksm_epochs g_tmap_gen;
_Atomic uint32_t g_tgen, *g_tver, *g_sver;   // the recording thread's view memo: see unref_locked
_Atomic uint8_t *g_tisbuf;                   // per texture ID: registered as a buffer texture (vka_tex_id_is_buffer)
static void map_put(uint64_t s, vka_img *im) { vksm_put(&g_smap, s, im); }   // (no memory for a new key: the texture has no entry, so its next lookup makes its image again; the old image goes when its refs do)
static void map_del(uint64_t s) {
    vksm_del_scoped(&g_smap, g_tmap_gen, s);
}
static void map_del_im(vka_img *im) { if (im && vksm_del_im(&g_smap, im)) atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release); }
int cpuw_take(uint64_t s, int add) {   // add: insert; else: remove and say whether it was there
    if (add) { vksm_put(&g_cpuw, s, NULL); return 0; }
    return vksm_del(&g_cpuw, s);
}

void img_destroy(void *arg) {
    vka_img *im = arg;
    if (im->par) {   // a level child: its views only (the image and its memory are its parent's)
        for (view_ent *v = im->views, *n; v; v = n) { n = v->next; vk.vkDestroyImageView(V.dev, v->v, NULL); free(v); }
        free(im->snap); free(im->sb_ph); free(im); return; }
    if (im->zold) { img_destroy(im->zold); im->zold = NULL; }   // (the zero-shared image it left: no holder is left either)
    for (view_ent *v = im->views, *n; v; v = n) { n = v->next; vk.vkDestroyImageView(V.dev, v->v, NULL); free(v); }
    if (im->rs) { vks_free(im->rs); vks_va_give(im->va); }   // (its binds dropped or run first)
    if (im->img) vk.vkDestroyImage(V.dev, im->img, NULL);
    vka_imem_free(&im->m);   // after the image: its run or allocation (vka_after: the GPU is done with it)
    free(im->snap); free(im->sb_ph); free(im);
}
inline void im_unhold_locked(vka_img *im) {
    if (!im) return;
    if (im->holds > 0) im->holds--;
    if (!im->holds && im->zold) {
        vka_after(vka_fence_last() + 1, img_destroy, im->zold);
        im->zold = NULL;
    }
}

// The recording thread's memo of texture ID -> view (vka_tex_id_view_rec) and sampler ID -> sampler (vka_samp_id_rec): an entry holds while the ID was not registered
// again (g_tver / g_sver, per ID) and the mapping bucket and image epochs still match (g_tmap_gen / g_tgen).   //
static vka_img *g_big[64]; static int g_nbig;   // large images (DM_VK_BIGIMG_MB), for the storage overlap check (big_note)
static vka_img *g_lrz_prev;   // the depth image of the last pass that had one (vka_lrz_touch), under g_tmu
static vka_img *g_linger[32]; static int g_nlinger;   // GPU-drawn images kept past their last texture object (linger_keep below), under g_tmu
static void linger_prune_locked(void); static void linger_take(vka_img *im);
void unref_locked(vka_img *im) {
    if (--im->refs) return;
    atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release);   // dropping a reference to a live image does not retire its views
    if (g_lrz_prev == im) g_lrz_prev = NULL;   // (vka_lrz_touch)
    if (im->linger) { for (int i = 0; i < g_nlinger; i++) if (g_linger[i] == im) { g_linger[i] = g_linger[--g_nlinger]; break; } im->linger = 0; }   // (an evicted lingering image)
    map_del_im(im);
    relist_forget_locked(im);   // (its pending remakes: vka_relist.h)
    uint64_t f = vto_retire_fence(im->last_fence, g_recorded_fence);   // cover recorded uses not represented by the image's last draw
    if (im->tf_in) { vka_gwr_drop(&g_tfgw, im); im->tf_in = 0; }   // (texture follow: no longer GPU content over its storage)
    if (im->par) {   // a level child: destroyed after its last use, then its reference on the parent let go (the parent's image outlives the child's views' use)
        vka_img *p = im->par;   // image retirement covers the recording submission
        p->nkids--; if (f > p->last_fence) p->last_fence = f;
        vka_after(f, img_destroy, im);
        unref_locked(p); return; }
    if (im->cpu_dirty) redo_forget_locked(im);   // the re-read queue holds images by pointer: this one leaves it before it is freed
    live_del(im);
    // release strictly block-aligned interior pages of a destroyed tracked texture when no other live tracked image covers them,
    // so streaming pool allocators reusing freed texture slots do not fault and trigger fault_run re-uploads on live neighbors.
    if (im->track && !im->pdead && im->mem && !im->vpool && im->L.size >= 4096) {
        size_t blk = nvn_dirty_block_bytes();
        if (!blk) blk = (size_t)getpagesize();
        uintptr_t a = ((uintptr_t)im->mem + blk - 1) & ~(uintptr_t)(blk - 1);
        uintptr_t e = ((uintptr_t)im->mem + im->L.size) & ~(uintptr_t)(blk - 1);
        if (e > a) {
            int overlap = 0;
            for (int i = 0; i < g_nlive; i++) {
                vka_img *o = g_live[i];
                if (!o->track || o->gpu_owned || o->pdead || !o->mem || o->vpool) continue;
                uintptr_t oa = (uintptr_t)o->mem, oe = oa + o->L.size;
                if (oe > a && oa < e) { overlap = 1; break; }
            }
            if (!overlap) nvn_dirty_unprotect_unused((const void *)a, (size_t)(e - a));
        }
    }

    for (int i = 0; i < g_nbig; i++) if (g_big[i] == im) { g_big[i] = g_big[--g_nbig]; break; }
    g_img_bytes -= im->bytes;
    if (im->soft) { g_soft_n--; g_soft_bytes -= im->soft_saved; }
    vka_after(f, img_destroy, im);   // image retirement covers the recording submission (f above)
}
// Whether a texture of another format over an image's memory teaches that image the format (vl_learn). Every image of the first format and size is then made without
// UBWC, not only the ones over that memory. A game that only reuses the memory, and never reads one texture's content through the other, keeps an image each and the
// compression (game.tsv tex_alias_formats separate, DM_VK_ALIAS_LEARN=0): New Super Mario Bros. U Deluxe's 1920x1080 targets cost twice the GPU time without it.
// Views the game asks for in another format (vka_view) are learned as before
static int alias_learn(void) { return VKA_ENV("DM_VK_ALIAS_LEARN", !DM_GAME_TEX_ALIAS_SEPARATE); }
static int same_shape(const vka_img *a, const tex_t *t, const vka_fmt *f, int learn) {   // learn = 0: a diagnostic's question (vka_cap_shared), nothing learned or logged
    if (a->mem != t->mem || a->d.target != t->d.target || a->d.width != t->d.width || a->d.height != t->d.height || a->d.depth != t->d.depth || a->d.levels != t->d.levels || a->d.samples != t->d.samples) return 0;
    if (a->f.vk == f->vk) return 1;
    if (!(a->f.kind <= 2 && f->kind <= 2 && a->f.bpb == f->bpb && !compressed(&a->f) && !compressed(f))) return 0;
    int lv = img_lists(a, f->vk), lw = img_lists(a, f->view);
    if (lv && lw) return 1;
    if (!learn) return 0;
    pthread_mutex_lock(&g_vlmu);   // (under g_tmu: the order vka_view takes them in)
    uint32_t lw_ = a->rsc ? (uint32_t)a->d.width : a->w, lh_ = a->rsc ? (uint32_t)a->d.height : a->h;   // learned by the texture's size, which a scaled image's (DM_RES_SCALE) is not
    int learned = !alias_learn() ? 0 : (!lv && vl_learn(a->f.vk, f->vk, lw_, lh_)) | (!lw && f->view != f->vk && vl_learn(a->f.vk, f->view, lw_, lh_));   // lw_, lh_
    pthread_mutex_unlock(&g_vlmu);
    static struct { VkFormat a, b; } seen[16]; static int ns; int k = 0;   // (under g_tmu)
    while (k < ns && !(seen[k].a == a->f.vk && seen[k].b == f->vk)) k++;
    if (k == ns && ns < 16) { seen[ns].a = a->f.vk; seen[ns++].b = f->vk;
        VLOG("textures of VkFormat %d and %d over the same memory (%ux%u): separate images, the first's format list cannot take the second%s", a->f.vk, f->vk, a->w, a->h,
             learned ? " (learned: images of the first format and this size made from now on, and in the next runs, take it and are shared)" : ""); }
    return 0;
}

// Image families (vka_imgfam.h): DM_VK_IMG_FAMILY=1 (read once, restart; default 1 for every game since the owner decision of 2026-12-07, 0 each image its own memory) records the live descriptions of the family's shape (gpb_tex_init) and binds a
// family's images to one allocation (img_create_). g_ifam: under g_tmu
static vkif_census g_ifam;
static int ifam_on(void) { static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_IMG_FAMILY", 1) != 0; return on; }
static int ifam_shape(const tex_t *t) {
    const nvn_texdesc *d = &t->d;
    if (!t->pool || !vkif_shape(d->target, d->flags, d->depth, d->levels, d->samples, d->stride, t->has_layout, 1, 0xffffffffu, 0)) return 0;   // (the cheap checks first)
    int sp = 0; unsigned fl = 0; if (!nvn_pool_live(t->pool, &fl, &sp)) return 0;
    return vkif_shape(d->target, d->flags, d->depth, d->levels, d->samples, d->stride, t->has_layout, 1, fl, sp);
}

// ---------- Sparse textures: images of their mapped levels ----------
// A sampled texture of a sparse virtual pool holds what the physical pages mapped behind it hold (nvn_vpool.c), and games map only part of it: Mario Kart World's 8192x8192 x 68-layer
// ASTC 8x8 arrays (1.45 GB each, 12 levels) have 25 to 130 MB mapped at the title, its levels from 2048 or 1024 texels down; 45 such textures were 8.8 GB uploaded in one frame
// ("Sparse texture arrays made at their full size" in peanuts-docs/reference/nvn-objects.md). Vulkan's answer, sparse residency, does not fit them on the Adreno 840: its 3 GiB of sparse
// address space is under the 6.8 GB these textures span. So the image holds only the levels where pages are mapped: image level 0 is the texture's finest level with a mapped
// page in any layer (base), the finer ones are left out. A view or a target of a left-out level starts at the image's level 0 (the finest data there is). Sampling with an
// implicit level of detail picks the same texels as with the whole chain (normalized coordinates on an image 2^base times smaller: the level of detail is base lower, which is
// the level the image numbers from 0), except that the levels finer than base read base; an explicit level of detail, a texel fetch with a level or a size query sees the image's
// numbering (open, nvn-objects.md). Each level and layer is uploaded from the page table only when its pages or mappings change, unmapped pages as zero texels; when a finer level
// is mapped the image is made again with it (rebase), and when the finest mapped level becomes two or more levels coarser it is made again without the finer ones, which frees them.
static int sparse_sampled(const tex_t *t, const vka_fmt *f) {   // a sparse pool's texture whose content is its storage (storage_mode ST_SPARSE)
    const nvn_texdesc *d = &t->d;
    return t->mem && t->pool && pool_sparse(t->pool) && d->samples <= 1 && f->kind < 3 && d->target != NVN_TEXTURE_TARGET_BUFFER
        && !(d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_IMAGE));
}
// A sparse pool's SPARSE texture whose content is the GPU's (a render target or shader image: COMPRESSIBLE or IMAGE, which sparse_sampled leaves out): on the Switch only
// its mapped 64 KB pages have memory. Mario Kart World 1.8.0 makes ten of them after its first frames (16384x16384 R8, 8192x8192 RG16 / R16 terrain render targets, kartnative's
// note: 8-26 MB mapped each), 3.4 GB as dense images. A residency image from level 0 (the game renders into it), its tiles bound behind the mapped pages and nothing uploaded (sparse_bind)
static int sparse_gpu(const tex_t *t, const vka_fmt *f) {
    const nvn_texdesc *d = &t->d;
    return t->mem && t->pool && (d->flags & NVN_TEXTURE_FLAGS_SPARSE) && (d->flags & (NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_IMAGE)) && pool_sparse(t->pool) && d->samples <= 1
        && f->kind < 3 && (d->target == NVN_TEXTURE_TARGET_2D || d->target == NVN_TEXTURE_TARGET_2D_ARRAY) && !(d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET));
}
void sub_range(const nvn_texdesc *d, const nvn_texlayout *L, uint32_t lv, uint32_t ly, uint64_t *off, uint64_t *len) {   // level lv of layer ly in the storage
    uint32_t n = d->levels ? d->levels : 1;
    uint64_t o = nvn_tex_level_offset(d, lv), e = lv + 1 < n ? nvn_tex_level_offset(d, lv + 1) : L->layer_size;
    *off = (uint64_t)ly * L->layer_size + o; *len = e > o ? e - o : 0;
}
// The finest level with a mapped page in any layer (the image's base); the coarsest level when nothing is mapped. 3D textures keep every level (their depth halves with the level too).
// *vmin: the finest level from which every level of every layer is wholly mapped (the coarsest when none is), where views start (nvn_mtl.m sparse_view: the translator drops
// TEX's level-of-detail clamp and residency predicate, so a game that clamps its samples to the mapped levels would read the unmapped tiles of a partly mapped level as zeros)
static uint32_t sparse_base(const void *pool, const uint8_t *mem, const nvn_texdesc *d, const nvn_texlayout *L, uint32_t *vmin) {
    uint32_t n = d->levels ? d->levels : 1, layers = L->layers ? L->layers : 1, b = n - 1, r = n;
    if (vmin) *vmin = 0;
    if (d->target == NVN_TEXTURE_TARGET_3D) return 0;
    for (uint32_t lv = 0; lv + 1 < n && b == n - 1; lv++)
        for (uint32_t ly = 0; ly < layers; ly++) { uint64_t o, l; sub_range(d, L, lv, ly, &o, &l); if (l && nvn_sparse_any(pool, (uint64_t)(uintptr_t)mem + o, l)) { b = lv; break; } }
    for (int full = 1; r > b && full; ) {
        for (uint32_t ly = 0; ly < layers && full; ly++) { uint64_t o, l; sub_range(d, L, r - 1, ly, &o, &l); full = !l || nvn_sparse_mapped(pool, (uint64_t)(uintptr_t)mem + o, l); }
        if (full) r--;
    }
    if (vmin) *vmin = r < n ? r : n - 1;
    return b;
}
// A sparse residency image (vka_sparse.c) instead of a dense one: a sampled sparse pool texture, 2D or 2D array, single-sampled, with NVN tiled levels from base on, whose dense
// image from base would take DM_VK_SPARSE_RES res_mb= (default 32) or more; or a GPU-written one (sparse_gpu) from level 0. Smaller ones stay dense (the tiles' bookkeeping and binds cost more than they save)
static int res_candidate(const tex_t *t, const vka_fmt *f, uint32_t base) {
    const nvn_texdesc *d = &t->d; uint32_t tw, th, td;
    if (!vks_on() || !(sparse_sampled(t, f) || (base == 0 && sparse_gpu(t, f))) || (d->target != NVN_TEXTURE_TARGET_2D && d->target != NVN_TEXTURE_TARGET_2D_ARRAY) || d->samples > 1) return 0;
    if (nvn_tex_sparse_tiles(d, &tw, &th, &td) <= (int)base || td != 1) return 0;
    uint64_t lo = nvn_tex_level_offset(d, base), ly = t->L.layer_size > lo ? t->L.layer_size - lo : 0;
    return (double)ly * (t->L.layers ? t->L.layers : 1) >= VKA_ENV_OPT("DM_VK_SPARSE_RES", "res_mb", 32.0) * 1048576.0;
}
static vka_img *img_create_(const tex_t *t, const vka_fmt *f, uint32_t base, int res, int *why, uint64_t *need);
// A sparse texture with no residency image (its format has no sparse residency, or the residency image was refused) is a dense image from base: Mario Kart World's 8192x8192 x68
// terrain arrays are 1.45 GB of ASTC 8x8 and 6.08 GB of BC6H each that way, of which the game maps 3-12%. The Adreno 840 gives sparse residency to no block-compressed format
// (probe 2026-11-03: vkGetPhysicalDeviceSparseImageFormatProperties returns no properties for any BC, ETC2 or ASTC format, with any usage, flags or format list; RGBA8 and
// RGBA16F have 128x128 / 128x64 tiles), and an uncompressed residency image would take 16x (ASTC 8x8 to RGBA8) or 8x (BC6H to RGBA16F) the bytes of each mapped tile and more
// sparse address space than the device has (4 GiB). So a dense image of a sparse texture starts at the finest level from base whose levels take at most DM_VK_SPARSE_RES dense_mb=
// (default 128; NVN storage bytes, which the Vulkan image's size is close to; 0: no cap): its finer levels are left out and sampled from that level, as for the address space (bfloor). A platform limit, logged
static uint64_t dense_bytes(const nvn_texdesc *d, const nvn_texlayout *L, uint32_t b) {
    uint64_t lo = nvn_tex_level_offset(d, b); return (L->layer_size > lo ? L->layer_size - lo : 0) * (L->layers ? L->layers : 1);
}
static uint32_t dense_floor(const nvn_texdesc *d, const nvn_texlayout *L, uint32_t b) {
    double cap = VKA_ENV_OPT("DM_VK_SPARSE_RES", "dense_mb", 128.0) * 1048576.0; uint32_t n = d->levels ? d->levels : 1;
    if (cap <= 0 || d->target == NVN_TEXTURE_TARGET_3D) return b;
    while (b + 1 < n && (double)dense_bytes(d, L, b) > cap) b++;
    return b;
}
// The image of texture t from level base: a sparse residency image when it is one (res_candidate). One that does not fit the sparse address space starts at a coarser level
// (bfloor: its finer levels are left out, sampled from the coarser one; a platform limit, logged), down to where it is no candidate any more, then dense from there
vka_img *img_create(const tex_t *t, const vka_fmt *f, uint32_t base) {
    uint32_t b = base; uint64_t need = 0; int wlast = 0;   // (the address space the last finer level asked for and did not get: once that much is free, a finer start is tried again, sparse_refresh)
    for (; res_candidate(t, f, b); b++) {
        int why = 0; vka_img *im = img_create_(t, f, b, 1, &why, &need); wlast = why;
        if (im) {
            im->bfloor = b > base ? b : 0; im->bneed = need;   // (0: nothing left out; a later rebase may go finer)
            if (b > base) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) { char st[256]; vks_stats(st, sizeof st);
                VRED("sparse texture serial %llu %ux%u layers %u format %#x: levels %u-%u left out, the sparse address space is full (%s)", (unsigned long long)t->serial, t->d.width, t->d.height,
                     im->layers, t->d.format, base, b - 1, st); } }
            return im;
        }
        if (why != 1 || !sparse_sampled(t, f)) { b = base; break; }   // refused for another reason (3: the format has no sparse residency at this shape), or a GPU-written one (drawn into at level 0: no coarser start): dense from base
    }
    uint32_t bd = sparse_sampled(t, f) ? dense_floor(&t->d, &t->L, b) : b;   // (at most DM_VK_SPARSE_RES dense_mb= from there)
    if (bd > b) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16)
        VRED("sparse texture serial %llu %ux%u layers %u format %#x: no residency image; dense from level %u (levels %u-%u left out: %.0f MiB from level %u, %.0f MiB from level %u, DM_VK_SPARSE_RES dense_mb=)",
             (unsigned long long)t->serial, t->d.width, t->d.height, t->L.layers, t->d.format, bd, b, bd - 1, dense_bytes(&t->d, &t->L, b) / 1048576.0, b, dense_bytes(&t->d, &t->L, bd) / 1048576.0, bd); }
    int capped = bd > b; b = bd;
    vka_img *im = img_create_(t, f, b, 0, NULL, NULL);
    // dcap only when residency is not to be tried again (a transient refusal, 2, retries it at the next finer start: sparse_refresh does not clamp it)
    if (im) { im->bfloor = b > base ? b : 0; im->bneed = need; im->dcap = (uint8_t)(capped && wlast != 2); }
    if (im && b > base && !capped) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16)
        VRED("sparse texture serial %llu %ux%u format %#x: dense from level %u (levels %u-%u left out: the sparse address space is full)", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, b, base, b - 1); }
    return im;
}
// res: a sparse residency image; *why (with res, on NULL): 1 = the sparse address space is full, 2 = refused otherwise (a dense one may be made), 3 = the format has no sparse
// residency at this shape (a dense one may be made)
// DM_VK_UBWC_RAWVIEW (default 1, every game; found on Xenoblade Chronicles: Definitive Edition): raw uint views of packed 4-byte formats (class_twin) and uncompressed
// images that hold one (img_create_ rawv). 0: both as before. Read once with the device (restart)
static int rawview_on(void) { return VKA_ENV("DM_VK_UBWC_RAWVIEW", 1); }
static vka_img *img_create_(const tex_t *t, const vka_fmt *f, uint32_t base, int res, int *why, uint64_t *need) {
    const nvn_texdesc *d = &t->d;
    // buffer textures as 2D row-wrapped images (Three Houses' KTGL decal/light lists); general fix, not Peanuts-specific. Threads through this
    // function, upload_rows_tracked/upload_bands_tracked/upload_/tbuf_rows_copy and storage_mode below (all its `tbuf`/TARGET_BUFFER checks are this same feature).
    // A buffer texture (TARGET_BUFFER) is a 2D image of NVN_TBUF_ROW-element rows over its elements: the shape the translator reads every 1D integer fetch in, (x & 0x3FFF, x >> 14)
    // (InstEmitTexture.cs, nvn_mtl.m tbuf_as_2d; KTGL's light and decal lists, Three Houses: 1,052,640 RGBA32F elements, 65 rows). Metal views the pool memory itself; here the
    // rows are copied from the storage as a linear texture's are (tbuf_rows_copy: at first use, then the rows the CPU wrote), the last row ending at the storage's end
    int tbuf = d->target == NVN_TEXTURE_TARGET_BUFFER; uint32_t tbw = 0, tbh = 0, tbrow = 0;
    if (tbuf && !VKA_ENV("DM_VK_TBUF", 1)) { VRED_ONCE("texture buffers are off (DM_VK_TBUF=0; first: serial %llu)", (unsigned long long)t->serial); return NULL; }   // the comparison switch
    if (tbuf && (f->kind >= 3 || compressed(f) || !nvn_tbuf_rows(d->width, f->bpb, 1, &tbw, &tbh, &tbrow) || tbw > V.props.limits.maxImageDimension2D || tbh > V.props.limits.maxImageDimension2D)) {
        VRED_ONCE("buffer texture serial %llu: %u elements of format %#x have no 2D-row image (first case)", (unsigned long long)t->serial, d->width, d->format); return NULL; }
    vka_img *im = calloc(1, sizeof *im);
    im->serial = t->serial; im->mem = t->mem; im->d = *d; im->L = t->L; im->f = *f; im->refs = 1;
    im->last_frame = vka_frame();
    im->last_fence = vka_fence_last();
    int is3d = d->target == NVN_TEXTURE_TARGET_3D, is1d = d->target == NVN_TEXTURE_TARGET_1D || d->target == NVN_TEXTURE_TARGET_1D_ARRAY;
    im->w = tbuf ? tbw : d->width ? d->width : 1; im->h = tbuf ? tbh : is1d ? 1 : d->height ? d->height : 1; im->depth = is3d ? (d->depth ? d->depth : 1) : 1;   // tbuf (see above)
    uint32_t vstride = 0;
    int is_vid = dm_codec_is_video_mem(im->mem, im->L.size, &vstride);
    if (is_vid) {
        im->is_video = 1;
        im->d.flags |= NVN_TEXTURE_FLAGS_LINEAR;
        if (!im->d.stride) im->d.stride = vstride ? vstride : 7680;
        VLOG("video texture serial %llu %ux%u: mem=%p size=%llu is_vid=%d vstride=%u flags=%#x",
             (unsigned long long)im->serial, im->w, im->h, (const void *)im->mem, (unsigned long long)im->L.size, is_vid, im->d.stride, im->d.flags);
    }
    if (t->pool && pool_sparse(t->pool)) im->vpool = t->pool;
    im->pool = t->pool; im->pfin = nvn_pool_fin(); im->pgen = nvn_pool_live(t->pool, NULL, NULL);   // (the count first: a pool event in between is seen at the next check)
    // 1D and 1D-array textures are one-row 2D / 2D-array images, as nvn_mtl.m makes them: the translator declares every such read as a 2D one (no Dim1D in any DKB module),
    // and Vulkan has no 2D view of a 1D image, so a 1D image read as unbound
    im->layers = is3d || tbuf ? 1 : t->L.layers ? t->L.layers : 1; im->levels = tbuf ? 1 : d->levels ? d->levels : 1; im->samples = d->samples > 1 ? (uint32_t)d->samples : 1;   // tbuf (see above)
    if (base >= im->levels || is3d) base = 0;
    im->base = base; im->levels -= base; im->w = im->w >> base ? im->w >> base : 1; im->h = im->h >> base ? im->h >> base : 1;
    im->aspect = aspect_of(f->kind);
    VkFormatFeatureFlags ff = feats(f->vk);
    VkImageUsageFlags u = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (ff & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) u |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if ((ff & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) && !compressed(f)) u |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (ff & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) u |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if ((ff & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && (d->flags & NVN_TEXTURE_FLAGS_IMAGE)) u |= VK_IMAGE_USAGE_STORAGE_BIT;
    // Views in another format: only an 8-bit / BC / ASTC UNORM image as its sRGB twin (NVN sRGB formats are stored as UNORM, and UNORM textures have sRGB views; the
    // only reinterpretation DKB's level makes). A two-entry format list instead of a bare MUTABLE_FORMAT keeps Adreno's UBWC compression on the image; every other image
    // takes views of its own format only
    // DM_VK_UBWC=0: every colour image MUTABLE_FORMAT without a list, as before (any view format; no UBWC on Adreno)
    int ubwc = VKA_ENV("DM_VK_UBWC", 1);   // live: images made from now on
    VkFormat alt = f->kind == 0 && srgb_twin(f->vk) != f->vk ? srgb_twin(f->vk) :
                   f->kind == 0 && raw_unorm_twin(f->vk) != f->vk ? raw_unorm_twin(f->vk) : VK_FORMAT_UNDEFINED;
    im->fl = (vkfl){0};
    if (ubwc && f->kind <= 2) { VkFormat x[VKFL_MAX]; pthread_mutex_lock(&g_vlmu); im->fl.nx = vl_formats(f->vk, im->w, im->h, (d->flags & NVN_TEXTURE_FLAGS_IMAGE) != 0, x, VL_PER_IMAGE); pthread_mutex_unlock(&g_vlmu); for (int k = 0; k < im->fl.nx; k++) im->fl.x[k] = (uint32_t)x[k]; }   // learned view formats
    if (ubwc) im->fl.alt = (uint32_t)alt; else im->fl.any = f->kind <= 2;
    // tbuf (see above). A buffer texture's integer format takes its float twin in the list, a float one its uint twin: the translator declares a fetched texture float
    // when it has no type answer, and KTGL takes the bits back with as_type<int> (nvn_mtl.m tbuf_view_format), so the view of the shader's class (class_twin) is there without waiting for the pair to be learned
    if (tbuf && ubwc && f->kind <= 2) { VkFormat tw = class_twin(f->vk, f->kind ? 0 : 1); if (tw && !vkfl_has(&im->fl, (uint32_t)f->vk, (uint32_t)tw) && im->fl.nx < VKFL_MAX) im->fl.x[im->fl.nx++] = (uint32_t)tw; }
    uint32_t fls[2 + VKFL_MAX]; int nfl = ubwc ? vkfl_entries(&im->fl, (uint32_t)f->vk, fls) : 0;   // (own format first, no UNDEFINED entry)
    // a list with a view of another texel layout than the image's own (not its sRGB / raw UNORM twin: A2B10G10R10 with R32_UINT, a shader reading the raw bits)
    // is made uncompressed (VK_EXT_image_compression_control, below): Turnip on a7xx keeps UBWC whatever the view formats (ubwc_all_formats_compatible) and the R32_UINT
    // view read compressed blocks (Xenoblade Chronicles: Definitive Edition's Colony 9 roads, AYN Thor, Turnip v27; TU_DEBUG=noubwc drew them right). The learned
    // reinterpretations were meant to go without UBWC (DM_VK_VIEW_LEARN). On for every game; DM_VK_UBWC_RAWVIEW=0: compressed as the driver decides, as before
    int rawv = 0;
    if (nfl > 1 && f->kind <= 2 && rawview_on())
        for (int k = 0; k < nfl; k++) { VkFormat x = (VkFormat)fls[k]; if (x != f->vk && x != srgb_twin(f->vk) && x != raw_unorm_twin(f->vk) && srgb_twin(x) != f->vk) rawv = 1; }
    if (rawv && V.comp_ctl) {   // (the GPU cost to compare with DM_VK_UBWC_RAWVIEW=0: how many images go without UBWC, the first ones and then at each power of two)
        static _Atomic unsigned n_unc; unsigned c = atomic_fetch_add(&n_unc, 1) + 1;
        if (c <= 8 || !(c & (c - 1))) VLOG("UBWC_RAWVIEW: a %ux%u image of format %d made uncompressed (its view list holds another texel layout); %u so far", im->w, im->h, (int)f->vk, c);
    }
    VkImageCompressionControlEXT icc = {VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT, .flags = VK_IMAGE_COMPRESSION_DISABLED_EXT};
    VkImageFormatListCreateInfo fli = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, .pNext = rawv && V.comp_ctl ? &icc : NULL, .viewFormatCount = (uint32_t)nfl, .pViewFormats = (const VkFormat *)fls};
    VkImageCreateFlags fl = nfl || im->fl.any ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
    // A texture with image intent whose own format has no storage use (RGB9E5, R11G11B10 on some drivers) but a listed view format has (R32_UINT): storage use through
    // that view (EXTENDED_USAGE); views in formats without it leave storage out (vka_view)
    if (!(u & VK_IMAGE_USAGE_STORAGE_BIT) && (d->flags & NVN_TEXTURE_FLAGS_IMAGE) && ubwc && f->kind <= 2)
        for (int k = 0; k < im->fl.nx; k++) if (feats((VkFormat)im->fl.x[k]) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) { u |= VK_IMAGE_USAGE_STORAGE_BIT; fl |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT; break; }
    if (!res && !is3d && !is1d && im->w == im->h && im->layers >= 6 && im->layers % 6 == 0 && im->samples == 1) fl |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    uint32_t rtw = 0, rth = 0, rtd = 0; int ntl = res ? nvn_tex_sparse_tiles(d, &rtw, &rth, &rtd) : 0;
    if (res) {   // the format takes sparse residency at this shape, with the usage it would have (storage use dropped: sampled sparse textures have none)
        VkImageFormatProperties sp = {0}; uint32_t nsp = 0;
        VkImageCreateFlags sfl = fl | VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT;
        int gpu = !sparse_sampled(t, f);   // (sparse_gpu: drawn into, so its attachment and storage use stay, or no residency image)
        if (!gpu) u &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT;
        VkResult r1 = vk.vkGetPhysicalDeviceImageFormatProperties(V.pd, f->vk, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, u, sfl, &sp), r2 = r1;
        if (r1 && !gpu) { u &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT; r2 = vk.vkGetPhysicalDeviceImageFormatProperties(V.pd, f->vk, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, u, sfl, &sp); }
        if (!r2 && sp.maxArrayLayers >= im->layers && sp.maxMipLevels >= im->levels)
            vk.vkGetPhysicalDeviceSparseImageFormatProperties(V.pd, f->vk, VK_IMAGE_TYPE_2D, VK_SAMPLE_COUNT_1_BIT, u, VK_IMAGE_TILING_OPTIMAL, &nsp, NULL);
        if (!nsp || ntl <= (int)base) {   // logged once per VkFormat (up to 8 formats), with what refused it
            static _Atomic int seen[8]; int k = 0; for (; k < 8; k++) { int e = 0; if (atomic_compare_exchange_strong(&seen[k], &e, (int)f->vk) || e == (int)f->vk) break; }
            static _Atomic int logged[8]; if (k < 8 && !atomic_exchange(&logged[k], 1))
                VRED("VkFormat %d (serial %llu): no sparse residency at %ux%u x%u levels %u: format query %d/%d (layers %u levels %u), %u sparse format properties, usage %#x, flags %#x%s, NVN tiled levels %d from %u: dense images instead",
                     f->vk, (unsigned long long)t->serial, im->w, im->h, im->layers, im->levels, r1, r2, sp.maxArrayLayers, sp.maxMipLevels, nsp, u, sfl, nfl ? " (format list)" : "", ntl, base);
            *why = 3; free(im); return NULL; }
        fl = sfl;
    }
    // A 3D texture is drawn into slice by slice (NVN render target views of its slices, or all of them layered): 2D / 2D-array views of slices need this (Vulkan 1.1 maintenance1).
    // also for a sampled or shader-image 3D texture, not only a render target: NVN's own TextureView of a 3D texture may itself override its target to 2D or
    // 2D_ARRAY, naming one or more depth slices (view_of below), as a compute pass reading or writing a volume one slice at a time does (an 8x8x8 3D texture read through
    // such a view: without this bit its 2D view was refused outright, "no view of shape 0x1", and it read as unbound)
    if (is3d && (u & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT))) fl |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    // Zero-shared images (below): a large GPU-content image the caller makes (g_zwant: vka_tex_get, its content ST_ZERO) is made to alias the zeroed memory of its create info
    int zs = g_zwant && VKA_ENV("DM_VK_ZSHARE", 1) && vkz_candidate(t->L.size, (uint64_t)(4.0 * 1048576.0),
                                                                    vkz_max(f->kind >= 3, V.driver_id == VK_DRIVER_ID_MESA_TURNIP, (int64_t)VKA_ENVF("DM_VK_ZSHARE_MAX_MB", -1.0)), res, im->samples, is3d, compressed(f),
                                                                    (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_DISPLAY)) != 0);
    if (zs) fl |= VK_IMAGE_CREATE_ALIAS_BIT;
    if (g_rswant) { im->w = vkrs_dim(im->w, vka_rs_q); im->h = vkrs_dim(im->h, vka_rs_q); im->rsc = 1; zs = 0; fl &= ~(VkImageCreateFlags)VK_IMAGE_CREATE_ALIAS_BIT; }   // a scaled render target (vka_resscale.inc): its format list above is the texture's own size's, so it shares as before
    VkImageType it = is3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    // Image families (vka_imgfam.h, DM_VK_IMG_FAMILY): an image of the shape whose (pool, offset, format) holds live descriptions of other sizes may be bound to the family's
    // allocation (below). Colour formats only, and only where VK_EXT_image_compression_control is on: such an image is made uncompressed, so its aliases of other sizes read
    // and write the same plain bytes. A compressed alias would read the metadata (Adreno's UBWC flags) another size left at those bytes, and re-initializing an alias when
    // another one wrote last would need every use of every image followed; without the extension each image keeps memory of its own, as before
    uint32_t flw = 0, flh = 0;
    int fcand = !zs && !res && !g_rswant && !tbuf && !is_vid && f->kind <= 2 && V.comp_ctl && ifam_on() && g_ifam.n && im->levels == 1 && im->layers == 1 && im->samples == 1 && !base && ifam_shape(t)
                && vkif_family(&g_ifam, (uint64_t)(uintptr_t)t->pool, t->off, d->format, im->w, im->h, &flw, &flh);
    VkImageCompressionControlEXT ficc = {VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT, .flags = VK_IMAGE_COMPRESSION_DISABLED_EXT};
    if (fcand && !(rawv && V.comp_ctl)) fli.pNext = &ficc;   // (a raw-view image is uncompressed already: icc)
    VkImageFormatProperties ip;
    for (int k = 0; k < 3 && vk.vkGetPhysicalDeviceImageFormatProperties(V.pd, f->vk, it, VK_IMAGE_TILING_OPTIMAL, u, fl, &ip); k++)
        u &= k == 0 ? ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT : ~(VkImageUsageFlags)(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    im->usage = u; im->cflags = fl; im->nvf = (uint32_t)nfl; memcpy(im->vf, fls, sizeof im->vf);   // (fls: 2 + VKFL_MAX entries, as vf)
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = nfl ? &fli : fcand ? (const void *)&ficc : NULL, .flags = fl, .imageType = it, .format = f->vk, .extent = {im->w, im->h, im->depth}, .mipLevels = im->levels,
        .arrayLayers = im->layers, .samples = (VkSampleCountFlagBits)im->samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = u, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkResult r = vk.vkCreateImage(V.dev, &ci, NULL, &im->img);
    if (r && fcand) { fcand = 0; fli.pNext = rawv && V.comp_ctl ? &icc : NULL; ci.pNext = nfl ? &fli : NULL; r = vk.vkCreateImage(V.dev, &ci, NULL, &im->img); }   // (uncompressed refused: no family, as before)
    if (r && res) { VRED_ONCE("sparse residency image of serial %llu: vkCreateImage %d: dense images instead", (unsigned long long)t->serial, r); *why = 2; free(im); return NULL; }
    if (r) { VRED("texture serial %llu %ux%ux%u format %#x (VkFormat %d) levels %u layers %u samples %u: vkCreateImage %d", (unsigned long long)t->serial, im->w, im->h, im->depth, d->format, f->vk, im->levels, im->layers, im->samples, r); free(im); return NULL; }
    VkMemoryRequirements mr; vk.vkGetImageMemoryRequirements(V.dev, im->img, &mr);
    uint32_t mt = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0); if (mt == UINT32_MAX) mt = vka_mem_type(mr.memoryTypeBits, 0, 0);
    if (res) {   // no memory of its own: tiles bound as the page table maps them (vks_tile), the rest now (vks_new)
        int ok = mt != UINT32_MAX && mr.alignment && 0x10000 % mr.alignment == 0;
        if (ok && !vks_va_take(mr.size)) { vk.vkDestroyImage(V.dev, im->img, NULL); free(im); *why = 1; *need = mr.size; return NULL; }
        if (ok && !(im->rs = vks_new(im->img, mt, im->w, im->h, im->levels, im->layers, rtw, rth, (uint32_t)ntl - base))) { vks_va_give(mr.size); ok = 0; }
        else if (!ok) VRED_ONCE("sparse residency image of serial %llu: memory alignment %llu, type %u: dense images instead", (unsigned long long)t->serial, (unsigned long long)mr.alignment, mt);
        if (!ok) { vk.vkDestroyImage(V.dev, im->img, NULL); free(im); *why = 2; return NULL; }
        im->va = mr.size; im->rs_tw = rtw; im->rs_th = rth; im->bytes = 0;
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 32) { char st[256]; vks_stats(st, sizeof st);
            VLOG("sparse residency image: serial %llu %ux%u layers %u levels %u+%u format %#x, tiles %ux%u, %u levels by tile, %.0f MiB of address space (%s)", (unsigned long long)t->serial, im->w, im->h,
                 im->layers, base, im->levels, d->format, rtw, rth, vks_tiled(im->rs), mr.size / 1048576.0, st); }
        return im;
    }
    int fresh = 0;
    if (zs && mt != UINT32_MAX) {   // the key: the whole create info (ALIAS_BIT in its flags), the format list, the memory type and requirements (images that may alias consistently)
        struct { VkImageCreateFlags fl; VkFormat f; VkImageType it; uint32_t w, h, dp, lv, ly, sm; VkImageUsageFlags u; uint32_t mt, nfl; VkFormat fls[6]; VkDeviceSize size, al; } k;
        memset(&k, 0, sizeof k);
        k.fl = fl; k.f = f->vk; k.it = it; k.w = im->w; k.h = im->h; k.dp = im->depth; k.lv = im->levels; k.ly = im->layers; k.sm = im->samples; k.u = u; k.mt = mt; k.size = mr.size; k.al = mr.alignment;
        if (ci.pNext) { k.nfl = (uint32_t)nfl; memcpy(k.fls, fls, (size_t)nfl * sizeof *fls); }
        if ((r = vka_imem_bind_zero(im->img, mt, &mr, &k, (uint32_t)sizeof k, &im->m, &fresh))) zs = 0;   // (refused: the image's own memory, as before)
        else if (!im->m.z) zs = 0;   // (the table had no room: the allocation is its own)
    } else zs = 0;
    // Image families (above): bound to the family's allocation, made at its first image as large as the largest of its descriptions (an image of that size asked for its
    // requirements, then destroyed). The key holds what makes the images alias consistently: the pool and its generation, offset, formats, usage, create flags, view
    // format list, compression and memory type
    int fam = 0, ffresh = 0; uint64_t fgrew = 0;
    if (fcand && !zs && mt != UINT32_MAX) {
        uint64_t cap = mr.size;
        if (flw != im->w || flh != im->h) {
            VkImageCreateInfo pci = ci; pci.extent.width = flw; pci.extent.height = flh; VkImage probe = VK_NULL_HANDLE;
            if (!vk.vkCreateImage(V.dev, &pci, NULL, &probe)) { VkMemoryRequirements pr; vk.vkGetImageMemoryRequirements(V.dev, probe, &pr); vk.vkDestroyImage(V.dev, probe, NULL);
                if ((pr.memoryTypeBits >> mt & 1) && pr.size > cap) cap = pr.size; }
        }
        struct { uint64_t pool, pgen; int64_t off; uint32_t nf, vf, u, fl, mt, nfl, unc, pad; VkFormat fls[6]; } k;
        memset(&k, 0, sizeof k); k.pool = (uint64_t)(uintptr_t)t->pool; k.pgen = im->pgen; k.off = t->off; k.nf = d->format; k.vf = (uint32_t)f->vk; k.u = u; k.fl = fl; k.mt = mt; k.unc = 1;
        if (nfl) { k.nfl = (uint32_t)nfl; memcpy(k.fls, fls, (size_t)(nfl < 6 ? nfl : 6) * sizeof *fls); }
        if (!vka_imem_bind_fam(im->img, mt, &mr, cap, &k, (uint32_t)sizeof k, &im->m, &ffresh, &fgrew) && im->m.fam) {
            fam = 1;
            static _Atomic int n; if (atomic_fetch_add(&n, 1) < 32)
                VLOG("image family: texture serial %llu %ux%u format %#x at pool %p + %#llx: %s (%.1f MiB; the family's largest description %ux%u; uncompressed) (DM_VK_IMG_FAMILY)", (unsigned long long)t->serial, im->w, im->h,
                     d->format, (const void *)t->pool, (unsigned long long)t->off, ffresh ? "made the family's allocation" : "bound to the family's allocation", (ffresh ? fgrew : mr.size) / 1048576.0, flw, flh);
        }
    }
    if (!im->m.dm && (r = vka_imem_bind(im->img, mt, &mr, &im->m))) {   // a run of a shared block, or a dedicated allocation (vka_imgmem.c)
        VRED("texture serial %llu: %llu bytes of image memory not allocated (%d; %.0f MiB in %d images, %llu image allocations, at most %u allocations)", (unsigned long long)t->serial,
             (unsigned long long)mr.size, r, g_img_bytes / 1048576.0, g_nlive, (unsigned long long)vka_imem_allocations(), V.props.limits.maxMemoryAllocationCount);
        vk.vkDestroyImage(V.dev, im->img, NULL); free(im); return NULL;
    }
    if (fam) { im->bytes = 0; if (fgrew) vka_mem_grew(fgrew); }   // its bytes are the family allocation's, counted once (vka_imem_zbytes); fgrew: the allocation made, as large as the family's largest
    else if (zs) {   // its bytes are the shared allocation's, counted once (vka_tex_mem)
        im->bytes = 0; if (fresh) vka_mem_grew(mr.size);
        static _Atomic int n; if (atomic_fetch_add(&n, 1) < 32)
            VLOG("zero-shared image: texture serial %llu %ux%u layers %u levels %u format %#x flags %#x: %.1f MiB of zeroed memory %s (memory of its own at its first write)", (unsigned long long)t->serial,
                 im->w, im->h, im->layers, im->levels, d->format, d->flags, mr.size / 1048576.0, fresh ? "made for its create info" : "shared with images of the same create info");
    } else { uint64_t own = fgrew ? fgrew : mr.size; im->bytes = own; g_img_bytes += own; vka_mem_grew(own); }   // (fgrew: a family allocation the table had no room for, this image's own)
    g_img_made_n++; g_img_made_b += im->bytes ? im->bytes : fresh ? mr.size : 0;   // (a zero-shared image's bytes are the shared allocation's: counted once, when it is made)
    if (mr.size >= (VkDeviceSize)(VKA_ENVF("DM_VK_BIGIMG_MB", 64.0) * 1048576.0)) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 32)   // large images, for memory walls
        VLOG("large image: texture serial %llu %ux%ux%u layers %u levels %u (base %u) samples %u format %#x target %d flags %#x: %.1f MiB of image memory (storage %.1f MiB at %p, pool flags %#x)",
             (unsigned long long)t->serial, im->w, im->h, im->depth, im->layers, im->levels, im->base, im->samples, t->d.format, t->d.target, t->d.flags, mr.size / 1048576.0,
             t->L.size / 1048576.0, (void *)t->mem, pool_flags(t->pool)); }
    { VkBuffer sb; VkDeviceSize so;   // could the image be bound on its storage's own pool memory (HANDOFF "pool-aliased images")? Measured only (vka_tex_alias_stats)
      im->pool_fit = t->mem && V.guest_type < 32 && (mr.memoryTypeBits >> V.guest_type & 1) && mr.size <= t->L.size && vka_addr((uintptr_t)t->mem, t->L.size ? t->L.size : 1, &sb, &so, NULL)
                     && mr.alignment && so % mr.alignment == 0; }
    if ((u & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) && im->w >= 1024 && im->levels == 1 && im->layers == 1) { static int n; if (n++ < 6)   // UBWC shows as room for its metadata
        VLOG("target %ux%u VkFormat %d%s: %llu bytes (%.2f a texel)", im->w, im->h, f->vk, nfl ? " (format list)" : fl ? " (mutable)" : "", (unsigned long long)mr.size, (double)mr.size / ((double)im->w * im->h)); }
    return im;
}

// Where a new image's content comes from (nvn_mtl.m tex_mtl_, tex_from_storage, tex_cpu_content, tex_init_fill, tex_linear). On the Switch a texture is its storage: the GPU reads
// what the pool holds, whoever wrote it. The replay keeps images in memory of their own, so content the CPU put into the storage is copied in:
//   ST_TRACK: uploaded now and again whenever the CPU writes its pages (write-protected after each upload, nvn_dirty.c; vka_tex_prepare re-uploads at the next submission):
//     a packaged layout (BNTX assets: the game loads the file into the pool and sets the layout; only compressed formats used to be uploaded, so every uncompressed asset
//     texture, font sheets among them, read zeros: Donkey Kong Bananza's menus had their panels but no text), CPU-written ones (WriteTexels, packaged data), linear textures in a
//     pool the CPU can write (Metal makes those on the pool buffer itself: SMBW's glyph cache, rasterized into an R8 linear texture by the CPU), and block-compressed textures
//     whose storage holds data at their first use (the GPU cannot render into them)
//   ST_FILL: uploaded once: what a CPU_NO_ACCESS or CPU_UNCACHED pool, or a range the CPU flushed before the first use, holds (the CPU cannot or did not say it would write it again)
//   ST_ZERO: GPU content (render targets, copy destinations): cleared
// GPU-only writes end tracking. A streamed mip mirrored into guest storage is not GPU-only. DM_VK_TEX_TRACK=0 uploads ST_TRACK textures once (no write protection).
int nvn_flushed(const void *p, uint64_t n);   // nvn_pool.c
// New images (vka_tex_get: the search for one to share, the cache's prune, the image, its memory and its first content, the uploads above included), cumulative: the
// [longframe] line's "new images" (vka_perf.c gpb_frame_extra), which tells a frame of many first texture uses from one of slow uploads
static _Atomic uint64_t g_new_ns, g_new_n;
void vka_tex_new_stats(uint64_t *n, uint64_t *ns) { *n = atomic_load_explicit(&g_new_n, memory_order_relaxed); *ns = atomic_load_explicit(&g_new_ns, memory_order_relaxed); }
// mem_any over guest storage: pages the guest has not mapped are skipped (inaccessible; they read as zeros: unmapped_content)
static int mem_any_mapped(const uint8_t *c, const tex_t *t) {
    if (c != t->mem || !dm_guest_unmapped((uintptr_t)c, t->L.size)) return mem_any(c, t->L.size);
    for (uintptr_t p = (uintptr_t)c, e = p + t->L.size; p < e; ) {
        uintptr_t q = (p & ~(uintptr_t)0xFFF) + 0x1000; if (q > e) q = e;
        uint8_t pg[0x1000];   // copied, not read in place: the guest may unmap the page after the check (dm_guest_read_mapped)
        if (!dm_guest_unmapped(p, 1) && (dm_guest_read_mapped(pg, p, q - p), mem_any(pg, q - p))) return 1;
        p = q;
    }
    return 0;
}
// Switch 2 (NVN2) memory is coherent: the driver's FlushMappedRange / FlushTexels are bare returns, so the GPU reads what the CPU stored, flushed or not. A texture whose first
// use is a sample (a texture ID written into the sampled table: write_tex / id_view, g_first_sampled) that the GPU has not written holds what its storage holds, whatever its
// format. So on NVN2 an uncompressed texture in a pool the CPU can write is taken from its storage (tracked: re-uploaded when the CPU writes its pages, flushed or uncached pools
// too) when its first use is a sample, unless an image the GPU drew into already lies over the same storage (a render target sampled through another texture object keeps the GPU's
// content; one drawn only later is not seen here, and its draw ends the tracking: gpu_owned). Storage still all zero is tracked too: a later texture object of the same shape over a
// reused slot shares this image (same_shape) and never has a first use of its own, so the CPU's later fill must reach it through the tracking. The sampled table's descriptors are
// written for every dirty registered ID at each submission (vka_tex_prepare → write_tex), so a render target registered for sampling counts as sampled first when its draw comes later:
// its stale storage is uploaded (what the Switch shows too) until its first draw makes it GPU content.
// Mario Kart World stores its terrain tiles (260x260 R16 height, RG8 material, RGBA8 and R11G11B10F colour, 68x68 RGBA16; MINIMAL_LAYOUT, one CPU_CACHED | GPU_CACHED pool,
// flags 0x24) into reused slots before nvnTextureInitialize and never flushes them: as zero images its ground beside the roads came out flat and untextured. A texture first used
// as an attachment, a copy destination or a shader image stays GPU content. The rule and the finding follow kartnative (pahorema/kartnative, MIT: "Switch 2: uncompressed storage
// the CPU wrote before a texture's first sample", nvn_mtl.m tex_cpu_content).
// the NVN1 arm of the first-sample storage rule (storage_sampled_content, vka_texcontent.h)
// Switch 1 (NVN1) runs the same rule with one more condition (measured 2026-11-20 on FINAL FANTASY XII THE ZODIAC AGE): its memory is not coherent, so the rule
// follows the storage only where it shows the CPU's work: data in the storage at the texture's first use (vka_texcontent.h). FFXII stores its target rings that way: a
// 128x128 RGBA8 texture (serial 1118, no packaged layout, no WriteTexels) in a CPU_CACHED | GPU_CACHED | COMPRESSIBLE pool (flags 0xa4), the storage holding data when
// the game first sampled it: the host made a zero image and every target circle and line drew transparent. An all-zero storage keeps the old behaviour (a Switch 1
// game with a reused slot's leftovers must not upload them: the game overwrites the texture on the GPU, which ends the tracking as gpu_owned). The game's texture
// carries NVN_TEXTURE_FLAGS_COMPRESSIBLE, as its whole UI pool does; the NVN1 arm takes it (a texture the CPU fills holds plain texels), the NVN2 arm keeps it out.
_Thread_local int g_first_sampled;
static _Thread_local int g_first_copy_src;   // a first use as a copy source (vka_tex_get_src: copy_t2t, texture → buffer), for tex_dirty_upload's first-use tracking (storage_mode)
int gpu_image_over(const uint8_t *mem) {   // caller holds g_tmu; images of finalized pools do not count (a new pool may lie at the same address)
    int k; for (vka_img *im = mem ? live_first(mem, &k) : NULL; im; im = live_next(im, mem, &k)) if (im->mem == mem && im->gpu_owned && !img_pool_dead(im)) return 1;
    return 0;
}
// Texture follow (vka_texfollow.h): an image the GPU wrote is in g_tfgw with its storage range (added at its first GPU write while the rule is on: tf_gpu_wrote_locked);
// tf_gpu_over is the newest GPU-write epoch of those over [mem, mem + n), self and its level parent / children left out, and images of finalized pools not counted
static uint64_t tf_epoch_cb(const void *owner, void *ctx) {   // caller holds g_tmu
    vka_img *o = (vka_img *)owner, *q = ctx;
    if (q && (o == q || o->par == q || q->par == o)) return 0;
    if (!o->gpu_owned || img_pool_dead(o)) return 0;
    return o->tf_gpu ? o->tf_gpu : 1;
}
uint64_t tf_gpu_over(const uint8_t *mem, uint64_t n, vka_img *self) {   // caller holds g_tmu
    if (!mem || !n) return 0;
    return vka_gwr_max(&g_tfgw, (uint64_t)(uintptr_t)mem, (uint64_t)(uintptr_t)mem + n, tf_epoch_cb, self);
}
static void tf_gpu_wrote_locked(vka_img *im) {   // caller holds g_tmu: a GPU write into im (draw, copy, clear, shader store)
    im->tf_gpu = ++g_tf_epoch;
    if (!im->tf_in && im->mem && im->L.size && nvn_tex_follow()) im->tf_in = (uint8_t)vka_gwr_add(&g_tfgw, (uint64_t)(uintptr_t)im->mem, (uint64_t)(uintptr_t)im->mem + im->L.size, im);
}
// A followed image (vka_img.tf) whose storage the CPU wrote again: uploaded unless a GPU-written image over its storage was written after its last upload (vka_tf_reupload_ok).
// Declined, it stops following with no upload: the GPU's content there is newer than anything the storage can say (1 = declined). Caller holds g_tmu
int tf_skip_locked(vka_img *im) {
    uint64_t g = tf_gpu_over(im->mem, im->L.size, im);
    if (vka_tf_reupload_ok(g, im->tf_up)) { g_tf_n[VKA_TF_REUP]++; return 0; }
    im->track = 0; im->tf = 0;
    uint64_t k = g_tf_n[VKA_TF_SKIP_GPU]++;
    if (k < 8) VLOG("texture follow: serial %llu %ux%u format %#x: the CPU wrote its storage after a GPU write over it (epoch %llu, its upload %llu): not uploaded, no longer follows its storage (%llu so far)",
                    (unsigned long long)im->serial, im->w, im->h, im->d.format, (unsigned long long)g, (unsigned long long)im->tf_up, (unsigned long long)k + 1);
    return 1;
}
static int storage_sampled_content(const tex_t *t, const vka_fmt *f, unsigned pf, int sampled, const uint8_t *c) {
    int n2 = vka_nvn2();   // (vka_nvn2: captures too)
    // has_data 1: the header's NVN2 arm ignores it (coherent memory is tracked from zeros too, and reading the storage here would cost every texture made);
    // the NVN1 arm's data check is the mem_any below, at the first use only (vka_texcontent.h)
    if (!t->pool || !vka_tc_sampled_content(n2, t->d.flags, pf, t->has_layout, compressed(f), f->kind, sampled, 1)) return 0;
    if (!n2 && !mem_any_mapped(c, t)) return 0;
    return !gpu_image_over(t->mem);
}
static uint64_t g_nvn2_first[2];   // textures taken from their storage at a first sample (storage_sampled_content): [0] with data, [1] storage all zero (tracked from zeros, NVN2 only)

// rule_cpuw: cpuw came from the follow rule's flush mark alone (gpb_tex_flushed, g_tfcpuw): the mode-0 decisions run without it, so g_tf_rule says whether the rule alone tracked it
static int storage_mode(const tex_t *t, const uint8_t *c, const vka_fmt *f, int cpuw, int rule_cpuw, int sampled, int copy_src) {   // copy_src (vka_tex_get_src). c: the storage's content as the GPU will see it (t->mem or gw_content's copy)
    const nvn_texdesc *d = &t->d;
    if (!t->mem || d->samples > 1 || f->kind >= 3) return ST_ZERO;   // TARGET_BUFFER dropped from this early-out (buffer textures tracked below)
    // A sparse virtual pool's texture (nvn_mtl.m tex_from_storage): a sampled one holds what the CPU wrote into the physical pages mapped behind it (streamed textures), read
    // through the page table and uploaded again when its mappings or those pages change (ST_SPARSE); render targets and images are GPU content. Its address is reserved, inaccessible
    // memory where nothing is mapped (no host alias on Android), so mem_any and the other checks below must not read it
    int sp = 0; unsigned pf = 0; if (t->pool && !nvn_pool_live(t->pool, &pf, &sp)) return ST_ZERO;   // a finalized pool: its memory may be unmapped (treg_dead)
    if (sp) return sparse_sampled(t, f) ? ST_SPARSE : ST_ZERO;
    int linear = (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) != 0, comp = compressed(f);
    int is_vid = t->mem && dm_codec_is_video_mem(t->mem, t->L.size, NULL);
    // profile tex_dirty_upload on Android. nvn_texture.c ft_add write-protected every texture it registered at nvnTextureInitialize, and nvn_ft_poll found the CPU's
    // writes at each submission; Tears of the Kingdom faulted about 102,000 times on pages the CPU was still filling before any first use. Its pages are protected here instead,
    // at the first use that reads the storage (a sample, or a copy source: vka_tex_get_src), which uploads what the CPU wrote until then and follows later writes (ST_TRACK).
    // A texture first used as a GPU write (target, copy destination, shader image) is GPU content, as nvn_ft_poll left it (gpu_owned). ST_FILL keeps its place:
    // taking a CPU_UNCACHED or flushed texture into tracking here as well cost Tears of the Kingdom 1.8 million faults and 11,000 re-uploads on a walk in the Depths (AYN Thor).
    // Tears of the Kingdom standing still: about 4,000 faults instead of 102,000, 0.4 GB less memory, the same frame rate
    // Texture follow (vka_texfollow.h): with DM_VK_TEX_FOLLOW the same shape is tracked for every game whose profile key is not in force (follow_first), unless a GPU-written
    // image of a live pool lies anywhere over the storage (not only at its start, as gpu_image_over asks)
    int tfm = nvn_tex_follow(), shape = vka_tf_first_shape(d->flags, pf, t->pool != NULL, t->has_layout, sampled, copy_src);
    int dirty_first = vka_tf_key(tfm, DM_GAME_TEX_DIRTY_UPLOAD) && shape && !gpu_image_over(t->mem);
    int follow_first = 0;
    if (vka_tf_follow(tfm, DM_GAME_TEX_DIRTY_UPLOAD) && shape) {
        if (gpu_image_over(t->mem) || tf_gpu_over(t->mem, t->L.size, NULL)) g_tf_n[VKA_TF_FIRST_GPU]++;
        else follow_first = 1;
    }
    int by_df = 0;   // the first-use path decided the mode (not data in the storage)

    int want = ST_ZERO;
    if ((cpuw && !rule_cpuw) || t->has_layout) want = ST_TRACK;
    else if (linear && t->pool) want = ST_TRACK;
    else if (d->target == NVN_TEXTURE_TARGET_BUFFER && t->pool) want = ST_TRACK;   // a buffer texture's rows (img_create_): its elements as the CPU writes them, like a linear texture's rows
    else if (is_vid) want = ST_TRACK;
    else if (comp && !(d->flags & (NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_SPARSE))
             && (mem_any_mapped(c, t) || ((dirty_first || follow_first) && (by_df = 1)))) want = ST_TRACK;   // dirty_first, a block-compressed texture still empty at its first use (follow_first: the follow rule's)
    // a SPARSE texture outside a sparse pool (those returned above) is plain storage that the CPU fills: Unreal Engine 4 streams its levels into
    // CPU_UNCACHED pools (flags 0xe2) and samples the texture before they arrive, in storage that held another object's bytes or zeros. Taken once (ST_FILL, or ST_ZERO when empty),
    // the image kept those bytes: DRAGON BALL Z: KAKAROT's 256x256 BC1 inputs read back as float data while their storage held the right blocks, and Raditz, Gohan and the foliage
    // came out as noise or black (GitHub issue #298). Uncompressed non-IMAGE, non-COMPRESSIBLE SPARSE textures in plain pools are tracked as well, for every game since 0.1.11
    // (Borderlands 3's BGRA8 landscape heightmaps / weightmaps and OCTOPATH TRAVELER's terrain heightmaps stayed zero/stale: stretched terrain walls, #1047); the profile key
    // sparse_plain_all off or DM_VK_SPARSE_PLAIN_ALL=0 keeps them to block-compressed formats, as before (vka_sparse_plain.h sparse_plain_all_default).
    // A GPU write into the image (a copy, a clear, a bc_alias_match sync) sets gpu_owned, which ends tracking, and an image written at the same address first (gpu_image_over) keeps the old path.
    // DM_VK_SPARSE_PLAIN_TRACK=0 turns tracking off for both compressed and uncompressed formats.
    else if ((d->flags & NVN_TEXTURE_FLAGS_SPARSE) && sparse_plain_track_format(comp, VKA_ENV("DM_VK_SPARSE_PLAIN_TRACK", 1) != 0, VKA_ENV("DM_VK_SPARSE_PLAIN_ALL", sparse_plain_all_default(DM_GAME_SPARSE_PLAIN_ALL)) != 0)
             && !(d->flags & (NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE)) && t->pool && (sampled || copy_src)
             && !(pf & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) && !gpu_image_over(t->mem)) {
        want = ST_TRACK;
        static _Atomic int nsp[2]; if (atomic_fetch_add(&nsp[!comp], 1) < 4)   // four lines each for block-compressed and uncompressed ones, so a run shows whether the uncompressed path is taken
            VLOG("sparse-flagged texture serial %llu %ux%u format %#x%s in a plain pool (flags %#x), storage %s at its first use: tracked", (unsigned long long)t->serial, d->width, d->height, d->format,
                 comp ? "" : " (uncompressed)", pf, mem_any_mapped(c, t) ? "with data" : "empty");
    }
    else if (storage_sampled_content(t, f, pf, sampled, c)) {   // the rule's two arms, NVN2 and NVN1
        int any = mem_any_mapped(c, t); uint64_t k = g_nvn2_first[!any]++; want = ST_TRACK;
        if (any && k < 4) VLOG("texture serial %llu %ux%ux%u format %#x pool flags %#x: written by the CPU before its first use, a sample (%s): uploaded from its storage, re-uploaded when it changes (%llu so far, %llu more with empty storage)",
                               (unsigned long long)t->serial, d->width, d->height, d->depth, d->format, pf, vka_nvn2() ? "NVN2" : "NVN1", (unsigned long long)k + 1, (unsigned long long)g_nvn2_first[1]);
    }
    else if (!(d->flags & NVN_TEXTURE_FLAGS_COMPRESSIBLE) && t->pool && ((pf & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED)) || nvn_flushed(t->mem, t->L.size))
             && mem_any_mapped(c, t)) want = ST_FILL;
    else if (dirty_first || follow_first) { want = ST_TRACK; by_df = 1; }   // tex_dirty_upload, tracked from its first use (above)
    if (by_df && want == ST_TRACK) {   // which path took it, for the counters and vka_img.tf (vka_tex_get); a following refused below (no tracked range) stays a fill
        if (follow_first) { g_tf_first = 1; g_tf_empty = !mem_any_mapped(c, t); } else g_tf_n[VKA_TF_FIRST_KEY]++;
    }
    // Texture follow: the rule's flush mark tracks it whatever the decisions above said (as tex_flush_upload's mark did); the image is the rule's alone only where
    // the mode-0 decisions (above, without the rule's first-use path) would not track it, and only then does the rule decide its write-back (vka_tf_wb_tracked)
    int rule_first = by_df && follow_first && want == ST_TRACK, base_track = want == ST_TRACK && !rule_first, rule_mark = rule_cpuw && want != ST_TRACK;
    if (rule_mark) want = ST_TRACK;
    g_tf_rule = vka_tf_takes(want == ST_TRACK, base_track, rule_first, rule_mark);
    g_tf_rkey = g_tf_rule && ((rule_first && DM_GAME_TEX_DIRTY_UPLOAD) || (rule_mark && DM_GAME_TEX_FLUSH_UPLOAD));
    // No later CPU writes to follow: a pool the CPU cannot access, a virtual pool (its pages are not the storage's), storage outside every tracked pool, or tracking off
    int trk = VKA_ENV("DM_VK_TEX_TRACK", 1) != 0;   // live: textures made from now on
    if (want == ST_TRACK && !is_vid && (!trk || (pf & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) || !nvn_dirty_span(t->mem, t->L.size))) want = ST_FILL;
    if (want != ST_TRACK) g_tf_first = g_tf_rule = g_tf_rkey = 0;   // (texture follow: a fill does not follow)
    // Diagnostic DM_VK_ZEROLOG=<n>: the first n textures made as zero images whose storage holds data (virtual pools left out: their range may be reserved, inaccessible memory) (what they are, and whether their first use was a sample)
    { int zl = VKA_ENV("DM_VK_ZEROLOG", 0); static _Atomic int nz;
      if (zl > 0 && want == ST_ZERO && !(pf & NVN_MEMORY_POOL_FLAGS_VIRTUAL) && atomic_load(&nz) < zl && mem_any_mapped(c, t) && atomic_fetch_add(&nz, 1) < zl)
          VLOG("zero image over data: serial %llu %ux%ux%u levels %u format %#x target %d flags %#x pool flags %#x layout %d sampled %d cpuw %d gpu over %d",
               (unsigned long long)t->serial, d->width, d->height, d->depth, d->levels, d->format, d->target, d->flags, pf, t->has_layout, sampled, cpuw, gpu_image_over(t->mem)); }
    return want;
}
// An image whose texture's pool was finalized since the image was made (or is another pool now): the game may have unmapped its storage, so it is not read again (re-uploads,
// scans); the image keeps its content. Caller holds g_tmu and nvn_pool_use from this check until it is done reading the storage. Cheap: the table is looked up only when a
// pool was finalized since the image's last check
int img_pool_dead(vka_img *im) {
    if (im->pdead) return 1;
    if (!im->pool || !im->pgen) return 0;
    uint64_t f = nvn_pool_fin(); if (f == im->pfin) return 0;
    im->pfin = f;
    if (nvn_pool_live(im->pool, NULL, NULL) == im->pgen) return 0;
    im->pdead = 1; im->track = 0;   // (vtrack stays: view_of's level cut follows it; every loop that refreshes checks pdead first)
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOG("texture serial %llu (storage %p): its pool %p was finalized: its image keeps its content, its storage is not read again", (unsigned long long)im->serial, (void *)im->mem, im->pool);
    return 1;
}
// The image made again from texture level base (caller holds g_tmu): the old image, its memory and views go when the GPU is done with them, and the texture IDs that name it
// are written again at this submission (vka_tex_prepare); then everything is uploaded
static uint64_t g_rebase;
static int img_rebase(vka_img *im, uint32_t base, VkCommandBuffer cb) {
    tex_t t = {0}; t.serial = im->serial; t.d = im->d; t.L = im->L; t.mem = (uint8_t *)im->mem; t.pool = (pool_t *)im->vpool;   // (the pool: a sparse residency image again)
    if (im->usage & VK_IMAGE_USAGE_STORAGE_BIT) t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;   // (made with storage use, or upgraded to it: its storage use and learned formats stay)
    vka_img *n = img_create(&t, &im->f, base);
    if (!n) return 0;
    // Going finer but the address space (which still counts this image's own) did not take it: the image stays as it is, rather than one at a coarser level or dense
    // (and a sparse image is not swapped for a dense one from a finer level: a large memory jump when only the residency image was refused)
    if ((base < im->base && (n->base >= im->base || (im->rs && !n->rs))) || (n->base == im->base && n->levels == im->levels && !!n->rs == !!im->rs)) {
        int floored = base < im->base;
        uint64_t need = n->bneed > im->va ? n->bneed : im->va + 1;   // (a start finer than im->base asks for more than im itself: n's ask may be of a coarser level)
        if (n->dcap) im->dcap = 1;   // (its dense images are capped: sparse_refresh does not make this one again)
        g_img_bytes -= n->bytes; img_destroy(n);
        if (floored) { im->bfloor = im->base; im->bneed = need; }   // (tried again once what the finer level asked for is free)
        return 0;
    }
    vka_img *old = calloc(1, sizeof *old);
    if (!old) { g_img_bytes -= n->bytes; img_destroy(n); return 0; }
    old->img = im->img; old->m = im->m; old->views = im->views; old->rs = im->rs; old->va = im->va;
    uint32_t ob = im->base, ol = im->levels; uint64_t obytes = im->bytes;
    g_img_bytes -= im->bytes;
    im->img = n->img; im->m = n->m; im->views = NULL; im->usage = n->usage; im->cflags = n->cflags; im->nvf = n->nvf; memcpy(im->vf, n->vf, sizeof im->vf); im->w = n->w; im->h = n->h; im->levels = n->levels; im->base = n->base; im->bytes = n->bytes; im->fl = n->fl;
    im->rs = n->rs; im->va = n->va; im->rs_tw = n->rs_tw; im->rs_th = n->rs_th; im->bfloor = n->bfloor; im->bneed = n->bneed; im->dcap = n->dcap;   // (old's address space, still counted, goes back
                                                                                                                           // at its img_destroy: a finer start is tried again once enough is free)
    free(n);
    vka_after(vka_fence_last() + 1, img_destroy, old);
    atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release);   // the old views go with old (img_destroy above): the recording memo must not hand them out again
    vka_img_barrier(cb, im->img, im->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    unsigned nid = redirty_ids(im);
    if (g_rebase++ < 32) VLOG("sparse texture serial %llu %ux%u format %#x: levels %u+%u → %u+%u (%.1f → %.1f MiB of image memory, %u texture IDs written again)", (unsigned long long)im->serial, im->d.width, im->d.height,
                              im->d.format, ob, ol, im->base, im->levels, obytes / 1048576.0, im->bytes / 1048576.0, nid);
    return 1;
}
// A sparse texture whose pages or mappings changed: its finest mapped level moved finer, or two or more levels coarser, → made again; else the changed parts uploaded
void sparse_refresh(vka_img *im, VkCommandBuffer cb) {
    uint32_t vmin, b = sparse_base(im->vpool, im->mem, &im->d, &im->L, &vmin);
    if (b < im->bfloor && vks_va_free() < im->bneed) b = im->bfloor;   // (levels left out for the sparse address space; tried again once what the finer level asked for is free: a
                                                                          // rebase counts the old image's address space until it goes, vka_after, and a finer start must fit beside the current image)
    if (im->dcap && !im->rs) { uint32_t bd = dense_floor(&im->d, &im->L, b); if (bd > b) b = bd; }   // (a dense image under DM_VK_SPARSE_RES dense_mb=: no rebase to a start the cap moves back)
    if (vmin != im->vmin) {   // the views start elsewhere: the texture IDs that name it are written again
        if (g_rebase < 32) VLOG("sparse texture serial %llu %ux%u format %#x: sampled from level %u (was %u)", (unsigned long long)im->serial, im->d.width, im->d.height, im->d.format, vmin, im->vmin);
        im->vmin = vmin; redirty_ids(im);
        atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release);   // views now start at another level (view_of cuts at im->vmin): the memo's views of the old range expire
    }
    // A new image (rebase): its barrier and its whole upload in the upload batch when cb is the replay's (nothing recorded before reads the new image)
    if (im->d.target != NVN_TEXTURE_TARGET_3D && (b < im->base || b >= im->base + 2)) {
        VkCommandBuffer ucb = cb && cb == vka_rp_cb() ? vka_up_begin() : VK_NULL_HANDLE;
        int made = img_rebase(im, b, ucb ? ucb : cb);
        if (made) upload_sparse(im, ucb ? ucb : cb, 1);
        if (ucb) vka_up_end();
        if (made) return;
    }
    upload_sparse(im, cb, 0);
}
// ---------- Large images (diagnostic, DM_VK_BIGIMG_MB) ----------
// For each image of at least DM_VK_BIGIMG_MB (default 64; memrun-style runs set 16): its first GPU write (vka_img_written_at: frame and site), the draws that bound it for sampling
// (id_view), and the other textures found over its storage (a texture of the same storage and shape shares the image, same_shape; one of another shape or format gets an image
// of its own, so content drawn through one is not in the other). The ctl stats add the largest ones the GPU has not written (vka_tex_big_stats). Caller holds g_tmu
uint64_t big_min(void) { double mb = VKA_ENVF("DM_VK_BIGIMG_MB", 64.0); return mb > 0 ? (uint64_t)(mb * 1048576.0) : UINT64_MAX; }
static int ranges_meet(const uint8_t *a, uint64_t an, const uint8_t *b, uint64_t bn) { return a && b && a < b + bn && b < a + an; }
static void ovl_add(vka_img *big, uint64_t serial) { if (big->novl < 4) big->ovl[big->novl] = serial; big->novl++; }
static void big_note(vka_img *im, const tex_t *t) {   // a new image of texture t
    uint64_t mn = big_min(); static _Atomic int nl;
    if (!t->mem || mn == UINT64_MAX) return;
    for (int i = 0; i < g_nbig; i++) { vka_img *b = g_big[i];
        if (b == im || !ranges_meet(b->mem, b->L.size, t->mem, t->L.size)) continue;
        ovl_add(b, t->serial);
        if (atomic_fetch_add(&nl, 1) < 32) VLOG("large image serial %llu (%ux%u format %#x, storage %p+%#llx): texture serial %llu %ux%ux%u layers %u format %#x flags %#x target %d over its storage (%p+%#llx), an image of its own%s",
            (unsigned long long)b->serial, b->w, b->h, b->d.format, (const void *)b->mem, (unsigned long long)b->L.size, (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->L.layers,
            t->d.format, t->d.flags, t->d.target, (const void *)t->mem, (unsigned long long)t->L.size, im->m.z ? " (zero-shared)" : ""); }
    if (im->m.size < mn) return;
    for (int i = 0; i < g_nlive; i++) { vka_img *o = g_live[i];
        if (o == im || !ranges_meet(o->mem, o->L.size, t->mem, t->L.size)) continue;
        ovl_add(im, o->serial);
        if (atomic_fetch_add(&nl, 1) < 32) VLOG("large image serial %llu (%ux%u format %#x, storage %p+%#llx): made over the storage of texture serial %llu %ux%u format %#x flags %#x (%p+%#llx, %s)",
            (unsigned long long)im->serial, im->w, im->h, im->d.format, (const void *)t->mem, (unsigned long long)t->L.size, (unsigned long long)o->serial, o->w, o->h, o->d.format, o->d.flags,
            (const void *)o->mem, (unsigned long long)o->L.size, o->gpu_owned ? "GPU-written" : "not GPU-written"); }
    if (g_nbig < 64) g_big[g_nbig++] = im;
}
static void big_share(vka_img *im, const tex_t *t) {   // texture t shares im (same storage and shape)
    if (im->m.size < big_min() || t->serial == im->serial) return;
    ovl_add(im, t->serial);
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16) VLOG("large image serial %llu (%ux%u format %#x): texture serial %llu (format %#x) of the same storage and shape shares it", (unsigned long long)im->serial,
                                                                  im->w, im->h, im->d.format, (unsigned long long)t->serial, t->d.format);
}
void vka_tex_big_stats(char *b, size_t n) {
    uint64_t mn = big_min(); if (n) b[0] = 0;
    if (mn == UINT64_MAX || !n) return;
    pthread_mutex_lock(&g_tmu);
    vka_img *top[8]; int nt = 0, all = 0;
    for (int i = 0; i < g_nlive; i++) { vka_img *im = g_live[i];
        if (im->gpu_owned || im->mode != ST_ZERO || im->from_mem || im->m.size < mn) continue;
        all++;
        int k = nt < 8 ? nt++ : 8; if (k == 8) { if (im->m.size <= top[7]->m.size) continue; k = 7; }
        while (k > 0 && top[k - 1]->m.size < im->m.size) { top[k] = top[k - 1]; k--; }
        top[k] = im; }
    size_t l = (size_t)snprintf(b, n, "large images the GPU has not written: %d", all);
    for (int i = 0; i < nt && l < n; i++) { vka_img *im = top[i];
        l += (size_t)snprintf(b + l, n - l, "; serial %llu %ux%u format %#x %.0f MiB%s, sampled by %u draws, %d refs, %u other textures over its storage", (unsigned long long)im->serial, im->w, im->h, im->d.format,
                              im->m.size / 1048576.0, im->m.z ? " zero-shared" : "", im->nsamp, im->refs, im->novl);
        for (uint32_t k = 0; k < im->novl && k < 4 && l < n; k++) { smap_ent *e = map_get(im->ovl[k]);
            l += (size_t)snprintf(b + l, n - l, "%s%llu%s", k ? " " : " (", (unsigned long long)im->ovl[k], !e || !e->im ? "?" : e->im == im ? "=" : e->im->gpu_owned ? "W" : "-"); }
        if (im->novl && l < n) l += (size_t)snprintf(b + l, n - l, ")"); }
    pthread_mutex_unlock(&g_tmu);
}

// ---------- Zero-shared images ----------
// A large image whose content is the GPU's (ST_ZERO: render targets, copy destinations, shader images) holds zeros until the GPU first writes it, and many engines make such
// targets long before they draw into them, or never: Mario Kart World 1.8.0 keeps four 16384² R8 terrain targets (341 MiB each, flags SPARSE | COMPRESSIBLE, no sparse
// residency for 8-bit formats on the Adreno 840) and about 300 MB of other cleared images that its scene never writes. On the Switch such a texture costs only its pool
// storage. So a new image of at least 4 MiB (NVN storage bytes) that is dense, single-sampled, not 3D, not block-compressed, not linear and not a display
// texture, made with ST_ZERO content, is created with VK_IMAGE_CREATE_ALIAS_BIT and bound at offset 0 of one zeroed allocation per identical create info (vka_imgmem.c
// vka_imem_bind_zero; Vulkan's "Memory Aliasing": images of identical create info with ALIAS_BIT bound at the same offset read the memory alike). Each image's first use clears
// it to zero behind a full barrier as before (zeros onto zeros, which also sets that image's layout and the driver's compression metadata). Before its first write (vka_tex_own:
// an attachment at render-pass begin, a clear, a copy or blit destination, a buffer-to-image copy, a shader image, a CPU re-upload) it gets memory of its own (img_own): a new
// image of the same texture, cleared to zero in the upload batch (nothing recorded before reads it), swapped in place as img_storage_upgrade does (every serial and view that
// shares it follows; the recording memo and the texture IDs that name it are made again), the old one destroyed after the submission, or once its holders let it go.
// A write that comes without it is logged [RED] (vka_img_written_at). DM_VK_ZSHARE=0 (live: images made from then on): every image has memory of its own, as before
static uint64_t g_zown;
// A depth / stencil image's first content (its zero clear at its first use, img_first_use, or with the memory of its own a zero-shared one gets, img_own) is recorded into
// the submission being recorded when no pass is open there, not into the upload batch: a clear has no staging for the batch to retire. On Turnip (Adreno 840, Mainline
// Turnip v32) a depth image first cleared in the upload batch (another command buffer, earlier on the queue) and then cleared and drawn into with LRZ by a pass right after a
// pass over another depth target lost the device (peanuts-docs/reference/rendering.md "Turnip hangs in the first 3D frame of a cold run"); with the clear in the pass's own command
// buffer it did not. No valid-usage rule of ours was found broken (queue order, a full barrier at the batch's end), so this is a workaround for the driver, whose cause is
// open; it holds for every driver
static int ds_here(const vka_img *im, VkCommandBuffer cb) { return im->f.kind >= 3 && cb && cb == vka_rp_cb() && !vka_rp_is_open(); }
int img_own(vka_img *im, VkCommandBuffer cb) {   // caller holds g_tmu; 1 = im has memory of its own
    if (!im->m.z) return 1;
    tex_t t = {0}; t.serial = im->serial; t.mem = (uint8_t *)im->mem; t.d = im->d; t.L = im->L;
    if (im->usage & VK_IMAGE_USAGE_STORAGE_BIT) t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;   // (made with storage use, or upgraded to it)
    VkCommandBuffer ucb = !vka_scr_up && !ds_here(im, cb) && cb && cb == vka_rp_cb() ? vka_up_begin() : VK_NULL_HANDLE, rc = ucb ? ucb : cb;
    vka_img *n = rc ? img_create(&t, &im->f, im->base) : NULL;   // (g_zwant is 0: memory of its own)
    if (!n) { if (ucb) vka_up_end();
        static _Atomic int k; if (atomic_fetch_add(&k, 1) < 8) VRED("zero-shared image serial %llu %ux%u format %#x: no memory of its own (%.0f MiB%s): its writes go to the memory it shares", (unsigned long long)im->serial,
                                                                      im->w, im->h, im->d.format, im->m.size / 1048576.0, rc ? "" : ", no command buffer");
        return 0; }
    vka_img_barrier(rc, n->img, n->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    VkImageSubresourceRange rg = {n->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    if (n->f.kind >= 3) { VkClearDepthStencilValue z = {0, 0}; vk.vkCmdClearDepthStencilImage(rc, n->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg); }
    else { VkClearColorValue z = {{0}}; vk.vkCmdClearColorImage(rc, n->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg); }
    vka_barrier(rc);
    if (ucb) vka_up_end();
    n->inited = 1;
    VkImage oi = im->img; vka_imem om = im->m; void *ov = im->views;
    im->img = n->img; im->m = n->m; im->views = NULL; im->usage = n->usage; im->bytes = n->bytes; im->fl = n->fl;
    n->img = oi; n->m = om; n->views = ov; n->bytes = 0;
    if (im->holds) { n->zold = im->zold; im->zold = n; }   // (a holder may read im->img unlocked: the old image stays until it lets go, vka_tex_drop)
    else vka_after(vka_fence_last() + 1, img_destroy, n);   // (after the submission being recorded, which may hold commands that read it)
    atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release);
    unsigned nid = redirty_ids(im);
    vka_imem_zowned();
    if (g_zown++ < 16) VLOG("zero-shared image serial %llu %ux%u layers %u format %#x: memory of its own at its first write (%.1f MiB, frame %llu, %u texture IDs written again)", (unsigned long long)im->serial,
                            im->w, im->h, im->layers, im->d.format, im->bytes / 1048576.0, (unsigned long long)vka_frame(), nid);
    return 2;
}
void vka_tex_own(vka_img *im, VkCommandBuffer cb) {
    if (!im || !im->m.z) return;   // (m.z changes on the recording thread only)
    pthread_mutex_lock(&g_tmu);
    int r = img_own(im, cb);
    if (r == 2) im->holds++;
    pthread_mutex_unlock(&g_tmu);
    if (r == 2) {
        rewrite_pool_slots_now(im);
        pthread_mutex_lock(&g_tmu); im_unhold_locked(im); pthread_mutex_unlock(&g_tmu);
    }
}

// Adreno's low-resolution depth (LRZ) across depth buffers, after nx2android's Vulkan backend (gfx_vk_exec.c lrz_touch / pass_commit, commits
// d8c685a and 79e7074): the driver applied the LRZ of the depth buffer used before in the binning of later passes on other depth images and culled whole triangles
// (Xenoblade Chronicles 3's cloud dome, 13 Sentinels' checkerboard of stale bins, DOOM's depth pass). vka_draw.c rp_begin calls this before a pass with a depth image
// when DM_VK_LRZ_TOUCH!=0 (live, default 0):
//   0 = off
//   1 = on a depth-buffer switch (prev != cur), write 1 texel back to prev and, if the new pass loads cur, read 1 texel from cur (stage-scoped barriers)
//   2 = also read 1 texel from cur on same-depth LOAD_OP_LOAD passes
// The image switched away from is kept to this submission (its last fence) so the copy never meets a freed image
static void lrz_copy(VkCommandBuffer cb, vka_img *im, int write) {
    if (!im || !im->img || !(im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || im->samples > 1) return;   // (a multisampled image cannot be copied to a buffer)
    vka_span s; if (!vka_scratch(16, 16, &s)) return;
    VkBufferImageCopy c = {s.off, 0, 0, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, {0, 0, 0}, {1, 1, 1}};
    vka_barrier_stages(cb, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    vk.vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, s.buf, 1, &c);
    if (write) {
        vka_barrier_stages(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        vk.vkCmdCopyBufferToImage(cb, s.buf, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);   // the same texel back: unchanged
    }
    vka_barrier_stages(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
}
void vka_lrz_touch(VkCommandBuffer cb, vka_img *cur, int loads, int mode) {
    vka_img *prev = NULL;
    pthread_mutex_lock(&g_tmu);
    if (g_lrz_prev && g_lrz_prev != cur) { prev = g_lrz_prev; prev->last_fence = vto_retire_fence(prev->last_fence, g_recorded_fence); }   // this recording, not another fence after it
    g_lrz_prev = cur;
    pthread_mutex_unlock(&g_tmu);
    if (prev) { lrz_copy(cb, prev, 1); if (loads) lrz_copy(cb, cur, 0); }
    else if (loads && mode >= 2) lrz_copy(cb, cur, 0);
}


// ---------- Soft textures (vka_soft.h; profile tex_soft) ----------
// How many of the finest levels a soft texture leaves out: DM_VK_TEX_SOFT_LEVELS (live, 1 by default, 1 to 3), leaving at least two levels. Each level out quarters what
// is left: 1 keeps a quarter of the texture, 2 a sixteenth. For a game whose textures in use alone overrun memory (Mario Kart World on a 12 GB device: 3.9 GB of images in use)
static uint32_t soft_levels(uint32_t levels) {
    uint32_t n = (uint32_t)VKA_ENV("DM_VK_TEX_SOFT_LEVELS", 1); if (n < 1) n = 1; if (n > 3) n = 3;
    return levels > 2 && n > levels - 2 ? levels - 2 : n;
}
static uint32_t d_levels_of(const tex_t *t) { return t->d.levels ? (uint32_t)t->d.levels : 1; }
// A large block-compressed texture from the game's files (vksoft_candidate, with content from its storage: ST_TRACK / ST_FILL) is an image from texture level 1 (img_create's
// base, the mechanism a sparse texture's left-out levels use): uploads deswizzle texture level image level + base (upload_, upload_mt), views, render targets and copies map
// texture levels through vka_img_lv / vksoft_view, and a view of level 0 starts at level 1 while a copy of level 0 is skipped. What the game sees differently: softer texels
// where level 0 would be sampled, and a size query, an explicit level of detail or a texel fetch with a level in a shader sees the image's numbering (one level lower, half
// the size), as for sparse textures. A copy out of a soft texture, or into its level 0, makes it whole first (soft_harden: a new image from level 0, uploaded from its
// storage, swapped in place as img_own does), and its storage stays whole for every texture made over it from then on. Ported from plumber-racer-2 (MIT, copyright seedds:
// nvn_mtl.m tex_soft, tex_soft_level, soft_harden). Not ported: tex_soft_release / soft_sweep, which give the guest pages only level 0 holds back to the system. On Android
// a texture's pool is placed Vulkan memory once the GPU has an address in it (vka_mem.c): one VkDeviceMemory, committed when allocated, mapped at the pool's address, so
// dropping those pages (madvise) frees nothing; releasing them would take splitting the pool's allocation (open). DM_VK_TEX_SOFT=0 / 1 overrides the profile (live: images made from then on)
static int soft_on(void) {
    int on = VKA_ENV("DM_VK_TEX_SOFT", DM_GAME_TEX_SOFT) != 0;
    static _Atomic int logged; if (on && !atomic_exchange(&logged, 1)) VLOG("soft textures: large block-compressed textures from the game's files kept without their finest level (profile tex_soft; DM_VK_TEX_SOFT=0 turns it off)");
    return on;
}
static int soft_want(const tex_t *t, const vka_fmt *f, int mode) {   // caller holds g_tmu
    if (mode != ST_TRACK && mode != ST_FILL) return 0;
    const nvn_texdesc *d = &t->d;
    vksoft_tex c = {(uint32_t)d->width, (uint32_t)d->height, (uint32_t)d->levels, d->samples > 1 ? (uint32_t)d->samples : 1, f->bw, t->has_layout, t->mem != NULL,
                    d->target == NVN_TEXTURE_TARGET_2D || d->target == NVN_TEXTURE_TARGET_2D_ARRAY, t->pool && pool_sparse(t->pool),
                    (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) != 0};
    return f->kind < 3 && vksoft_candidate(&c) && !vksoft_has(&g_soft_hard, (uint64_t)(uintptr_t)t->mem) && soft_on();
}
static void soft_line(char *b, size_t n) {   // caller holds g_tmu
    snprintf(b, n, "soft textures: %llu now without their finest level, %.1f MiB of storage left out of their images (%llu made, %llu made whole again: the game copied from them)",
             (unsigned long long)g_soft_n, g_soft_bytes / 1048576.0, (unsigned long long)g_soft_made, (unsigned long long)g_soft_whole);
}
static void soft_note(vka_img *im, const tex_t *t) {   // a new soft image (caller holds g_tmu)
    if (!im->base) return;   // (img_create_ starts it at 0 when it could not; DM_VK_TEX_SOFT_LEVELS may start it at 2 or 3)
    im->soft = 1; im->soft_saved = vksoft_saved(nvn_tex_level_offset(&t->d, im->base ? im->base : 1), im->layers);
    g_soft_n++; g_soft_bytes += im->soft_saved; g_soft_made++;
    if (g_soft_made <= 4) VLOG("soft texture serial %llu %ux%u layers %u levels %u format %#x: an image of its levels %u-%u (%.1f MiB of storage left out)", (unsigned long long)t->serial,
                               t->d.width, t->d.height, im->layers, t->d.levels, t->d.format, im->base, t->d.levels - 1, im->soft_saved / 1048576.0);
    if (!(g_soft_made & (g_soft_made - 1)) || !(g_soft_made % 1024)) { char b[300]; soft_line(b, sizeof b); VLOG("%s", b); }   // (1, 2, 4, ... and every 1024th; the ctl stats print it too)
}
void vka_tex_soft_stats(char *b, size_t n) { pthread_mutex_lock(&g_tmu); soft_line(b, n); pthread_mutex_unlock(&g_tmu); }

// ---------- Where the image memory goes (diagnostic, the ctl stats) ----------
// The live images by content and by why the cache keeps them (vktl_evictable's reasons), and the largest ones: for a game whose images in use overrun memory (Mario Kart World,
// 3.9 GB on a 12 GB device) this says which lever helps - smaller texture assets (soft textures, compressed or resized), render targets (resolution), or images kept by a rule
static int g_psi_shrink;    // the pressure policy is pressed past its shrink mark at the last update: GPU-written images may go too (vktl_evictable)
static int g_img_pinned;    // DM_VK_IMG_LIMIT_MB is set: the pinned limit replaces the policy's rule, its working set and its guard (vktl_ws_active)
// The texture cache's switches (vka_texlimit.h): DM_VK_IMG_RESERVE_MB picks the RAM reserve's rule, DM_VK_IMG_PSI the pressure policy (and, as hold= / ease= / shrink= options, the three marks of its thresholds)
static vktl_cfg img_cfg(void) {
    vktl_cfg c = vktl_cfg_default();
    c.mb = VKA_ENV("DM_VK_IMG_RESERVE_MB", 0);
    c.psi = VKA_ENV("DM_VK_IMG_PSI", 1);
    c.hold = VKA_ENV_OPT("DM_VK_IMG_PSI", "hold", VKTL_PSI_HOLD);
    c.ease = VKA_ENV_OPT("DM_VK_IMG_PSI", "ease", VKTL_PSI_EASE);
    c.shrink = VKA_ENV_OPT("DM_VK_IMG_PSI", "shrink", VKTL_PSI_SHRINK);
    return vktl_cfg_check(c);   // (vktl_cfg_check: a hold mark at or under the ease mark flaps, so the defaults fill in for it)
}
enum { IK_GPU, IK_ZERO_SHARED, IK_BC, IK_RAW, IK_SPARSE, IK_CLEARED, IK_N };
static const char *const ik_name[IK_N] = {"GPU-written", "zero-shared, not yet written", "from storage, block-compressed", "from storage, uncompressed", "sparse", "cleared, never written"};
enum { IR_HELD, IR_NEW, IR_FENCE, IR_RECENT, IR_WS, IR_GPU_GRACE, IR_GPU_ONCE, IR_EVICTABLE, IR_N };
static const char *const ir_name[IR_N] = {"held", "never used", "GPU not done", "used in the last 2 frames", "in the working set", "GPU-written, kept", "GPU-drawn once, kept under pressure", "evictable"};
// DM_VK_IMG_GPU_ONCE (live, default 1 behind a default gate, env_switches.tsv): under memory pressure only a GPU-written image the game redraws may go (vktl_gpu_redrawn); 0 = any unused for VKTL_GPU_FRAMES, as before.
// A level child's content is its parent's image, so the parent's writes count (a draw into the parent does not stamp the child). A GL texture's image (gl_ahb) keeps the age
// rule: its content is GL's AHardwareBuffer, which outlives the import, so the image made again from it (img_create_gl) loses nothing
static int gpu_once_guard(void) { return VKA_ENV("DM_VK_IMG_GPU_ONCE", 1) != 0; }
static int gpu_allow(const vka_img *im, int guard) { const vka_img *w = im->par ? im->par : im; return vktl_gpu_allow(g_psi_shrink, guard && !im->gl_ahb, im->last_frame, w->wr_last, w->wr_run); }
_Thread_local int t_no_wr_stamp;   // set around a vka_img_written that is not a GPU write of this frame (write_tex: a bindless slot written), so no redraw is counted
static uint64_t g_gpu_ev_n, g_gpu_ev_b, g_gpu_once_b; static int g_gpu_once_n;   // GPU-written images evicted (since start); drawn-once ones the last pressed prune kept (vka_tex_prune_locked)
static int img_kind(const vka_img *im) {
    if (im->gpu_owned) return IK_GPU;
    if (im->m.z) return IK_ZERO_SHARED;
    if (im->mode == ST_SPARSE || im->rs) return IK_SPARSE;
    if (im->mode == ST_TRACK || im->mode == ST_FILL) return im->f.bw > 1 ? IK_BC : IK_RAW;
    return IK_CLEARED;
}
// Whether the prune would skip this image for the working set, with the switches in force: what makes IR_WS (vktl_skip_ws, the same predicate the prune loop calls)
static int ws_kept(uint64_t cur, uint64_t last) { vktl_cfg c = img_cfg(); return vktl_skip_ws(&c, g_img_pinned > 0, cur, last); }
static int img_keep_reason(const vka_img *im, uint64_t cur, uint64_t done, int ws) {   // ws: vktl_skip_ws says this image is the working set
    if (im->holds) return IR_HELD;
    if (!im->last_frame || cur <= im->last_frame) return IR_NEW;
    if (im->last_fence && done < im->last_fence) return IR_FENCE;
    uint64_t age = cur - im->last_frame;
    if (age < VKTL_KEEP_FRAMES) return IR_RECENT;
    if (ws) return IR_WS;
    if (im->gpu_owned && !(g_psi_shrink && age >= VKTL_GPU_FRAMES)) return IR_GPU_GRACE;
    if (im->gpu_owned && !gpu_allow(im, gpu_once_guard())) return IR_GPU_ONCE;
    return IR_EVICTABLE;
}
void vka_tex_kind_log(void) {
    pthread_mutex_lock(&g_tmu);
    uint64_t cur = vka_frame(), done = vka_done(), kb[IK_N] = {0}, rb[IR_N] = {0}, kr[IK_N][IR_N] = {{0}}, soft_b = 0, bc_big = 0;
    int kn[IK_N] = {0}, rn[IR_N] = {0}, soft_n = 0;
    enum { TOP = 16 }; vka_img *top[TOP]; int nt = 0;
    for (int i = 0; i < g_nlive; i++) {
        vka_img *im = g_live[i]; int k = img_kind(im), r = img_keep_reason(im, cur, done, ws_kept(cur, im->last_frame));
        kb[k] += im->bytes; kn[k]++; rb[r] += im->bytes; rn[r]++; kr[k][r] += im->bytes;
        if (im->soft) { soft_n++; soft_b += im->bytes; } else if (k == IK_BC && im->bytes >= 4 * 1048576ull) bc_big += im->bytes;
        int j = nt < TOP ? nt++ : TOP; if (j == TOP) { if (im->bytes <= top[TOP - 1]->bytes) continue; j = TOP - 1; }
        while (j > 0 && top[j - 1]->bytes < im->bytes) { top[j] = top[j - 1]; j--; }
        top[j] = im;
    }
    char b[1600]; size_t l = (size_t)snprintf(b, sizeof b, "ctl: images by content, frame %llu:", (unsigned long long)cur);
    for (int k = 0; k < IK_N && l < sizeof b; k++) {
        if (!kn[k]) continue;
        l += (size_t)snprintf(b + l, sizeof b - l, " %s %.0f MiB (%d;", ik_name[k], kb[k] / 1048576.0, kn[k]);
        for (int r = 0; r < IR_N && l < sizeof b; r++) if (kr[k][r]) l += (size_t)snprintf(b + l, sizeof b - l, " %s %.0f", ir_name[r], kr[k][r] / 1048576.0);
        if (l < sizeof b) l += (size_t)snprintf(b + l, sizeof b - l, ");");
    }
    VLOG("%s", b);
    l = (size_t)snprintf(b, sizeof b, "ctl: images by why they stay:");
    for (int r = 0; r < IR_N && l < sizeof b; r++) l += (size_t)snprintf(b + l, sizeof b - l, " %s %.0f MiB (%d);", ir_name[r], rb[r] / 1048576.0, rn[r]);
    if (l < sizeof b) snprintf(b + l, sizeof b - l, " soft textures %.0f MiB (%d); block-compressed from storage, 4 MiB or more and not soft, %.0f MiB", soft_b / 1048576.0, soft_n, bc_big / 1048576.0);
    VLOG("%s", b);
    for (int i = 0; i < nt; i++) {
        vka_img *im = top[i];
        VLOG("ctl: image %d: serial %llu %ux%ux%u layers %u levels %u (from %u) format %#x vk %d samples %u, %.1f MiB, %s, %s (last used %lld frames ago), %d holds, sampled by %u draws%s%s",
             i + 1, (unsigned long long)im->serial, im->w, im->h, im->depth, im->layers, im->levels, im->base, im->d.format, (int)im->f.vk, im->samples, im->bytes / 1048576.0,
             ik_name[img_kind(im)], ir_name[img_keep_reason(im, cur, done, ws_kept(cur, im->last_frame))], im->last_frame ? (long long)(cur - im->last_frame) : -1LL, im->holds, im->nsamp,
             im->soft ? ", soft" : "", im->is_video ? ", video" : "");
    }
    pthread_mutex_unlock(&g_tmu);
}
// The image of a soft texture made again from level 0 and uploaded whole from its storage, swapped in place (every serial and view that shares it follows; the texture IDs
// that name it are written again); the old image goes after the submission being recorded, or once its holders let it go. Caller holds nvn_pool_use and g_tmu; 1 = whole
static int soft_harden(vka_img *im, VkCommandBuffer cb, const char *why) {
    if (!im->soft) return 1;
    vksoft_add(&g_soft_hard, (uint64_t)(uintptr_t)im->mem);   // (textures made over this storage from now on are whole)
    if (img_pool_dead(im)) { static _Atomic int k; if (atomic_fetch_add(&k, 1) < 4) VRED("soft texture serial %llu %ux%u format %#x: %s, but its pool was finalized: its finest level cannot be read again (that copy of it is skipped)",
                                                                                   (unsigned long long)im->serial, im->d.width, im->d.height, im->d.format, why); return 0; }
    tex_t t = {0}; t.serial = im->serial; t.mem = (uint8_t *)im->mem; t.d = im->d; t.L = im->L;
    VkCommandBuffer ucb = !vka_scr_up && cb && cb == vka_rp_cb() ? vka_up_begin() : VK_NULL_HANDLE, rc = ucb ? ucb : cb;
    vka_img *n = rc ? img_create(&t, &im->f, 0) : NULL;
    if (!n) { if (ucb) vka_up_end();
        static _Atomic int k; if (atomic_fetch_add(&k, 1) < 4) VRED("soft texture serial %llu %ux%u format %#x: %s, but no whole image was made%s: its finest level stays out (that copy of it is skipped)",
                                                                  (unsigned long long)im->serial, im->d.width, im->d.height, im->d.format, why, rc ? "" : " (no command buffer)");
        return 0; }
    if (im->gpu_owned) { static _Atomic int k; if (atomic_fetch_add(&k, 1) < 4) VRED("soft texture serial %llu: %s after the GPU wrote it: made whole from its storage, which does not hold those writes (open)", (unsigned long long)im->serial, why); }
    VkImage oi = im->img; vka_imem om = im->m; void *ov = im->views; uint64_t ob = im->bytes; uint32_t ow = im->w, oh = im->h;
    im->img = n->img; im->m = n->m; im->views = NULL; im->usage = n->usage; im->bytes = n->bytes; im->w = n->w; im->h = n->h; im->levels = n->levels; im->base = 0;
    im->cflags = n->cflags; im->nvf = n->nvf; memcpy(im->vf, n->vf, sizeof im->vf); im->fl = n->fl; im->pool_fit = n->pool_fit;   // (the new image's format list, as img_storage_upgrade takes it)
    n->img = oi; n->m = om; n->views = ov; n->bytes = 0; g_img_bytes -= ob;
    if (im->holds) { n->zold = im->zold; im->zold = n; }   // (a holder may read im->img unlocked: the old image stays until it lets go, vka_tex_drop)
    else vka_after(vka_fence_last() + 1, img_destroy, n);   // (after the submission being recorded, which may hold commands that read it)
    im->soft = 0; g_soft_n--; g_soft_bytes -= im->soft_saved; g_soft_whole++;
    atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release);
    unsigned nid = redirty_ids(im);
    vka_img_barrier(rc, im->img, im->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    if (im->track) upload_tracked(im, &t, rc); else upload_fill(im, &t, rc);
    VkCommandBuffer ec = vka_up_cur(rc); if (ec) vka_barrier(ec);
    if (ucb) { vka_up_point(vka_up_cur(ucb)); vka_up_end(); }
    if (g_soft_whole <= 4 || !(g_soft_whole & (g_soft_whole - 1)))
        VLOG("soft texture serial %llu %ux%u layers %u format %#x: %s: made whole (%ux%u → %ux%u, %.1f → %.1f MiB, %u texture IDs written again; %llu so far)", (unsigned long long)im->serial,
             im->d.width, im->d.height, im->layers, im->d.format, why, ow, oh, im->w, im->h, ob / 1048576.0, im->bytes / 1048576.0, nid, (unsigned long long)g_soft_whole);
    return 1;
}
void vka_tex_soft_copy(vka_img *im, int dst_level, VkCommandBuffer cb) {
    if (!im || !im->soft || dst_level > 0) return;   // (soft changes on the recording thread only; a copy into level 1 or coarser goes into the image's levels: vka_img_lv)
    nvn_pool_use(1); pthread_mutex_lock(&g_tmu);   // (the upload reads guest storage: no pool is finalized under it; taken before g_tmu, as vka_tex_prepare does)
    soft_harden(im, cb, dst_level < 0 ? "the game copies from it" : "the game copies into its finest level");
    pthread_mutex_unlock(&g_tmu); nvn_pool_use(0);
}

// The content a new image of t starts with (storage_mode), decided before the image is made (vka_tex_get: a zero-shared image is made only for ST_ZERO)

// subregion dirty tracking for BC alias sync (avoids copying an entire multi-MiB atlas like UE4's RVT physical pool when only one tile was written)
typedef struct { uint32_t lv, l0, nl, x, y, w, h; } bc_rect;
typedef struct { vka_img *im; uint8_t full, nrect; bc_rect r[8]; } bc_ent;
static bc_ent g_bc_sync[64];
static _Atomic int g_nbc_sync;   // atomic: draws test it without g_tmu (vka_tex_bc_sync_any_pending)
static void bc_cancel_locked(vka_img *im) {   // caller holds g_tmu: the forced free in vka_tex_drop_pool drops the queue's reference
    for (int i = 0; i < g_nbc_sync; i++) if (g_bc_sync[i].im == im) g_bc_sync[i].im = NULL;
}
static int bc_alias_match(const vka_img *src, const vka_img *dst) {
    if (!src || !dst || src == dst || !src->mem || src->mem != dst->mem) return 0;
    if (compressed(&src->f) || !compressed(&dst->f) || src->f.bpb != dst->f.bpb) return 0;
    if (src->levels != dst->levels || src->layers != dst->layers) return 0;
    uint32_t bw = (dst->w + dst->f.bw - 1) / dst->f.bw, bh = (dst->h + dst->f.bh - 1) / dst->f.bh;
    return src->w == bw && src->h == bh;
}
// which queued BC alias writes a draw or dispatch reads (PR #824)
static int bc_sync_src_matches_read_locked(vka_img *src, int id) {
    const treg_ent *te = treg_lookup(id);
    if (id <= 0 || !te->t.serial || te->t.mem != src->mem || treg_dead(id, te)) return 0;
    smap_ent *e = map_get(te->t.serial);
    return e && e->im && e->im->inited && !img_pool_dead(e->im) && bc_alias_match(src, e->im);
}
static int bc_sync_src_matches_reads_locked(vka_img *src, const int *ids, int n) {
    for (int i = 0; i < n; i++) if (bc_sync_src_matches_read_locked(src, ids[i])) return 1;
    return 0;
}
// A queued image that is one of the open render pass's colour targets (keep: R.cim, compared by the image that holds the memory) stays queued until the pass ends:
// a draw that samples its block-compressed view would otherwise end the pass, the target be queued again when the pass begins again, and the next draw end it again
static int bc_sync_kept_locked(const vka_img *src, vka_img *const *keep, int nkeep) {
    for (int i = 0; i < nkeep; i++) { const vka_img *k = keep[i]; while (k && k->par) k = k->par; if (k == src) return 1; }
    return 0;
}
int vka_tex_bc_sync_any_pending(void) { return atomic_load_explicit(&g_nbc_sync, memory_order_relaxed) != 0; }

static void bc_sync_queue_rect_locked(vka_img *src, const bc_rect *rc) {
    if (!src || compressed(&src->f) || !src->mem || !src->refs) return;   // !refs: an image dropped during the pass is not queued
    for (int i = 0; i < g_nbc_sync; i++) if (g_bc_sync[i].im == src) {
        if (!rc) { g_bc_sync[i].full = 1; return; }
        if (g_bc_sync[i].full) return;
        for (uint8_t k = 0; k < g_bc_sync[i].nrect; k++) {
            const bc_rect *e = &g_bc_sync[i].r[k];
            if (e->lv == rc->lv && e->l0 == rc->l0 && e->nl == rc->nl && e->x <= rc->x && e->y <= rc->y && e->x + e->w >= rc->x + rc->w && e->y + e->h >= rc->y + rc->h) return;
        }
        if (g_bc_sync[i].nrect < 8) g_bc_sync[i].r[g_bc_sync[i].nrect++] = *rc;
        else g_bc_sync[i].full = 1;
        return;
    }
    if (g_nbc_sync >= 64) { static _Atomic int full; if (!atomic_exchange(&full, 1)) VRED("bc alias sync: more than 64 images wait for a copy into their block-compressed alias; the rest are skipped until the queue drains"); return; }
    int has_dst = 0, lk;
    for (vka_img *o = live_first(src->mem, &lk); o; o = live_next(o, src->mem, &lk))
        if (bc_alias_match(src, o)) { has_dst = 1; break; }
    if (!has_dst) return;
    src->refs++;
    bc_ent *en = &g_bc_sync[g_nbc_sync++];
    en->im = src;
    if (rc) { en->full = 0; en->nrect = 1; en->r[0] = *rc; }
    else { en->full = 1; en->nrect = 0; }
}
static void bc_sync_queue_locked(vka_img *src) { bc_sync_queue_rect_locked(src, NULL); }
// the queued BC alias writes copied, all at submission start or those a read needs (PR #824)
void bc_sync_flush_locked(VkCommandBuffer cb, const int *ids, int nids, vka_img *const *keep, int nkeep, const char *where) {
    if (!g_nbc_sync || !cb) return;
    int any_bc = 0, nk = 0;
    for (int i = 0; i < g_nbc_sync; i++) {
        bc_ent ent = g_bc_sync[i];   // dirty-rect BC alias sync entry
        vka_img *src = ent.im;
        if (!src) continue;   // cancelled by bc_cancel_locked (its pool was dropped)
        if (nids && (bc_sync_kept_locked(src, keep, nkeep) || !bc_sync_src_matches_reads_locked(src, ids, nids))) { g_bc_sync[nk++] = ent; continue; }
        if (src->inited && !img_pool_dead(src) && src->mem) {
            int lk_bc; for (vka_img *dst = live_first(src->mem, &lk_bc); dst; dst = live_next(dst, src->mem, &lk_bc)) {
                if (!dst->inited || img_pool_dead(dst) || !bc_alias_match(src, dst)) continue;
                if (!any_bc) { vka_barrier(cb); any_bc = 1; }
                VkImageCopy reg[16]; uint32_t nreg = 0;
                if (!ent.full && ent.nrect) {   // copy only the updated subrects (e.g. RVT page tiles)
                    for (uint8_t k = 0; k < ent.nrect && nreg < 16; k++) {
                        const bc_rect *rc = &ent.r[k];
                        if (rc->lv >= src->levels || rc->lv >= dst->levels || rc->l0 + rc->nl > src->layers || rc->l0 + rc->nl > dst->layers || !rc->nl) continue;
                        uint32_t sw = src->w >> rc->lv ? src->w >> rc->lv : 1, sh = src->h >> rc->lv ? src->h >> rc->lv : 1;
                        uint32_t dw = dst->w >> rc->lv ? dst->w >> rc->lv : 1, dh = dst->h >> rc->lv ? dst->h >> rc->lv : 1;
                        if (sw != (dw + dst->f.bw - 1) / dst->f.bw || sh != (dh + dst->f.bh - 1) / dst->f.bh) continue;
                        if (rc->x >= sw || rc->y >= sh || !rc->w || !rc->h) continue;
                        uint32_t rw = rc->w, rh = rc->h;
                        if (rc->x + rw > sw) rw = sw - rc->x;
                        if (rc->y + rh > sh) rh = sh - rc->y;
                        reg[nreg++] = (VkImageCopy){
                            {src->aspect, rc->lv, rc->l0, rc->nl}, {(int32_t)rc->x, (int32_t)rc->y, 0},
                            {dst->aspect, rc->lv, rc->l0, rc->nl}, {(int32_t)(rc->x * dst->f.bw), (int32_t)(rc->y * dst->f.bh), 0},
                            {rw, rh, 1}
                        };
                    }
                } else {
                    for (uint32_t l = 0; l < src->levels && nreg < 16; l++) {
                        uint32_t sw = src->w >> l ? src->w >> l : 1, sh = src->h >> l ? src->h >> l : 1;
                        uint32_t dw = dst->w >> l ? dst->w >> l : 1, dh = dst->h >> l ? dst->h >> l : 1;
                        if (sw != (dw + dst->f.bw - 1) / dst->f.bw || sh != (dh + dst->f.bh - 1) / dst->f.bh) break;
                        reg[nreg++] = (VkImageCopy){ {src->aspect, l, 0, src->layers}, {0, 0, 0}, {dst->aspect, l, 0, dst->layers}, {0, 0, 0}, {sw, sh, 1} };
                    }
                }
                if (nreg) vk.vkCmdCopyImage(cb, src->img, VK_IMAGE_LAYOUT_GENERAL, dst->img, VK_IMAGE_LAYOUT_GENERAL, nreg, reg);
                dst->gpu_owned = 1; vktl_gpu_wrote(&dst->wr_last, &dst->wr_run, vka_frame()); tf_gpu_wrote_locked(dst);   // (vktl_gpu_redrawn)
                static _Atomic int n_bc;
                if (atomic_fetch_add(&n_bc, 1) < 8)
                    VLOG("bc alias sync: %s (%s%u reg) src serial=%llu (%ux%u fmt=%d) -> dst serial=%llu (%ux%u fmt=%d) mem=%p",
                         where ? where : "ordered", !ent.full && ent.nrect ? "rect " : "full ", nreg, (unsigned long long)src->serial, src->w, src->h, src->f.vk,
                         (unsigned long long)dst->serial, dst->w, dst->h, dst->f.vk, (const void *)src->mem);
            }
        }
        unref_locked(src);   // copied, or its alias is gone
    }
    if (any_bc) vka_barrier(cb);
    g_nbc_sync = nk;
}
int vka_tex_bc_sync_reads_pending(const int *ids, int n, vka_img *const *keep, int nkeep) {
    if (!vka_tex_bc_sync_any_pending() || !ids || n <= 0) return 0;
    nvn_pool_use(1);
    pthread_mutex_lock(&g_tmu);
    int pending = 0;
    for (int i = 0; i < g_nbc_sync && !pending; i++)   // (the pass's own targets first: a pointer compare, no registry lookups for them)
        pending = g_bc_sync[i].im && !bc_sync_kept_locked(g_bc_sync[i].im, keep, nkeep) && bc_sync_src_matches_reads_locked(g_bc_sync[i].im, ids, n);
    pthread_mutex_unlock(&g_tmu);
    nvn_pool_use(0);
    return pending;
}
void vka_tex_bc_sync_flush_reads(VkCommandBuffer cb, const int *ids, int n, vka_img *const *keep, int nkeep, const char *where) {
    if (!cb || !ids || n <= 0 || !vka_tex_bc_sync_any_pending()) return;
    nvn_pool_use(1);
    pthread_mutex_lock(&g_tmu);
    bc_sync_flush_locked(cb, ids, n, keep, nkeep, where);
    pthread_mutex_unlock(&g_tmu);
    nvn_pool_use(0);
}
void vka_tex_bc_sync_queue_rect(vka_img *im, uint32_t lv, uint32_t l0, uint32_t nl, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!im || !w || !h || !nl) return;
    if (im->par) { vka_tex_bc_sync_queue_full(im); return; }   // a level child (its callers give the parent's level already): the whole image, as before
    if (im->is_video || compressed(&im->f) || !im->mem) return;
    bc_rect rc = {lv, l0, nl, x, y, w, h};
    pthread_mutex_lock(&g_tmu);
    bc_sync_queue_rect_locked(im, &rc);
    pthread_mutex_unlock(&g_tmu);
}
void vka_tex_bc_sync_queue_full(vka_img *im) {
    if (!im) return;
    while (im->par) im = im->par;
    if (im->is_video || compressed(&im->f) || !im->mem) return;
    pthread_mutex_lock(&g_tmu);
    bc_sync_queue_locked(im);
    pthread_mutex_unlock(&g_tmu);
}

static int first_mode(const tex_t *t, const vka_fmt *f, int cpu, int rule_cpu) {
    int samples = t->d.samples > 1 ? t->d.samples : 1, vpool = t->pool && pool_sparse(t->pool);
    uint64_t seen; uint8_t *c = samples == 1 && t->mem && !vpool ? gw_content(t->mem, t->L.size, &seen) : NULL;   // the content the mode's "holds data" checks look at
    g_tf_first = g_tf_empty = g_tf_rule = g_tf_rkey = 0;   // (texture follow: storage_mode sets them for this texture)
    int mode = samples == 1 ? storage_mode(t, c ? c : t->mem, f, cpu, cpu && rule_cpu, g_first_sampled, g_first_copy_src) : ST_ZERO;   // g_first_copy_src
    free(c);
    return mode;
}
static void img_first_use(vka_img *im, const tex_t *t, VkCommandBuffer cb, int mode) {
    vka_img_barrier(cb, im->img, im->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    im->inited = 1;
    if (im->gl_ahb) return;   // GL interop: GL draws its content (a linear buffer: the layout change keeps its bytes); nothing to clear or upload
    // An image family's image (vka_imgfam.h vkif_heap_use): the allocation is zeroed whole at the first use of any of its images, so no later image, the one that made
    // the allocation included, wipes what another drew; on the console a new description over the storage clears nothing. The image whose use came first takes its
    // content as before but no clear (the bytes are zero, and a family image is uncompressed); a later one keeps the family's bytes (a GPU-only pool's storage holds
    // nothing the CPU wrote: neither the clear nor the fill from storage). Without the buffer to zero it through, an image reaching past the bytes cleared so far is
    // cleared over its own extent
    // (content tracked from storage, ST_TRACK / ST_SPARSE, is uploaded as before, after the zeroing when its use is the first)
    if (im->m.fam && cb) {
        VkBuffer zb; uint64_t zn; int fuse = vka_imem_fam_use(&im->m, &zb, &zn);
        if (fuse == VKIF_USE_ALL) { vk.vkCmdFillBuffer(cb, zb, 0, zn, 0); vka_barrier(cb); }
        if ((fuse == VKIF_USE_KEEP && (mode == ST_ZERO || mode == ST_FILL)) || (fuse == VKIF_USE_ALL && mode == ST_ZERO)) { im->mode = (uint8_t)mode; g_st_up[mode]++; vka_barrier(cb); return; }
    }
    if (mode != ST_ZERO) im->from_mem = 1;
    im->mode = (uint8_t)mode;
    if (im->rs && mode == ST_ZERO && sparse_gpu(t, &im->f)) { im->vbind = 1; sparse_bind(im, cb, 1); }   // (a GPU-written sparse texture: its tiles bound before the clear below)
    // (an upload into the upload batch may send it and go on in the next one: vka_up_cur is where it ended; NULL: none could be begun after a GPU hang)
    if (mode == ST_TRACK) { im->track = 1; im->span = nvn_dirty_span(t->mem, t->L.size); upload_tracked(im, t, cb); g_st_up[mode]++; if ((cb = vka_up_cur(cb))) vka_barrier(cb); return; }
    if (mode == ST_SPARSE) { im->vtrack = 1; upload_sparse(im, cb, 1); g_st_up[mode]++; if ((cb = vka_up_cur(cb))) vka_barrier(cb); return; }
    if (mode == ST_FILL) { upload_fill(im, t, cb); g_st_up[mode]++; if ((cb = vka_up_cur(cb))) vka_barrier(cb); return; }   // the copy before the draw or copy that reads it
    g_st_up[ST_ZERO]++;
    VkImageSubresourceRange rg = {im->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    if (im->f.kind >= 3) { VkClearDepthStencilValue z = {0, 0}; vk.vkCmdClearDepthStencilImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg); }
    else if (!compressed(&im->f)) { VkClearColorValue z = {{0}}; vk.vkCmdClearColorImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg); }
    else if (t->mem) { im->from_mem = 1; upload_fill(im, t, cb); cb = vka_up_cur(cb); }   // a compressed texture with no data yet: its storage (zeros) is a valid block pattern; Vulkan cannot clear it
    if (cb) vka_barrier(cb);
}

static void img_evict_locked(vka_img *im) {
    if (!im) return;
    redirty_ids(im);
    map_del_im(im);
    im->refs = 1;
    unref_locked(im);
}
// The texture cache's limit (vka_texlimit.h): measured from the device every 60 frames (15 under memory pressure), or DM_VK_IMG_LIMIT_MB. Images over it are evicted least recently
// used first, never one used in this frame or the last, and never one of the working set (the scene's own images, which evicting only makes the next frames upload again); a working
// set larger than the limit stays (logged), as uploading it again every frame costs far more than the memory
static uint64_t g_img_lim, g_lim_frame, g_prune_dry, g_img_ws;   // g_img_ws: the working set at the last limit update (vktl_in ws_bytes)
static vktl_psi g_psi;   // the pressure policy across updates (vktl_psi_update: hysteresis, so a spike does not flap the limit)
static _Atomic int g_psi_pub;   // g_psi.pressed as of the last limit update, for readers without g_tmu (vka_tex_join_mem)
static uint64_t meminfo_kb(const char *buf, const char *key) { const char *p = strstr(buf, key); return p ? strtoull(p + strlen(key), NULL, 10) : 0; }
// /proc/pressure/memory: the share of the last 10 s that some (full: every) task stalled on memory, in percent (-1 = not known). Android's lmkd decides by these, not by MemAvailable
static void psi_read(double *some, double *full) {   // either may be NULL
    if (some) *some = -1;
    if (full) *full = -1;
    int fd = open("/proc/pressure/memory", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char b[256]; ssize_t n = read(fd, b, sizeof b - 1); close(fd);
    if (n <= 0) return;
    b[n] = 0;
    double sv = vktl_psi_field(b, VKTL_PSI_SOME), fv = vktl_psi_field(b, VKTL_PSI_FULL);
    if (some && sv >= 0.0) *some = sv;
    if (full && fv >= 0.0) *full = fv;
}
// The bytes of the images used in the last VKTL_WS_FRAMES frames: what the scene is drawing with, which evicting only makes it upload them again (vktl_pressure_limit)
static uint64_t img_ws_bytes(uint64_t cur_frame) {   // caller holds g_tmu
    if (!cur_frame) return 0;
    uint64_t ws = 0;
    for (int i = 0; i < g_nlive; i++) {
        const vka_img *im = g_live[i];
        if (im->last_frame && cur_frame >= im->last_frame && cur_frame - im->last_frame <= VKTL_WS_FRAMES) ws += im->bytes;
    }
    return ws;
}
// The `image cache pressure` line (DM_VK_MEMLOG img=<seconds>, 0 = off): the numbers the eviction policy decides on, and what it has cost so far. The `ctl stats` line prints the same
// state on demand, so a run needs this only to see it over time
static void img_diag(const vktl_in *in, uint64_t lim, uint64_t imgs, const vktl_cfg *c, int pressed) {   // caller holds g_tmu
    double secs = VKA_ENV_OPT("DM_VK_MEMLOG", "img", 0.0);
    if (secs <= 0) return;
    static uint64_t next; static uint64_t last_n, last_b, last_en, last_eb;
    uint64_t now = now_ns();
    if (now < next) return;
    next = now + (uint64_t)(secs * 1e9);
    double full = -1; if (c->psi) { double some = in->psi_some10; psi_read(&some, &full); }
    VLOG("image cache pressure: limit %.0f MiB, images %.0f MiB (working set %.0f MiB in %d frames), MemAvailable %.0f MiB of %.0f MiB (reserve %.0f), PSI some avg10 %.1f %% / full %.1f %%; %s; since the last line made %llu images (%.0f MiB), evicted %llu (%.0f MiB); GPU-written: evicted %llu (%.0f MiB) since start, drawn once and kept at the last pressed prune %d (%.0f MiB)",
         lim / 1048576.0, imgs / 1048576.0, in->ws_bytes / 1048576.0, VKTL_WS_FRAMES, in->mem_avail / 1048576.0, in->mem_total / 1048576.0, vktl_reserve(in->mem_total, c, pressed) / 1048576.0,
         in->psi_some10 < 0 ? 0 : in->psi_some10, full < 0 ? 0 : full, !c->psi ? "pressure term off (DM_VK_IMG_PSI=0)" : pressed ? "under memory pressure: an eighth of RAM reserved, what is not the working set given back from the shrink mark" : "no memory pressure: the RAM rule",
         (unsigned long long)(g_img_made_n - last_n), (g_img_made_b - last_b) / 1048576.0, (unsigned long long)(g_img_evict_n - last_en), (g_img_evict_b - last_eb) / 1048576.0,
         (unsigned long long)g_gpu_ev_n, g_gpu_ev_b / 1048576.0, g_gpu_once_n, g_gpu_once_b / 1048576.0);
    last_n = g_img_made_n; last_b = g_img_made_b; last_en = g_img_evict_n; last_eb = g_img_evict_b;
}
void vka_tex_cache_stats(char *b, size_t n) {   // the `ctl stats` line's texture-cache state (vka_ctl.c): the same numbers as img_diag, plus the counters since start
    vktl_cfg c = img_cfg();
    pthread_mutex_lock(&g_tmu);
    vktl_in in = {.img_bytes = g_img_bytes + vka_imem_zbytes(), .ws_bytes = g_img_ws};
    int fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) { char buf[2048]; ssize_t r = read(fd, buf, sizeof buf - 1); close(fd);
                   if (r > 0) { buf[r] = 0; in.mem_total = meminfo_kb(buf, "MemTotal:") << 10; in.mem_avail = meminfo_kb(buf, "MemAvailable:") << 10; } }
    double full = -1; if (c.psi) psi_read(&in.psi_some10, &full);
    int pressed = g_psi.pressed;
    snprintf(b, n, "texture cache: limit %.0f MiB, images %.0f MiB in %d (working set %.0f MiB), MemAvailable %.0f of %.0f MiB (reserve %.0f, %s), PSI some avg10 %.1f %% / full %.1f %% (%s); made %llu images (%.0f MiB), evicted %llu (%.0f MiB); GPU-written evicted %llu (%.0f MiB), drawn once kept %d (%.0f MiB)",
             g_img_lim / 1048576.0, in.img_bytes / 1048576.0, g_nlive, g_img_ws / 1048576.0, in.mem_avail / 1048576.0, in.mem_total / 1048576.0,
             vktl_reserve(in.mem_total, &c, pressed) / 1048576.0, c.mb > 0 ? "DM_VK_IMG_RESERVE_MB" : !c.psi ? "an eighth: no pressure term" : pressed ? "an eighth: under pressure" : "a 32nd: no pressure",
             in.psi_some10 < 0 ? 0 : in.psi_some10, full < 0 ? 0 : full, c.psi == 0 ? "pressure term off" : pressed ? "pressed" : "the RAM rule",
             (unsigned long long)g_img_made_n, g_img_made_b / 1048576.0, (unsigned long long)g_img_evict_n, g_img_evict_b / 1048576.0,
             (unsigned long long)g_gpu_ev_n, g_gpu_ev_b / 1048576.0, g_gpu_once_n, g_gpu_once_b / 1048576.0);
    pthread_mutex_unlock(&g_tmu);
}
// The memory a pool join may count on (vka_mem.c join_cap, vka_place.h vkp_join_cap_auto): MemAvailable (*avail), the RAM reserve the texture cache keeps out of it
// (*reserve: vktl_reserve under its switches and pressure state, so a join does not take what the cache leaves for the game and the system), and whether memory is under
// pressure as the cache reads it (*pressed: /proc/pressure/memory some avg10 at or past its hold mark now, or its policy pressed at the last limit update; DM_VK_IMG_PSI=0
// has no pressure term here either). Any thread, without g_tmu; reads /proc, so the caller keeps the answer a while (join_cap: 500 ms)
void vka_tex_join_mem(uint64_t *avail, uint64_t *reserve, int *pressed) {
    vktl_cfg c = img_cfg();
    uint64_t total = 0, av = 0;
    int fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) { char buf[2048]; ssize_t n = read(fd, buf, sizeof buf - 1); close(fd);
                   if (n > 0) { buf[n] = 0; total = meminfo_kb(buf, "MemTotal:") << 10; av = meminfo_kb(buf, "MemAvailable:") << 10; } }
    double some = -1; if (c.psi) psi_read(&some, NULL);
    int p = c.psi && ((some >= 0 && some >= c.hold) || atomic_load_explicit(&g_psi_pub, memory_order_relaxed));
    *avail = av; *reserve = vktl_reserve(total, &c, p); *pressed = p;
}
static void img_limit_update(uint64_t cur_frame) {   // caller holds g_tmu
    vktl_cfg cfg = img_cfg();
    int env = VKA_ENV("DM_VK_IMG_LIMIT_MB", 0);
    g_img_pinned = env > 0;
    if (g_img_lim && cur_frame < g_lim_frame + (g_psi.pressed ? 15 : 60)) return;
    g_lim_frame = cur_frame;
    uint64_t imgs = g_img_bytes + vka_imem_zbytes();
    vktl_in in = {.img_bytes = imgs, .psi_some10 = -1};
    if (env <= 0) {
        int fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) { char buf[2048]; ssize_t n = read(fd, buf, sizeof buf - 1); close(fd);
                       if (n > 0) { buf[n] = 0; in.mem_total = meminfo_kb(buf, "MemTotal:") << 10; in.mem_avail = meminfo_kb(buf, "MemAvailable:") << 10; } }
        // Memory pressure (vktl_pressure_limit): /proc/pressure/memory, read before the limit so the reserve rule and the pressure term decide on the same state
        if (cfg.psi) psi_read(&in.psi_some10, NULL);
        uint32_t heap = V.local_type < V.memp.memoryTypeCount ? V.memp.memoryTypes[V.local_type].heapIndex : 0;
        if (heap < V.memp.memoryHeapCount) in.heap_size = V.memp.memoryHeaps[heap].size;
        static PFN_vkGetPhysicalDeviceMemoryProperties2 gmp2;
        if (V.mem_budget && !gmp2) gmp2 = (PFN_vkGetPhysicalDeviceMemoryProperties2)vk.vkGetInstanceProcAddr(V.inst, "vkGetPhysicalDeviceMemoryProperties2");
        if (V.mem_budget && gmp2 && heap < VK_MAX_MEMORY_HEAPS) {
            VkPhysicalDeviceMemoryBudgetPropertiesEXT bp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
            VkPhysicalDeviceMemoryProperties2 mp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = &bp};
            gmp2(V.pd, &mp); in.heap_budget = bp.heapBudget[heap]; in.heap_usage = bp.heapUsage[heap];
        }
        in.ws_bytes = img_ws_bytes(cur_frame);
    }
    if (env > 0) g_psi.pressed = 0;   // (DM_VK_IMG_LIMIT_MB replaces the limit: pressure is not measured, so its state must not stay pressed: 15-frame updates, no margin)
    int was = g_psi.pressed, pressed = env <= 0 ? vktl_psi_update(&g_psi, &cfg, in.psi_some10, in.mem_total, in.mem_avail) : 0;
    uint64_t lim = env > 0 ? (uint64_t)env << 20 : vktl_limit(&in, &cfg, pressed), old = g_img_lim;
    // The state vktl_pressure_limit gives RAM back in, and so the one vktl_evictable may take a GPU-written image in: the policy's own shrink mark, not a literal. With the
    // pressure term off there is no such state, so the gate stays shut, as the build before this rule had it
    g_psi_shrink = env <= 0 && cfg.psi == 1 && pressed && in.psi_some10 >= cfg.shrink;
    atomic_store_explicit(&g_psi_pub, pressed, memory_order_relaxed);
    if (pressed != was) {
        static _Atomic int np;
        if (atomic_fetch_add(&np, 1) < 32) VLOG("image cache: memory pressure %.1f %% (some avg10): %s, limit %llu MiB, images %.0f MiB (working set %.0f MiB, MemAvailable %.0f MiB, reserve %.0f MiB)", in.psi_some10 < 0 ? 0 : in.psi_some10,
                                                 pressed ? (in.psi_some10 >= cfg.shrink ? "shrinking" : "holding") : "eased, the RAM rule again", (unsigned long long)(lim >> 20), imgs / 1048576.0,
                                                 in.ws_bytes / 1048576.0, in.mem_avail / 1048576.0, vktl_reserve(in.mem_total, &cfg, pressed) / 1048576.0);
    }
    g_img_lim = lim; g_img_ws = in.ws_bytes;
    uint64_t d = lim > old ? lim - old : old - lim;
    static _Atomic int nl;
    if ((!old || d >= 512 * VKTL_MIB) && atomic_fetch_add(&nl, 1) < 16) {
        if (env > 0) VLOG("image cache limit %llu MiB (DM_VK_IMG_LIMIT_MB; images %.0f MiB)", (unsigned long long)(lim >> 20), imgs / 1048576.0);
        else VLOG("image cache limit %llu MiB: images %.0f MiB, MemTotal %.0f MiB, MemAvailable %.0f MiB (reserve %.0f), image heap %.0f MiB, budget %.0f MiB, usage %.0f MiB%s",
                  (unsigned long long)(lim >> 20), imgs / 1048576.0, in.mem_total / 1048576.0, in.mem_avail / 1048576.0, vktl_reserve(in.mem_total, &cfg, pressed) / 1048576.0,
                  in.heap_size / 1048576.0, in.heap_budget / 1048576.0, in.heap_usage / 1048576.0, V.mem_budget ? "" : " (no VK_EXT_memory_budget)");
    }
    img_diag(&in, lim, imgs, &cfg, pressed);
}
typedef struct { vka_img *im; uint64_t last; int gpu; } prune_ent;
static int prune_cmp(const void *a, const void *b) { const prune_ent *x = a, *y = b; return vktl_order(x->gpu, x->last, y->gpu, y->last); }
static void img_dead_sweep_locked(uint64_t cur_frame);   // dead GPU-written images (below gpb_tex_release)
void vka_tex_prune_locked(void) {
    uint64_t cur_frame = vka_frame();
    if (!cur_frame) return;
    img_dead_sweep_locked(cur_frame);   // before the limit: dead render targets go whatever the cache's size
    vktl_cfg cfg = img_cfg();
    img_limit_update(cur_frame);
    int pressed = g_psi.pressed;
    uint64_t limit_bytes = g_img_lim, total_bytes = g_img_bytes + vka_imem_zbytes();
    // DM_VK_PRUNE_MS=<ms> (0, the default: all at once): the most replay-thread time a frame gives to evictions. A prune takes the cache from its limit down a sixteenth,
    // about 900 images in Mario Kart World at a 2300 MiB limit, and that took 0.8-1.2 s in one frame on Turnip (Adreno 740; each race lap met one). With a budget the
    // evictions go on in the next frames (g_prune_more) until the target is reached; the cache is over its limit by what was made meanwhile
    static uint64_t prune_frame, prune_ns; static int g_prune_more;
    uint64_t budget_ns = (uint64_t)VKA_ENV("DM_VK_PRUNE_MS", 0) * 1000000ull, t_prune = 0;
    if (!budget_ns) g_prune_more = 0;
    if (!vktl_prune_due(total_bytes, limit_bytes, vktl_target(limit_bytes, g_img_ws, &cfg, pressed), g_prune_more)) { g_prune_more = 0; return; }
    if (g_prune_dry == cur_frame) return;   // (dry: this frame had nothing to evict; a miss after it finds nothing new)
    if (budget_ns) {
        if (prune_frame != cur_frame) { prune_frame = cur_frame; prune_ns = 0; }
        if (prune_ns >= budget_ns) return;
        t_prune = now_ns();
    }
    static prune_ent *c; static int ccap; int nc = 0;
    if (ccap < g_nlive) { ccap = g_nlive + 256; c = realloc(c, (size_t)ccap * sizeof *c); }
    uint64_t done_fence = vka_done(); int video = dm_movie_playing();
    // A texture a shader reads only through the pool (a bindless handle from a record in a storage buffer: Ocarina of Time's lightmaps) is never bound by a draw,
    // so its last_frame does not move: evicting it rewrote its slot (redirty_ids), write_tex made it again at the next submission, and the cache evicted and
    // remade thousands of images a second (Turnip under 1 fps, a crash in Qualcomm's driver). An image a live pool slot names is in use: it stays, and a working
    // set over the limit is kept (logged below). Only with DM_VK_EAGER_TEX=1 (default 0): without it no image is made for a slot alone, so nothing to keep
    int pool_keep = VKA_ENV("DM_VK_EAGER_TEX", 0), npool = 0;
    if (pool_keep)
        for (int id = 0; id < g_ntreg; id++) {
            const treg_ent *te = treg_at(id);
            if (!te->t.serial || (te->t.pool && te->pgen && !nvn_pool_registration_live(&te->t, te->pgen))) continue;   // (a finalized pool's slot has the null view: treg_dead)
            smap_ent *se = map_get(te->t.serial);
            if (se && se->im && se->im->pool_frame != cur_frame) { se->im->pool_frame = cur_frame; npool++; }
        }
    uint64_t gpu_kept = 0, once_b = 0; int ngpu_kept = 0, once_n = 0, guard = gpu_once_guard();
    // The shipped pressure policy (DM_VK_IMG_PSI=1) also keeps the working set out of the candidates: the target is never under it, but the array order is the LRU order and
    // a GPU-only image is protected for 120 frames, so the oldest candidate can be one the scene used 3 frames ago (and g_img_ws is up to 60 frames stale). With the pressure
    // term off (DM_VK_IMG_PSI=0) there is none of that: the cache is the build before this rule. A pinned limit replaces the rule, and this guard with it
    int pinned = g_img_pinned > 0;
    for (int i = 0; i < g_nlive; i++) {
        vka_img *im = g_live[i];
        if (pool_keep && im->pool_frame == cur_frame) continue;
        if (im->nkids) continue;   // (a level child's parent: its children see its image)
        if (vktl_skip_ws(&cfg, pinned, cur_frame, im->last_frame)) continue;
        // + rw_pend + cpu_dirty: a texture the game only writes (WriteTexels, no draw for two frames) has region writes or a whole redo upload queued
        // that hold/need the image; evicted, it was freed at once and the next prepare copied into, and released, whatever had taken its memory since (vka.h rw_pend; found after DM_RES_SCALE's first device run)
        // a GPU-written image goes through the pressure door only if the game redraws it (gpu_allow); one the door would take but drawn once is counted
        int hold = im->holds + (int)im->rw_pend + im->cpu_dirty, vid = im->is_video && video, fen = im->last_fence && done_fence < im->last_fence;
        if (vktl_evictable(cur_frame, im->last_frame, hold, im->gpu_owned, vid, fen, im->gpu_owned && gpu_allow(im, guard)))
            c[nc++] = (prune_ent){im, im->last_frame, im->gpu_owned != 0};
        else if (im->gpu_owned) {
            gpu_kept += im->bytes; ngpu_kept++;
            if (g_psi_shrink && vktl_evictable(cur_frame, im->last_frame, hold, 1, vid, fen, 1)) { once_b += im->bytes; once_n++; }
        }
    }
    if (g_psi_shrink) {   // what the guard kept at this pressed prune (the ctl stats and DM_VK_MEMLOG img lines)
        g_gpu_once_n = once_n; g_gpu_once_b = once_b;
        static _Atomic int nk;
        if (once_n && atomic_fetch_add(&nk, 1) < 8) VLOG("image cache: under memory pressure, %d GPU-written images the game drew once (%.1f MiB) kept: made again they would come back empty (DM_VK_IMG_GPU_ONCE)", once_n, once_b / 1048576.0);
    }
    qsort(c, (size_t)nc, sizeof *c, prune_cmp);
    uint64_t target = vktl_target(limit_bytes, g_img_ws, &cfg, pressed), bytes_freed = 0; int pruned = 0;
    // An eviction is whole images, so one of them can cross what the target respects: refused when what would be left is under what the policy keeps. A zero-shared image
    // (im->bytes 0, its bytes the shared allocation's, counted once in total_bytes and released with the last image of its create info) is not predicted here: it is never
    // in the working set either (that exclusion ran above), and the working set is what this guard protects. The prerequisite is vktl_sub's: a lone image is the whole cache
    uint64_t last_age = 0;
    int cut = 0;
    for (int k = 0; k < nc && total_bytes > target; k++) {
        if (budget_ns && vktl_budget_spent(budget_ns, k, prune_ns + (now_ns() - t_prune))) { cut = 1; break; }
        if (vktl_guard_ws(&cfg, pinned, total_bytes, (uint64_t)c[k].im->bytes, g_img_ws)) continue;
        uint64_t before = g_img_bytes + vka_imem_zbytes();
        if (c[k].gpu) {   // (only under hard memory pressure: the image comes back empty, so say so)
            static _Atomic int ng;
            if (atomic_fetch_add(&ng, 1) < 8) VRED("image cache: GPU-written image serial %llu %ux%u format %#x evicted under memory pressure: it is made again empty when the game uses it",
                                                   (unsigned long long)c[k].im->serial, c[k].im->w, c[k].im->h, c[k].im->d.format);
        }
        img_evict_locked(c[k].im);
        uint64_t after = g_img_bytes + vka_imem_zbytes(), b = before > after ? before - after : 0;
        if (c[k].gpu) { g_gpu_ev_n++; g_gpu_ev_b += b; }
        pruned++; bytes_freed += b; total_bytes = after; last_age = cur_frame - c[k].last;   // (skipped candidates break the array's order: not c[pruned - 1])
    }
    if (budget_ns) { prune_ns += now_ns() - t_prune; g_prune_more = cut; }
    g_img_evict_n += (uint64_t)pruned; g_img_evict_b += bytes_freed;
    if (pruned) {
        static _Atomic int n; static int was_cut;   // (a prune spread over frames is one line, its first)
        int quiet = was_cut; was_cut = cut;
        if (!quiet && atomic_fetch_add(&n, 1) < 128)
            VLOG("image cache pruned: evicted %d images unused for %llu+ frames (%.1f MiB freed, %d live remaining, %.1f MiB, limit %.0f MiB)%s",
                 pruned, (unsigned long long)last_age, bytes_freed / 1048576.0, g_nlive, total_bytes / 1048576.0, limit_bytes / 1048576.0,
                 cut ? "; the frame's budget is spent, the rest in the next frames (DM_VK_PRUNE_MS)" : "");
    }
    if (total_bytes > limit_bytes && !cut) {   // what is left is in use: kept over the limit (logged when the excess first appears and each time it grows by 256 MiB)
        g_prune_dry = cur_frame;
        static uint64_t logged; static _Atomic int n;
        if (total_bytes >= logged + 256 * VKTL_MIB && atomic_fetch_add(&n, 1) < 8) {
            logged = total_bytes;
            VLOG("image cache over its limit: %.0f MiB of images, limit %.0f MiB; the rest was used in the last %d frames, is held, is named by a texture pool slot (%d images) or is GPU-written (%d images, %.0f MiB: its content cannot be uploaded again), so it stays",
                 total_bytes / 1048576.0, limit_bytes / 1048576.0, VKTL_KEEP_FRAMES, npool, ngpu_kept, gpu_kept / 1048576.0);
        }
    }
}

#include "vka_resscale.inc"   // resolution scale (DM_RES_SCALE)

// ---------- Level children ----------
// On the Switch textures over the same pool memory are one storage. A texture whose storage is levels k.. of a live image's (nvn_tex_level_of: the same format and the same
// layout level by level) is a child of that image: par's VkImage seen from level k, not an image of its own. Mario Tennis Fever draws its far shadows through a 3584x3584 depth
// texture over level 1 of its 7168x7168 shadow map and samples the map: made an image of its own, the far shadows never reached the map (a tree's shadow half drawn).
// The parent is looked for where its level k would put it (nvn_tex_parent_off, k 1-4), among the live images of that storage address. Only a parent made first, of one layer and
// one sample, not sparse, soft, zero-shared, video or a child itself; it is not evicted while it has children and neither is remade (img_storage_upgrade). Caller holds g_tmu
static vka_img *level_child(const tex_t *t, const vka_fmt *f) {
    if (!t->mem || t->d.target != NVN_TEXTURE_TARGET_2D) return NULL;
    uint32_t cn = t->d.levels ? t->d.levels : 1;
    for (unsigned k = 1; k <= 4; k++) {
        uint64_t off = nvn_tex_parent_off(&t->d, k);
        if (!off || off > (uintptr_t)t->mem) continue;
        const uint8_t *pm = t->mem - off; int lk; unsigned kk = 0;
        for (vka_img *p = live_first(pm, &lk); p; p = live_next(p, pm, &lk)) {
            if (p->par || p->base || p->rs || p->soft || p->m.z || p->is_video || p->pdead || img_pool_dead(p) || p->f.vk != f->vk || p->layers != 1 || p->samples != 1 ||
                k + cn > p->levels || !nvn_tex_level_of(&p->d, &t->d, off, &kk) || kk != k) continue;
            vka_img *c = calloc(1, sizeof *c);
            if (!c) return NULL;
            c->serial = t->serial; c->mem = t->mem; c->d = t->d; c->L = t->L;
            c->img = p->img; c->f = p->f; c->usage = p->usage; c->aspect = p->aspect; c->cflags = p->cflags; c->nvf = p->nvf; memcpy(c->vf, p->vf, sizeof c->vf); c->fl = p->fl;
            c->w = p->w; c->h = p->h; c->depth = p->depth; c->layers = p->layers; c->levels = p->levels; c->samples = p->samples;
            c->refs = 1; c->inited = 1; c->gpu_owned = p->gpu_owned; c->mode = p->mode; c->pool = p->pool; c->pgen = p->pgen; c->pfin = p->pfin;
            c->par = p; c->lvk = k; p->refs++; p->nkids++;
            static _Atomic int n; if (atomic_fetch_add(&n, 1) < 16)
                VLOG("texture serial %llu %ux%u format %#x (%u levels) over level %u of serial %llu's storage (%ux%u, %u levels): that level of its image, not an image of its own",
                     (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, cn, k, (unsigned long long)p->serial, p->w, p->h, p->levels);
            return c;
        }
    }
    return NULL;
}

vka_img *vka_tex_get_src(const tex_t *t, VkCommandBuffer cb) {   // vka_tex_get for a copy source (g_first_copy_src: storage_mode's tex_dirty_upload tracking)
    int prev = g_first_copy_src; g_first_copy_src = 1;
    vka_img *im = vka_tex_get(t, cb);
    g_first_copy_src = prev;
    return im;
}
// GL interop (nvn_texture.c, vka_gl.c). An NVN texture made from a GL texture has no storage: its image is the GL texture's AHardwareBuffer, imported (dedicated memory),
// which GL draws into and the replay samples. Its content is GL's: img_first_use neither clears nor uploads it, and it is the GPU's (gpu_owned). NULL for any other texture
// Known gap: VK_EXT_queue_family_foreign is enabled with the import, but no queue family ownership transfer is recorded: no acquire from VK_QUEUE_FAMILY_FOREIGN_EXT before the
// replay samples what GL drew, and no release back before GL draws again. Ordering comes from the CPU waits on the fences (nvnQueueWaitSync, glWaitSync); the buffer is linear
// (CPU_READ_RARELY), which Adreno's GL and Vulkan drivers (Turnip, Qualcomm's) read alike without one. A driver that keeps metadata or caches per queue family would need the barriers
#include <android/hardware_buffer.h>
static vka_img *img_create_gl(const tex_t *t, const vka_fmt *f) {
    if (t->mem || !V.gl_ahb) return NULL;
    AHardwareBuffer *ahb = vka_gl_ahb(t->serial);
    if (!ahb) return NULL;
    static PFN_vkGetAndroidHardwareBufferPropertiesANDROID gp;
    if (!gp) gp = (PFN_vkGetAndroidHardwareBufferPropertiesANDROID)vk.vkGetDeviceProcAddr(V.dev, "vkGetAndroidHardwareBufferPropertiesANDROID");
    vka_img *im = calloc(1, sizeof *im);
    im->serial = t->serial; im->d = t->d; im->L = t->L; im->f = *f; im->refs = 1; im->last_frame = vka_frame(); im->last_fence = vka_fence_last();
    im->w = t->d.width ? t->d.width : 1; im->h = t->d.height ? t->d.height : 1; im->depth = im->layers = im->levels = im->samples = 1; im->aspect = aspect_of(f->kind);
    im->usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkExternalMemoryImageCreateInfo ei = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, NULL, VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID};
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &ei, .imageType = VK_IMAGE_TYPE_2D, .format = f->vk, .extent = {im->w, im->h, 1}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = im->usage, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkAndroidHardwareBufferPropertiesANDROID hp = {VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    VkResult r = gp ? gp(V.dev, ahb, &hp) : VK_ERROR_EXTENSION_NOT_PRESENT;
    uint32_t mt = UINT32_MAX;
    if (!r) { mt = vka_mem_type(hp.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0); if (mt == UINT32_MAX) mt = vka_mem_type(hp.memoryTypeBits, 0, 0); if (mt == UINT32_MAX) r = VK_ERROR_FORMAT_NOT_SUPPORTED; }
    if (!r) r = vk.vkCreateImage(V.dev, &ci, NULL, &im->img);
    VkImportAndroidHardwareBufferInfoANDROID ii = {VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, NULL, ahb};
    VkMemoryDedicatedAllocateInfo di = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, &ii, im->img, VK_NULL_HANDLE};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &di, hp.allocationSize, mt};
    if (!r) r = vk.vkAllocateMemory(V.dev, &ai, NULL, &im->m.dm);   // (m.size 0, no block: vka_imem_free frees it uncounted; the import holds its own reference to the buffer)
    if (!r) r = vk.vkBindImageMemory(V.dev, im->img, im->m.dm, 0);
    AHardwareBuffer_release(ahb);
    if (r) {
        VRED("GL texture's image, serial %llu %ux%u VkFormat %d: AHardwareBuffer import %d: NVN shows nothing of it", (unsigned long long)t->serial, im->w, im->h, f->vk, r);
        if (im->img) vk.vkDestroyImage(V.dev, im->img, NULL);
        if (im->m.dm) vk.vkFreeMemory(V.dev, im->m.dm, NULL);
        free(im); return NULL;
    }
    im->gl_ahb = 1; im->gpu_owned = 1;
    VLOG("GL texture's image: serial %llu %ux%u VkFormat %d imported from its AHardwareBuffer (%llu bytes, memory type %u)", (unsigned long long)t->serial, im->w, im->h, f->vk, (unsigned long long)hp.allocationSize, mt);
    return im;
}

vka_img *vka_tex_get(const tex_t *t, VkCommandBuffer cb) {
    if (!t || !t->serial || !vka_ok()) return NULL;
    pthread_mutex_lock(&g_tmu);
    smap_ent *e = map_get(t->serial);
    if (e) {
        vka_img *im = e->im;
        if (im) { im->last_frame = vka_frame(); im->last_fence = vka_fence_last(); }
        uint64_t vep = im && !im->is_video && im->mem ? dm_codec_video_epoch() : 0;
        if (vep && im->vep != vep) {   // (checked again only after a video pool came or went: "Live images" above)
            uint32_t vs = 0; im->vep = vep;
            if (dm_codec_is_video_mem(im->mem, im->L.size, &vs)) {
                im->is_video = 1;
                im->d.flags |= NVN_TEXTURE_FLAGS_LINEAR;
                if (!im->d.stride) im->d.stride = vs ? vs : 7680;
                im->track = 1;
                im->gpu_owned = 0;
                for (int id = 0; id < g_ntreg; id++) {
                    treg_ent *te = treg_at(id);
                    if (te->t.serial == t->serial) {
                        te->t.d.flags |= NVN_TEXTURE_FLAGS_LINEAR;
                        if (!te->t.d.stride) te->t.d.stride = im->d.stride;
                    }
                }
                VLOG("texture serial %llu: late video pool detection, marked linear (stride %u)", (unsigned long long)im->serial, im->d.stride);
            }
        }
        pthread_mutex_unlock(&g_tmu);
        return im;
    }
    tex_t t_mod = *t;
    uint32_t vs = 0;
    if (dm_codec_is_video_mem(t->mem, t->L.size, &vs)) {
        t_mod.d.flags |= NVN_TEXTURE_FLAGS_LINEAR;
        if (!t_mod.d.stride) t_mod.d.stride = vs ? vs : 7680;
        t = &t_mod;
    }
    vka_fmt f; vka_img *im = NULL; int throttle = 0;
    if (vka_fmt_of(t->d.format, &f)) {
        // An image whose pool was finalized (img_pool_dead) holds that pool's content. One the GPU drew is taken over by a new texture of the same storage and shape (the GPU
        // draws it again, and a large depth buffer is not made twice), but not one whose content came from the storage: the new pool's storage is the new texture's content,
        // and its pages were never protected for that image, so its tracking would not see the CPU's writes there and it kept the old pool's texels (tiles of the scene
        // before; peanuts-docs/reference/nvn-objects.md "An image of a finalized pool taken over with its old content")
        int lk; for (vka_img *o = t->mem ? live_first(t->mem, &lk) : NULL; o && !im; o = live_next(o, t->mem, &lk)) if (same_shape(o, t, &f, 1) && !(o->base && sparse_gpu(t, &f)) && (!img_pool_dead(o) || o->gpu_owned)) {
            im = o; if (im->linger) linger_take(im); else im->refs++;   // a lingering image's reference becomes this texture's (linger_keep)
            int revived = im->pdead;
            if (revived) {
                im->pdead = 0; im->track = (im->mode == ST_TRACK);
                im->serial = t->serial;
            }
            if (t->pool && (im->pool != t->pool || revived)) { uint64_t fin = nvn_pool_fin(), g = nvn_pool_live(t->pool, NULL, NULL); if (g) { im->pool = t->pool; im->pfin = fin; im->pgen = g; } } }
        if (!im) im = level_child(t, &f);   // (a texture over mip levels of a live image: that image)
        if (im && !im->par) big_share(im, t);   // (another texture object of the same storage and shape: DM_VK_BIGIMG_MB diagnostic)
        uint32_t vmin = 0, base = sparse_sampled(t, &f) ? sparse_base(t->pool, t->mem, &t->d, &t->L, &vmin) : 0;
        int mode = 0, tf_new = 0;
        int soft = 0;
        uint64_t t_new = 0;
        if (!im && t->mem && VKA_ENV("DM_VK_SHARE_MISS", 0)) {   // DM_VK_SHARE_MISS=1 (diagnostic): a new image although a live one is at the same storage, and why
            static struct { VkFormat a, b; uint32_t aw, bw; } seen[64]; static int ns;   // (under g_tmu)
            int lk2; for (vka_img *o = live_first(t->mem, &lk2); o; o = live_next(o, t->mem, &lk2)) {
                int k = 0; while (k < ns && !(seen[k].a == o->f.vk && seen[k].b == f.vk && seen[k].aw == o->d.width && seen[k].bw == t->d.width)) k++;
                if (k < ns) continue;
                if (ns < 64) { seen[ns].a = o->f.vk; seen[ns].b = f.vk; seen[ns].aw = o->d.width; seen[ns++].bw = t->d.width; }
                uint64_t vka_frame(void);
                VLOG("share miss: frame %llu mem %#llx: live image serial %llu VkFormat %d (bpb %u kind %d) target %d %ux%ux%u levels %u samples %u%s%s; new texture serial %llu VkFormat %d (bpb %u kind %d) target %d %ux%ux%u levels %u samples %u",
                     (unsigned long long)vka_frame(), (unsigned long long)t->mem, (unsigned long long)o->serial, o->f.vk, o->f.bpb, o->f.kind, o->d.target, o->d.width, o->d.height, o->d.depth, o->d.levels, o->d.samples,
                     o->gpu_owned ? " gpu-drawn" : "", img_pool_dead(o) ? " pool-dead" : "",
                     (unsigned long long)t->serial, f.vk, f.bpb, f.kind, t->d.target, t->d.width, t->d.height, t->d.depth, t->d.levels, t->d.samples);
            }
        }
        if (!im) {
            t_new = now_ns();
            linger_prune_locked();   // lingering images past their frames go (linger_keep)
            vka_tex_prune_locked();
            int cw = cpuw_take(t->serial, 0), tfcw = vksm_del(&g_tfcpuw, t->serial);   // (tfcw: the follow rule's flush mark put it in g_cpuw)
            mode = first_mode(t, &f, cw, tfcw);
            tf_new = mode == ST_TRACK && g_tf_rule;   // (the rule alone tracks it: vka_tf_takes)
            soft = !base && soft_want(t, &f, mode);
            g_zwant = mode == ST_ZERO && !(t->d.flags & NVN_TEXTURE_FLAGS_IMAGE);   // (size: vkz_candidate)
            im = img_create_gl(t, &f);   // GL interop
            if (!im) im = img_create(t, &f, soft ? soft_levels(d_levels_of(t)) : base);
            g_zwant = 0;
            if (im && soft) soft_note(im, t);   // (a soft texture: from level 1, "Soft textures" above)
        }
        if (im && !im->inited) {
            im->vmin = vmin;
            // when a new CPU-filled compressed texture is created over guest pool memory whose storage overlaps an older
            // CPU-filled compressed image not used this frame (e.g. a streaming texture pool reusing memory without nvnTextureFinalize, which is
            // a no-op on Switch NVN), evict the overwritten zombie image now so it neither leaks VRAM until LMK nor keeps mprotect/re-upload
            // tracking alive over the new texture's pages. redirty_ids() ensures any future use recreates it transparently.
            if (compressed(&im->f) && (mode == ST_TRACK || mode == ST_FILL) && im->mem && !im->vpool && im->layers == 1) {
                uintptr_t a = (uintptr_t)im->mem, e = a + im->L.size;
                uint64_t cf = vka_frame();
                static uint64_t g_over_evict;
                for (int i = g_nlive - 1; i >= 0; i--) {
                    vka_img *o = g_live[i];
                    if (o->gpu_owned || !o->from_mem || !compressed(&o->f) || o->vpool || o->layers != 1 || o->is_video) continue;
                    if (o->nkids || o->par || o->holds || o->rw_pend || o->cpu_dirty || !o->mem) continue;
                    if (cf && o->last_frame >= cf) continue;
                    uintptr_t oa = (uintptr_t)o->mem, oe = oa + o->L.size;
                    if (oe <= a || oa >= e) continue;
                    img_evict_locked(o);
                    g_over_evict++;
                    if (g_over_evict <= 4 || !(g_over_evict & (g_over_evict - 1)))
                        VLOG("image cache: evicted %llu overwritten CPU-filled compressed texture(s) on storage reuse", (unsigned long long)g_over_evict);
                }
            }

            live_add(im);
            if (atomic_load_explicit(&vka_rb_track, memory_order_relaxed)) rb_created_locked(im);   // texture readback: nothing of it is copied out before this batch is on the queue (vka_readback.inc)
            if (compressed(&im->f) && im->mem) { // (PR #167)
                int lk_bc; for (vka_img *o = live_first(im->mem, &lk_bc); o; o = live_next(o, im->mem, &lk_bc))
                    if (o->gpu_owned && bc_alias_match(o, im)) bc_sync_queue_locked(o);
            }
            big_note(im, t);
            if (tf_new) {   // texture follow: it follows its storage through the rule (the checks of the prepare's scan, vka_tf_reupload_ok)
                im->tf = 1; im->tf_key = (uint8_t)g_tf_rkey;
                if (g_tf_first) {
                    uint64_t k = g_tf_n[VKA_TF_FIRST]++; g_tf_n[VKA_TF_FIRST_EMPTY] += (uint64_t)g_tf_empty;
                    if (k < 8) VLOG("texture follow: serial %llu %ux%ux%u format %#x flags %#x: first use a %s, storage %s: tracked from its storage (%llu so far)", (unsigned long long)t->serial,
                                    t->d.width, t->d.height, t->d.depth, t->d.format, t->d.flags, g_first_copy_src ? "copy source" : "sample", g_tf_empty ? "all zero" : "with data", (unsigned long long)k + 1);
                }
            }
            // Its first content through the upload batch when cb is the replay's (vka_dev.c "Upload batches"): staging that retires on the batch's own completion
            VkCommandBuffer ucb = !ds_here(im, cb) && cb && cb == vka_rp_cb() ? vka_up_begin() : VK_NULL_HANDLE;
            img_first_use(im, t, ucb ? ucb : cb, mode);
            if (ucb) { vka_up_point(vka_up_cur(ucb)); vka_up_end(); }   // (an upload of many pieces, upload_mt, checks the batch budget only here)
            throttle = ucb != VK_NULL_HANDLE;
        }
        if (t_new) { atomic_fetch_add_explicit(&g_new_ns, now_ns() - t_new, memory_order_relaxed); atomic_fetch_add_explicit(&g_new_n, 1, memory_order_relaxed); }
    }
    if (im) { im->last_frame = vka_frame(); im->last_fence = vka_fence_last(); }
    map_put(t->serial, im);
    pthread_mutex_unlock(&g_tmu);
    if (throttle) vka_up_throttle();
    return im;
}
vka_img *vka_tex_acquire(uint64_t serial) {
    pthread_mutex_lock(&g_tmu); smap_ent *e = map_get(serial); vka_img *im = e ? e->im : NULL; if (im) { im->refs++; im->holds++; im->last_frame = vka_frame(); im->last_fence = vka_fence_last(); } pthread_mutex_unlock(&g_tmu); return im;
}
// the present's window texture: no pin when its serial has an image (the present thread takes it by serial, as before), else the live image
// over the same storage and shape that vka_tex_get would share (vka_presentpin.h). AO Tennis 2 draws each frame through a new texture object over the window texture's
// storage, so the window textures themselves never get an image of their own (the picture was black)
typedef struct { const tex_t *t; } pin_ctx;
static void *pin_search(void *c) {   // g_tmu held
    const tex_t *t = ((pin_ctx *)c)->t; vka_fmt f;
    if (!t->mem || !vka_fmt_of(t->d.format, &f)) return NULL;
    int lk; for (vka_img *o = live_first(t->mem, &lk); o; o = live_next(o, t->mem, &lk)) if (same_shape(o, t, &f, 0)) { o->refs++; o->holds++; o->last_frame = vka_frame(); o->last_fence = vka_fence_last(); return o; }
    return NULL;
}
vka_img *vka_tex_acquire_tex(const tex_t *t) {
    pin_ctx c = {t};
    pthread_mutex_lock(&g_tmu); smap_ent *e = map_get(t->serial); vka_img *im = vka_present_pin(e ? e->im : NULL, pin_search, &c); pthread_mutex_unlock(&g_tmu);
    return im;
}

// References to the live images (at most max), for the replayer's dumps; each dropped with vka_tex_drop. Returns how many were taken
int vka_tex_live_refs(vka_img **out, int max) {
    pthread_mutex_lock(&g_tmu); int n = 0;
    for (int i = 0; i < g_nlive && n < max; i++) { vka_img *im = g_live[i]; im->refs++; im->holds++; out[n++] = im; }
    pthread_mutex_unlock(&g_tmu); return n;
}
// (an image made by its holder, frame generation's outputs, starts with a reference and no hold: its last drop finds holds at 0)
void vka_tex_drop(vka_img *im) {
    if (!im) return;
    pthread_mutex_lock(&g_tmu);
    im_unhold_locked(im);
    unref_locked(im);
    pthread_mutex_unlock(&g_tmu);
}
vka_img *vka_tex_ref(vka_img *im) { if (im) { pthread_mutex_lock(&g_tmu); im->refs++; im->holds++; im->last_fence = vka_fence_last(); pthread_mutex_unlock(&g_tmu); } return im; }
void vka_tex_drop_pool(const void *pool) {
    if (!pool) return;
    pthread_mutex_lock(&g_tmu);
    int ndrop = 0;
    uint64_t bytes_dropped = 0;
    for (int i = 0; i < g_nlive; ) {
        vka_img *im = g_live[i];
        // + !im->holds: an image a holder has (the present's and frame generation's rings keep the last window textures for three presents; a texel read, a
        // capture) is not given up here. The count forced below freed it at its fence while the holder still had the pointer, and the holder's vka_tex_drop then
        // ran on freed memory (or on the image that had taken it: one reference too few there, a second img_destroy later): a game that makes its window textures
        // and their pool again, as some do at a change of console mode, finalizes the pool with those holds standing. Skipped, it is an image of a finalized pool
        // like any other (img_pool_dead): it goes with its last reference, or is evicted once nothing holds it.
        // + !im->nkids: a level child (level_child, not on this list) holds a reference on its parent and lets it go at its own release; freed here, that release wrote into freed memory
        if (im->pool == pool && !im->holds && !im->nkids) {
            bytes_dropped += im->m.size;
            ndrop++;
            wb_cancel_locked(im);
            rw_cancel_locked(im, 0);   // its queued region writes go with it: the count forced below would leave them holding a freed image
            bc_cancel_locked(im);   // and its bc alias sync entry (the forced count below consumes the queue's reference)
            map_del_im(im);
            im->refs = 1;
            unref_locked(im);
        } else {
            i++;
        }
    }
    if (g_ifam.n) vkif_drop_pool(&g_ifam, (uint64_t)(uintptr_t)pool);   // image families: the pool's descriptions
    // once per finalized pool, also when every image in it is held and nothing was evicted: a memo hit skips treg_dead, so a registration in the dead pool
    // would keep its cached view instead of the null view
    atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release);
    pthread_mutex_unlock(&g_tmu);
    if (ndrop) {
        VLOG("finalized pool %p: evicted %d images (%.1f MiB freed)", pool, ndrop, bytes_dropped / 1048576.0);
    }
}

// The object each serial was initialized in (vka_texown.h): a Finalize of a copy of a texture object whose original lives on ends nothing
static nvn_hmap g_tex_own;   // serial -> the texture object nvnTextureInitialize ran on (g_tmu)
static int tex_obj_holds(uintptr_t obj, uint64_t serial) {   // read through the guest's mappings: the game may have freed and unmapped the object
    tex_t seen; dm_guest_read_mapped(&seen, obj, sizeof seen);
    return seen.magic == MAGIC('T', 'E', 'X', 0) && seen.serial == serial;
}
// a GPU-drawn image outlives its texture object for two frames. Mario Kart 8 Deluxe finalizes and initializes again the texture objects of its frame's
// render targets (its HDR scene, B10G11R11 1920x1080, shares storage with an R8 target of the same size), and the HDR scene's image went with its object: the next
// object over that storage got a new, empty image, and when that came between the scene's draws and the tone map's read the whole lit scene came out black (the attract
// races of issue #6, with water and particles, drawn later, still there). On the Switch the storage keeps its bytes. A lingering image stays in the live list, so a texture
// of the same storage and shape takes it over (vka_tex_get's same_shape scan), with the lingering reference; one not taken over within two frames, or past 32 lingering,
// goes. DM_VK_TEX_LINGER=0 (restart): an image goes with its last texture object, as before
enum { LINGER_MAX = 32, LINGER_FRAMES = 2 };   // (g_linger: above unref_locked)
static void linger_drop_at(int i) { vka_img *im = g_linger[i]; g_linger[i] = g_linger[--g_nlinger]; im->linger = 0; unref_locked(im); }
static void linger_prune_locked(void) {
    uint64_t vka_frame(void); uint64_t f = vka_frame();
    for (int i = 0; i < g_nlinger; ) if (f > g_linger[i]->linger + LINGER_FRAMES) linger_drop_at(i); else i++;
}
static int linger_keep(vka_img *im, const tex_t *t) {   // the texture object's reference, kept: 1
    static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_TEX_LINGER", 1);
    static int fresh = -1; if (fresh < 0) fresh = VKA_ENV("DM_VK_TEX_LINGER_FRESH", 1);   // an image the replay has not drawn yet, used this frame (vka_linger.h, issue #1499)
    uint64_t vka_frame(void);
    if (!im || !vkln_keep(on, t->mem != NULL, im->gpu_owned, im->refs, im->linger != 0, fresh, im->mode == ST_ZERO, vka_frame(), im->last_frame)) return 0;
    linger_prune_locked();
    if (g_nlinger == LINGER_MAX) { int o = 0; for (int i = 1; i < g_nlinger; i++) if (g_linger[i]->linger < g_linger[o]->linger) o = i; linger_drop_at(o); }
    im->linger = vka_frame() + 1;   // (+1: never 0)
    g_linger[g_nlinger++] = im;
    return 1;
}
static void linger_take(vka_img *im) {   // im taken over by a texture: the lingering reference becomes that texture's
    for (int i = 0; i < g_nlinger; i++) if (g_linger[i] == im) { g_linger[i] = g_linger[--g_nlinger]; break; }
    im->linger = 0;
}

void gpb_tex_init(const tex_t *t) {
    if (!t || !t->serial) return;
    int fam = ifam_on() && ifam_shape(t);   // (the pool looked up before the table lock)
    pthread_mutex_lock(&g_tmu); vto_own(&g_tex_own, t->serial, t);
    if (ifam_on()) {   // image families: the description recorded, or a texture initialized again out of the shape forgotten
        if (fam) { vkif_desc dd = {t->serial, (uint64_t)(uintptr_t)t->pool, t->off, t->d.format, t->d.width ? t->d.width : 1, t->d.height ? t->d.height : 1}; vkif_add(&g_ifam, &dd); }
        else vkif_del(&g_ifam, t->serial);
    }
    pthread_mutex_unlock(&g_tmu);
}
int gpb_tex_release(tex_t *t) {
    pthread_mutex_lock(&g_tmu);
    if (!vto_release(&g_tex_own, t->serial, t, tex_obj_holds)) {
        static _Atomic uint64_t n; uint64_t k = atomic_fetch_add(&n, 1) + 1;
        if (k <= 4 || !(k & (k - 1))) VLOG("texture serial %llu: Finalize of a copy of its texture object, the original still holds it: its image stays (%llu so far)", (unsigned long long)t->serial, (unsigned long long)k);
        pthread_mutex_unlock(&g_tmu); return 0;
    }
    if (g_ifam.n) vkif_del(&g_ifam, t->serial);   // image families: its description goes (its image keeps the allocation until it goes)
    smap_ent *e = map_get(t->serial); vka_img *im = e ? e->im : NULL;
    if (e) map_del(t->serial);
    cpuw_take(t->serial, 0); vksm_del(&g_tfcpuw, t->serial);
    if (im && !linger_keep(im, t)) unref_locked(im);   // a GPU-drawn image lingers (linger_keep)
    pthread_mutex_unlock(&g_tmu);
    return 1;
}
// A texture pool entry still names the image (its serial, its memory pool live): shaders can read it by that ID, whatever became of the texture object it was made from
static int img_registered_locked(vka_img *im) {
    const treg_ent *e = treg_lookup(im->reg_id);
    if (im->reg_id && e->t.serial == im->serial && !treg_dead(im->reg_id, e)) return 1;
    im->reg_id = 0;
    for (int i = 0; i < g_ntreg; i++) if ((e = treg_at(i))->t.serial == im->serial && !treg_dead(treg_id(i), e)) { im->reg_id = treg_id(i); return 1; }
    return 0;
}
// dead GPU-written images (issue #1499, Cult of the Lamb; peanuts-docs/reference/rendering.md "Superseded render targets kept until memory runs out"). A GPU-written
// image is never a prune candidate, and a texture finds an image again only by storage and shape (vka_tex_get's same_shape scan). Unity's dynamic resolution draws its
// targets at a new size over the same memory (1530x861, 1361x766, 1516x853, ...), so every size made an image and the old ones stayed until the GPU ran out of memory.
// Every 60 frames, whatever the cache's limit, the dead ones (vktl_dead_kind) are evicted. DM_VK_IMG_DEAD=0 (live): counted and logged only
static void img_dead_sweep_locked(uint64_t cur_frame) {
    static uint64_t next;
    if (cur_frame < next) return;
    next = cur_frame + 60;
    int on = VKA_ENV("DM_VK_IMG_DEAD", 1);   // (live: VKA_ENV caches it per call site)
    static vka_img **dead; static int cap; int nd = 0, n1 = 0, n2 = 0; uint64_t b1 = 0, b2 = 0;
    if (cap < g_nlive) { vka_img **d = realloc(dead, (size_t)(g_nlive + 256) * sizeof *d); if (!d) return; dead = d; cap = g_nlive + 256; }
    uint64_t done_fence = vka_done();
    for (int i = 0; i < g_nlive; i++) {
        vka_img *im = g_live[i];
        if (!im->gpu_owned) continue;
        int busy = im->holds || im->nkids || im->linger || im->is_video || im->rw_pend || im->cpu_dirty || im->par;
        int fence_pending = im->last_fence && done_fence < im->last_fence, newer = 0, gone = 0;
        if (busy || fence_pending || !im->last_frame || cur_frame <= im->last_frame || cur_frame - im->last_frame < (uint64_t)VKTL_GPU_FRAMES) continue;   // (the rule's cheap part first: no walk for an image in use)
        if (im->mem) { int k; for (vka_img *o = live_first(im->mem, &k); o && !newer; o = live_next(o, im->mem, &k)) newer = o != im && o->last_frame > im->last_frame; }
        if (!newer) { const void *own = g_tex_own.klen ? nvn_hm_get(&g_tex_own, &im->serial) : NULL; gone = own && !tex_obj_holds((uintptr_t)own, im->serial); }
        int kind = vktl_dead_kind(cur_frame, im->last_frame, 1, busy, fence_pending, newer, gone, gone && img_registered_locked(im));
        if (!kind) continue;
        if (kind == 1) { n1++; b1 += im->bytes; } else { n2++; b2 += im->bytes; }
        dead[nd++] = im;
    }
    if (!nd) return;
    uint64_t before = g_img_bytes + vka_imem_zbytes();
    if (on) for (int i = 0; i < nd; i++) img_evict_locked(dead[i]);   // (collected first: an eviction changes g_live)
    uint64_t after = g_img_bytes + vka_imem_zbytes();
    if (on) { g_img_evict_n += (uint64_t)nd; g_img_evict_b += before > after ? before - after : 0; }
    static _Atomic int nlog;   // (a line per sweep that found any, the first 64)
    if (atomic_fetch_add(&nlog, 1) < 64)
        VLOG("dead GPU-written images: %d superseded (%.1f MiB), %d orphaned (%.1f MiB)%s; %d live, %.0f MiB of images (DM_VK_IMG_DEAD=%d)",
             n2, b2 / 1048576.0, n1, b1 / 1048576.0, on ? ", evicted" : ", kept", g_nlive, after / 1048576.0, on);
}

static void img_written_core(vka_img *im, int color_level, int bc_mode, const bc_rect *rc, const char *file, int line) {   // bc_mode 0=full, 1=rect, 2=deferred
    if (!im) return;
    if (im->par) {
        img_written_core(im->par, color_level >= 0 ? color_level + (int)im->lvk : -1, rc ? 0 : bc_mode, NULL, file, line);   // a level child's write syncs the parent whole (its rect's level is the parent's already)
        color_level = -1;   // the Vulkan subresource belongs to the parent
    }
    if (im->is_video) return;
    pthread_mutex_lock(&g_tmu);
    // A zero-shared image must have memory of its own before any write (vka_tex_own at the write's site): this one did not, so every image sharing its memory sees the write
    if (im->m.z) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("zero-shared image serial %llu %ux%u format %#x written at %s:%d without memory of its own (a write path without vka_tex_own): the images that share its memory see the write",
                                                                            (unsigned long long)im->serial, im->w, im->h, im->d.format, file, line); }
    if (!im->gpu_owned && im->m.size >= big_min()) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 64)   // large images: the first GPU write (DM_VK_BIGIMG_MB)
        VLOG("large image serial %llu %ux%u layers %u format %#x (%.1f MiB): first GPU write at frame %llu (%s:%d), sampled by %u draws before, %u other textures over its storage", (unsigned long long)im->serial,
             im->w, im->h, im->layers, im->d.format, im->m.size / 1048576.0, (unsigned long long)vka_frame(), file, line, im->nsamp, im->novl); }
    im->gpu_owned = 1;
    if (!t_no_wr_stamp) vktl_gpu_wrote(&im->wr_last, &im->wr_run, vka_frame());   // drawn once or redrawn (vktl_gpu_redrawn, the pressure prune)
    tf_gpu_wrote_locked(im);   // (texture follow: the GPU-written ranges)
    im->last_fence = vka_fence_last();
    if (bc_mode == 0) bc_sync_queue_locked(im); // (PR #167)
    else if (bc_mode == 1) bc_sync_queue_rect_locked(im, rc);   // subregion BC alias sync
    if (atomic_load_explicit(&vka_rb_track, memory_order_relaxed)) rb_written_locked(im);   // texture readback: the write, its batch and (from the site's vka_rb_color) a colour target's use are noted, once a companion has asked for a texture
    if (img_wb_kind(im)) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 32)   // which GPU writes a copied-back linear texture takes (the copy-back covers the whole image)
        VLOG("linear texture serial %llu %ux%u format %#x: GPU write at frame %llu (%s:%d)%s", (unsigned long long)im->serial, im->w, im->h, im->d.format,
             (unsigned long long)vka_frame(), file, line, im->wb_pending ? ", a copy-back already queued" : ""); }
    if (img_wb_kind(im)) wb_queue_locked(im);   // a linear copy-back, or below the render-written mips of a block-linear texture
    else if (color_level >= 0 && color_level < 32 && V.push_desc
             && VKA_ENV("DM_VK_TILED_WB", 1) && tiled_wb_kind(im)) {
        wb_queue_locked(im);
        if (im->wb_pending) im->tiled_wb_levels |= UINT32_C(1) << color_level;
    }
    pthread_mutex_unlock(&g_tmu);
}
void vka_img_written_at(vka_img *im, int color_level, const char *file, int line) { img_written_core(im, color_level, 0, NULL, file, line); }
void vka_img_written_rect_at(vka_img *im, int color_level, uint32_t lv, uint32_t l0, uint32_t nl, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const char *file, int line) {
    bc_rect rc = {lv, l0, nl, x, y, w, h};
    img_written_core(im, color_level, 1, &rc, file, line);
}
void vka_img_color_written_nobc_at(vka_img *im, int color_level, const char *file, int line) { img_written_core(im, color_level, 2, NULL, file, line); }

// The format of the same texel size and channel layout in numeric class cls (0 float / unorm, 1 uint, 2 sint) for a view that reads a texture as another class, else UNDEFINED   // sampler chosen by the view format (vka_samp_id_rec is below, in place of vka_samp_id)
VkFormat class_twin(VkFormat v, int cls) {
    static const struct { VkFormat f[3]; } t[] = {
        {{VK_FORMAT_R8_UNORM, VK_FORMAT_R8_UINT, VK_FORMAT_R8_SINT}}, {{VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8_SINT}},
        {{VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_SINT}},
        {{VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16_UINT, VK_FORMAT_R16_SINT}}, {{VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16_SINT}},
        {{VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_SINT}},
        {{VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_UINT, VK_FORMAT_R32_SINT}}, {{VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32_SINT}},
        {{VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SINT}},
    };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) for (int c = 0; c < 3; c++) if (t[i].f[c] == v) return t[i].f[cls];
    if (v == VK_FORMAT_R16_UNORM || v == VK_FORMAT_R16_SNORM) return cls == 1 ? VK_FORMAT_R16_UINT : cls == 2 ? VK_FORMAT_R16_SINT : VK_FORMAT_UNDEFINED;
    if (v == VK_FORMAT_R16G16_UNORM || v == VK_FORMAT_R16G16_SNORM) return cls == 1 ? VK_FORMAT_R16G16_UINT : cls == 2 ? VK_FORMAT_R16G16_SINT : VK_FORMAT_UNDEFINED;
    // a packed 4-byte texel with no integer layout of its own, read through a uint / int shader image: the texel's 32-bit word, as Maxwell's raw image load gives it
    // (one compatibility class with R32_UINT). Xenoblade Chronicles: Definitive Edition reads its R11G11B10 1280x720 targets as uint images in four shaders; with no twin they read as unbound.
    // With DM_VK_UBWC_RAWVIEW, on for every game (the twin is in a texel buffer image's format list at creation, img_create_); 0: no twin, as before
    if (rawview_on() && (v == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || v == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 || v == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || v == VK_FORMAT_A2R10G10B10_UNORM_PACK32 ||
        v == VK_FORMAT_B8G8R8A8_UNORM || v == VK_FORMAT_B8G8R8A8_SRGB || v == VK_FORMAT_R8G8B8A8_SRGB))
        return cls == 1 ? VK_FORMAT_R32_UINT : cls == 2 ? VK_FORMAT_R32_SINT : VK_FORMAT_UNDEFINED;
    return VK_FORMAT_UNDEFINED;
}
#include "vka_readback.inc"   // texture readback for the companion runtime (it reads this file's table lock and live list)

// ---------- The frame capture (vka_capture.c, DM_NVN_CAPTURE) and its replayer (vka_replay.c) ----------
// Read under the texture lock: a registry entry (0 = none registered at id; *n = the table's size), a sampler entry, whether the CPU wrote a serial before its image existed,
// and an image a texture would share at its first use (same storage and shape: vka_tex_get), with a reference the caller drops (vka_tex_drop)
int vka_cap_treg(int index, tex_t *t, view_t *v, uint8_t *has_v, uint8_t *img, int *n, int *host_id) {
    pthread_mutex_lock(&g_tmu);
    if (n) *n = g_ntreg;
    if (host_id && index >= 0 && index < g_ntreg) *host_id = treg_id(index);
    const treg_ent *te = index >= 0 && index < g_ntreg ? treg_at(index) : NULL;
    int ok = te && te->t.serial;
    if (ok) { *t = te->t; *v = te->v; *has_v = te->has_v; *img = te->img; }
    pthread_mutex_unlock(&g_tmu);
    return ok;
}
int vka_cap_sreg(int id, samp_par *p, int *n) {
    static const samp_par zero;
    pthread_mutex_lock(&g_tmu);
    if (n) *n = g_nsreg;
    int ok = id >= 0 && id < g_nsreg && memcmp(&g_sreg[id], &zero, sizeof zero);
    if (ok) *p = g_sreg[id];
    pthread_mutex_unlock(&g_tmu);
    return ok;
}
int vka_cap_cpuw(uint64_t serial) {
    pthread_mutex_lock(&g_tmu);
    int r = vksm_get(&g_cpuw, serial) != NULL;
    pthread_mutex_unlock(&g_tmu);
    return r;
}
vka_img *vka_cap_shared(const tex_t *t) {
    vka_fmt f; vka_img *im = NULL;
    if (!t || !t->mem || !vka_fmt_of(t->d.format, &f)) return NULL;
    pthread_mutex_lock(&g_tmu);
    for (int i = 0; i < g_nlive && !im; i++) if (same_shape(g_live[i], t, &f, 0)) { im = g_live[i]; im->refs++; }
    pthread_mutex_unlock(&g_tmu);
    return im;
}
