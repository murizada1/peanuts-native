// The texture cache's files (vka_tex.c and vka_tex_*.c): what they share. Included by them only
#ifndef VKA_TEX_INT_H
#define VKA_TEX_INT_H
#include "vka.h"
#include "vka_poolslot.h"
#include "../nvn/nvn_gpu.h"
#include "../tex/nvn_deswizzle.h"
#include "../nvn/dmsh_abi_vk.h"
#include "../nvn/nvn_dirty.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "vka_zshare.h"
#include "vka_gml.h"
#include "vka_texlimit.h"
#include "vka_linger.h"
#include "vka_spvpatch.h"
#include "game_profile.h"
#include "vka_texown.h"
#include "vka_presentpin.h"   // the present's pin only on a serial miss (engine/host/tests/t_android_presentpin.c)
#include "vka_sampfilter.h"
#include "vka_tbuf.h"   // which GPU writes keep a texel buffer from being read through the CPU's copy
#include "vka_spanix.h"   // the address indexes over g_gw (engine/host/tests/t_android_spanix.c)
#include "vka_texcontent.h"   // which first-sampled textures take their content from their storage, NVN2 and NVN1 (engine/host/tests/t_android_texcontent.c)
#include "vka_texfollow.h"   // the follow rule: CPU-written textures for every game, kept off GPU-written storage (engine/host/tests/t_android_texfollow.c)
#include "vka_wbfollow.h"
#include "vka_raw32.h"   // profile image_raw32 (id_view)
#include "vka_cubeview.h"   // a cube view's layers, NVN cubes as Vulkan faces (view_of, storage_subres)
#include "vka_relist.h"   // a sampled view in a format the image's list lacks: the image remade with it (img_relist; engine/host/tests/t_android_relist.c)
#include "vka_sparse_plain.h"   // profile sparse_plain_all, on by default (storage_mode, mirror_mip_storage, vka_tex_mirror_mip)
#include "../nvn/nvn_tex.h"
#include "vka_imgfam.h"   // image families: live resolution variants share one allocation (DM_VK_IMG_FAMILY)
uint64_t vka_frame(void);
void vka_mem_describe(uint64_t, char *, size_t);   // vka_mem.c
typedef struct view_ent { struct view_ent *next; VkImageView v; VkFormat f; VkImageViewType t; VkImageAspectFlags asp; uint32_t l0, nl, a0, na; VkComponentMapping swz; } view_ent;
#define VKA_SMAP_IM vka_img
#include "vka_smap.h"
#define VIEWS(im) (*(view_ent **)&(im)->views)
enum { VL_PER_IMAGE = VKFL_MAX };   // learned formats one image takes at most (vka_img.fl.x)   // under g_vlmu
uint64_t nvn_pool_live(const void *pool, unsigned *flags, int *sparse); void nvn_pool_use(int on);   // nvn_pool.c: the replay reads a texture's pool only through it (the game may have finalized it)
int nvn_pool_registration_live(const tex_t *t, uint64_t gen);
uint64_t nvn_pool_fin(void);
uint64_t nvn_sparse_gen(void); uint64_t nvn_sparse_copy(const void *pool, void *dst, uint64_t a, uint64_t n);   // nvn_vpool.c: sparse virtual pools
int nvn_sparse_since(const void *pool, uint64_t a, uint64_t n, uint64_t gen, uint64_t stamp); void nvn_sparse_protect(const void *pool, uint64_t a, uint64_t n);
int nvn_sparse_any(const void *pool, uint64_t a, uint64_t n); int nvn_sparse_mapped(const void *pool, uint64_t a, uint64_t n);
enum { ST_ZERO, ST_FILL, ST_TRACK, ST_SPARSE };
enum { GW_COPY, GW_FILL, GW_UPDATE, GW_OPAQUE };
typedef struct { uint64_t lo, hi, src, seq, fence; uint32_t kind, value; uint8_t *data; uint8_t queued; } gw_t;   // queued (vka_tex_gw_part)
enum { GW_BM_BITS = 4096, GW_BM_WORDS = GW_BM_BITS / 64, GW_WIDE_MAX = 16, GW_WIDE_BYTES = 4u << 20 };
typedef struct {
    _Atomic uint64_t bm[GW_BM_WORDS];
    uint64_t wlo[GW_WIDE_MAX], whi[GW_WIDE_MAX];
    _Atomic int nwide, ovf;
} gw_filt;
enum { GWIX_ALL, GWIX_TB, GWIX_N };
enum { GML_N = 256 };
struct gml_log { vka_span s; uint64_t fence; int used; unsigned differs; };   // a raw global memory write log (g_gml)
typedef struct { tex_t t; view_t v; uint8_t has_v, img; uint64_t pgen; } treg_ent;   // pgen: the texture's pool's Initialize serial at registration (nvn_pool_live)
#define VKA_TREG_STORAGE extern __attribute__((visibility("hidden")))   // the texture registry is one, defined in vka_tex_desc.c (reached directly, not through the GOT)
#include "vka_treg.h"
#pragma GCC visibility push(hidden)   // one library: the files reach each other's state directly, not through the GOT
// vka_tex.c
int rs_set_locked(vka_img *im, VkCommandBuffer cb, int up, int why, int self);   // vka_resscale.inc
VkImage rs_rt_scratch(VkFormat f, uint32_t w, uint32_t h);   // vka_resscale.inc
void rb_written_locked(vka_img *im);   // vka_readback.inc
int dm_codec_is_video_mem(const void *mem, uint64_t size, uint32_t *stride);
uint64_t dm_codec_video_gen(const void *mem);
uint64_t dm_codec_video_epoch(void);
uint64_t dm_codec_video_writes(void);
extern vksm g_smap;
extern vka_img **g_live;
extern uint64_t g_live_gen;
extern int g_nlive;
extern pthread_mutex_t g_tmu;
extern uint64_t g_tf_epoch;
extern uint64_t g_tf_n[VKA_TF_N];
extern vksm g_tfcpuw;
extern vka_gwr g_tfgw;
void tf_mark_mode0(uint64_t serial);
void tf_img_mode0(vka_img *im);
void tf_img_untracked(vka_img *im);
extern uint64_t g_recorded_fence;
extern uint64_t g_img_bytes;
extern vksm_epochs g_tmap_gen;
extern _Atomic uint32_t *g_sver;
extern _Atomic uint32_t g_tgen;
extern _Atomic uint32_t *g_tver;
extern _Atomic uint8_t *g_tisbuf;
int cpuw_take(uint64_t s, int add);
void img_destroy(void *arg);
void im_unhold_locked(vka_img *im);
void unref_locked(vka_img *im);
void sub_range(const nvn_texdesc *d, const nvn_texlayout *L, uint32_t lv, uint32_t ly, uint64_t *off, uint64_t *len);
vka_img *img_create(const tex_t *t, const vka_fmt *f, uint32_t base);
extern _Thread_local int g_first_sampled;
int gpu_image_over(const uint8_t *mem);
uint64_t tf_gpu_over(const uint8_t *mem, uint64_t n, vka_img *self);
int tf_skip_locked(vka_img *im);
int img_pool_dead(vka_img *im);
void sparse_refresh(vka_img *im, VkCommandBuffer cb);
uint64_t big_min(void);
int img_own(vka_img *im, VkCommandBuffer cb);
extern _Thread_local int t_no_wr_stamp;
void bc_sync_flush_locked(VkCommandBuffer cb, const int *ids, int nids, vka_img *const *keep, int nkeep, const char *where);
void vka_tex_prune_locked(void);
VkFormat class_twin(VkFormat v, int cls);
// vka_tex_fmt.c
VkFormatFeatureFlags feats(VkFormat f);
extern _Thread_local int t_vl_run;
extern pthread_mutex_t g_vlmu;
int vl_bytes(VkFormat v);
int vl_pair_ok(VkFormat a, VkFormat b);
int vl_formats(VkFormat a, uint32_t w, uint32_t h, int img, VkFormat *out, int max);
int vl_learn(VkFormat a, VkFormat b, uint32_t w, uint32_t h);
// vka_tex_gw.c
extern gw_t *g_gw;
extern uint64_t g_gw_late;
extern uint64_t g_gw_over;
extern int g_ngw;
extern _Atomic int g_ngw_atom;
extern gw_filt g_gwf;
extern gw_filt g_gwtbf;
void gwf_add(gw_filt *f, uint64_t lo, uint64_t hi);
void gwf_clear(gw_filt *f);
extern vksx g_gwix[GWIX_N];
void gwix_index_from(int from);
extern uint64_t g_gw_done;
extern _Atomic int g_gw_tb;
extern struct gml_log g_gml[GML_N];
extern uint64_t g_gml_full;
extern int g_gml_init;
extern uint64_t g_gml_none;
extern uint64_t g_gml_pages;
int img_by_mem(const void *a, const void *b);
void gml_poll(void);
void watch_scan(VkCommandBuffer cb);
uint8_t *gw_content(const uint8_t *mem, uint64_t n, uint64_t *seen);
// vka_tex_upload.c
int mem_any(const uint8_t *p, uint64_t n);
extern uint64_t g_reup;
extern uint64_t g_st_up[4];
extern _Atomic uint64_t g_up_bytes;
uint64_t gpb_upload_bytes(void);
uint64_t mem_hash(const uint8_t *p, uint64_t n);
int img_edges_clean(vka_img *im);
void upload_tracked(vka_img *im, const tex_t *t, VkCommandBuffer cb);
void upload_fill(vka_img *im, const tex_t *t, VkCommandBuffer cb);
int upload_rows_tracked(vka_img *im, const tex_t *t, VkCommandBuffer cb, size_t lo, size_t hi);
int upload_bands_tracked(vka_img *im, const tex_t *t, VkCommandBuffer cb, size_t lo, size_t hi, uint64_t old);
void upload_sparse(vka_img *im, VkCommandBuffer cb, int all);
void sparse_bind(vka_img *im, VkCommandBuffer cb, int all);
void upload(vka_img *im, const tex_t *t, VkCommandBuffer cb);
int same_skip(vka_img *im, size_t *lo, size_t *hi, uint64_t *st);
void same_note(vka_img *im, size_t lo, size_t hi, uint64_t st);
void reup_note(vka_img *im, size_t lo, size_t hi);
void reup_print(void);
// vka_tex_sync.c
void wb_queue_locked(vka_img *im);
void wb_cancel_locked(vka_img *im);
int tiled_wb_kind(const vka_img *im);
void redo_forget_locked(vka_img *im);
void rw_cancel_locked(vka_img *im, int drop_refs);
// vka_tex_desc.c
void relist_forget_locked(vka_img *im);
extern int g_ntd;
extern uint8_t *g_tdflag;
extern int *g_tdirty;
unsigned redirty_ids(vka_img *im);
extern int g_nsreg;
extern samp_par *g_sreg;
extern int g_nsd;
extern int *g_sdirty;
extern uint8_t *g_sdflag;
extern VkDescriptorSet g_set;
extern uint32_t g_nimg_slots;
extern uint32_t g_nsamp_slots;
extern uint32_t g_ntex_slots;
void pfb_consume_locked(void);
void bindless_init(void);
VkSampler sampler_of(const samp_par *p);
int treg_dead(int id, const treg_ent *e);
void write_tex(int id, VkCommandBuffer cb, VkWriteDescriptorSet *w, VkDescriptorImageInfo *ii, uint64_t *serial);
int slot_put_locked(int b, int id, VkImageView v, uint64_t serial, int why);
void rewrite_pool_slots_now(vka_img *im);
#pragma GCC visibility pop
static VkFormat srgb_twin(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB; case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
    case VK_FORMAT_BC1_RGB_UNORM_BLOCK: return VK_FORMAT_BC1_RGB_SRGB_BLOCK; case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case VK_FORMAT_BC2_UNORM_BLOCK: return VK_FORMAT_BC2_SRGB_BLOCK; case VK_FORMAT_BC3_UNORM_BLOCK: return VK_FORMAT_BC3_SRGB_BLOCK; case VK_FORMAT_BC7_UNORM_BLOCK: return VK_FORMAT_BC7_SRGB_BLOCK;
    default: return f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK ? (VkFormat)(f + 1) : f;
    }
}
static VkFormat raw_unorm_twin(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
    default: return f;
    }
}
static VkImageAspectFlags aspect_of(int kind) { return kind == 3 ? VK_IMAGE_ASPECT_DEPTH_BIT : kind == 4 ? VK_IMAGE_ASPECT_STENCIL_BIT : kind == 5 ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT; }
static int compressed(const vka_fmt *f) { return f->bw > 1 || f->bh > 1; }
static smap_ent *map_get(uint64_t s) { return vksm_get(&g_smap, s); }
static int img_lists(const vka_img *a, VkFormat v) {   // the image's format list takes views in v (img_create)
    return vkfl_has(&a->fl, a->f.vk, v);
}
static int pool_sparse(const void *pool) { int sp = 0; return pool && nvn_pool_live(pool, NULL, &sp) && sp; }
static unsigned pool_flags(const void *pool) { unsigned f = 0; nvn_pool_live(pool, &f, NULL); return f; }
// A linear texture whose GPU writes are copied back into its storage (vka_tex_writeback): one level-free, single-sample colour texture of plain texels
static int img_wb_kind(const vka_img *im) { return (im->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) && im->mem && im->samples == 1 && im->f.kind < 3 && im->f.bw == 1; }
#endif
